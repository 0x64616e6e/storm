// What can be done with an existing snapshot: roll the dataset back to it,
// clone it, hold and release it, and destroy it alone, with the same-named
// snapshots below it, or as a range.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

struct Snap {
    const Node *node = nullptr, *dataset = nullptr;
    QString dataset_, name;             // "tank/home", "monday"
    QVector<const Node *> siblings;     // every snapshot of the dataset, oldest first
    int index = -1;                     // position of this one among them
};

Snap describe(const Topology &t, const Node &n)
{
    Snap s;
    if (n.kind != "snapshot")
        return s;
    s.node = &n;
    s.dataset_ = n.name.section('@', 0, 0);
    s.name = n.name.section('@', 1);
    s.dataset = t.node("dataset:" + s.dataset_);
    if (!s.dataset)
        return s;
    for (const QString &a : t.above(s.dataset->id))
        if (t.node(a)->kind == "snapshot")
            s.siblings << t.node(a);
    // Oldest first. Creation time when known; otherwise the order ZFS listed them in, which is the same.
    std::stable_sort(s.siblings.begin(), s.siblings.end(), [](const Node *a, const Node *b) { return a->num("creation") < b->num("creation"); });
    s.index = s.siblings.indexOf(&n);
    return s;
}

QStringList clonesOf(const Topology &t, const Node &snapshot)
{
    QStringList out;
    for (const QString &a : t.above(snapshot.id))
        if (t.node(a)->kind == "dataset")
            out << t.node(a)->name;
    return out;
}

// Why these snapshots cannot be destroyed: something was cloned from them, or they are held.
QStringList destroyObstacles(const Topology &t, const QVector<const Node *> &snapshots)
{
    QStringList why;
    for (const Node *s : snapshots) {
        for (const QString &clone : clonesOf(t, *s))
            why << QStringLiteral("%1 is a clone of %2. Promote or destroy that clone first.").arg(clone, s->name);
        if (s->num("holds") > 0)
            why << QStringLiteral("%1 is held (%2 hold%3). Release it first.").arg(s->name).arg(s->num("holds")).arg(s->num("holds") == 1 ? "" : "s");
    }
    return why;
}

void addReclaim(const PlanContext &ctx, const QString &spec, Plan &p)
{
    const qint64 bytes = ctx.snapshotReclaim ? ctx.snapshotReclaim(spec) : -1;
    p.facts.push_back({"Space freed", bytes >= 0 ? humanSize(bytes) + ", as ZFS calculates it for exactly this selection"
                                                 : QStringLiteral("Not known. A snapshot's 'used' figure counts only what no other snapshot shares, "
                                                                  "so the total can be larger than the sum.")});
}

}  // namespace

void planSnapshot(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const Snap s = describe(t, n);
    p.title = QStringLiteral("Snapshot %1").arg(n.name);
    if (!s.node || !s.dataset) {
        p.blockers << "Not a ZFS snapshot.";
        return;
    }
    p.locks << "pool:" + s.dataset_.section('/', 0, 0);
    p.facts.push_back({"Snapshot", QStringLiteral("%1, taken %2, %3 unique to it").arg(
        n.name, n.num("creation") > 0 ? QDateTime::fromSecsSinceEpoch(n.num("creation")).toString("yyyy-MM-dd HH:mm") : QStringLiteral("at an unknown time"),
        humanSize(n.num("used")))});

    if (op == "zfs.rollback") {
        p.title = QStringLiteral("Roll %1 back to %2").arg(s.dataset_, s.name);
        p.danger = Danger::Destructive;
        const QVector<const Node *> later = s.siblings.mid(s.index + 1);
        for (const Node *l : later) {
            p.affected << l->name;
            for (const QString &clone : clonesOf(t, *l))
                p.blockers << QStringLiteral("%1 is a clone of the later snapshot %2, which a rollback would destroy. Promote or destroy that clone first.").arg(clone, l->name);
            if (l->num("holds") > 0)
                p.blockers << QStringLiteral("The later snapshot %1 is held and cannot be destroyed. Release it first.").arg(l->name);
        }
        for (const QString &m : t.above(s.dataset->id)) {
            const Node *mount = t.node(m);
            if (mount->kind != "mount")
                continue;
            if (mount->name == "/")
                p.blockers << "This is the root filesystem of the running system. Roll it back from a boot environment instead.";
            else if (ctx.holders)
                for (const QString &h : ctx.holders(mount->name))
                    p.blockers << QStringLiteral("%1 is in use by %2. Files changing under a running program corrupt its work.").arg(mount->name, h);
        }
        p.confirmToken = n.name;
        p.confirmPrompt = QStringLiteral("Type the full name of the snapshot (%1) to confirm:").arg(n.name);
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Return %1 to exactly how it was when %2 was taken").arg(s.dataset_, s.name);
        p.changes << "Everything written, changed or deleted in it since then is lost";
        if (!later.isEmpty())
            p.changes << QStringLiteral("The %1 later snapshot(s) listed below are destroyed, because they describe a future that no longer exists").arg(later.size());
        p.warnings << "Datasets below this one are not rolled back; each has its own snapshots.";
        QStringList argv{"zfs", "rollback"};
        if (!later.isEmpty())
            argv << "-r";
        argv << n.name;
        p.steps.push_back({"Roll back", argv, false});
    } else if (op == "zfs.clone") {
        const QString target = params.value("name").toString().trimmed();
        p.title = QStringLiteral("Clone %1 as %2").arg(n.name, target.isEmpty() ? QStringLiteral("…") : target);
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.:-]*(/[A-Za-z0-9][A-Za-z0-9_.:-]*)+$"));
        const QString parent = target.section('/', 0, -2);
        if (!ok.match(target).hasMatch())
            p.blockers << QStringLiteral("Give the full name of the new dataset, such as %1/copy.").arg(s.dataset_.section('/', 0, 0));
        else if (target.section('/', 0, 0) != s.dataset_.section('/', 0, 0))
            p.blockers << "A clone lives in the same pool as its snapshot.";
        else if (t.contains("dataset:" + target))
            p.blockers << QStringLiteral("%1 already exists.").arg(target);
        else if (!t.contains("dataset:" + parent) || t.node("dataset:" + parent)->str("type") != "filesystem")
            p.blockers << QStringLiteral("%1 does not exist or is not a filesystem; create it first.").arg(parent);
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Create %1 as a writable copy of %2").arg(target, n.name);
        p.changes << "It takes no extra space at first; only what is changed in it afterwards does";
        p.warnings << QStringLiteral("While the clone exists, %1 cannot be destroyed. Promote the clone to turn that around.").arg(n.name);
        p.steps.push_back({"Create the clone", {"zfs", "clone", n.name, target}, true});
    } else if (op == "zfs.hold" || op == "zfs.release") {
        const bool hold = op == "zfs.hold";
        const QString tag = params.value("tag").toString(QStringLiteral("storm")).trimmed();
        p.title = hold ? QStringLiteral("Hold %1").arg(n.name) : QStringLiteral("Release a hold on %1").arg(n.name);
        p.danger = hold ? Danger::Routine : Danger::Caution;
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.:-]{0,63}$"));
        if (!ok.match(tag).hasMatch())
            p.blockers << "A hold is named by a short tag of letters, digits and _ . : -";
        else if (!hold && n.attrs.contains("holds") && n.num("holds") == 0)
            p.blockers << QStringLiteral("%1 has no holds.").arg(n.name);
        p.facts.push_back({"Holds now", n.attrs.contains("holds") ? QString::number(n.num("holds")) : QStringLiteral("not known")});
        if (!p.blockers.isEmpty())
            return;
        if (hold) {
            p.changes << QStringLiteral("Mark %1 as held under the tag \"%2\": it cannot be destroyed until that hold is released").arg(n.name, tag);
            p.steps.push_back({"Hold the snapshot", {"zfs", "hold", tag, n.name}, true});
        } else {
            p.changes << QStringLiteral("Remove the hold \"%1\" from %2; once no holds remain it can be destroyed").arg(tag, n.name);
            p.warnings << "If there is no hold with that tag, zfs says so and the job is reported as failed; nothing changes.";
            p.steps.push_back({"Release the hold", {"zfs", "release", tag, n.name}, true});
        }
    } else if (op == "zfs.snapshot.destroy") {
        p.danger = Danger::Destructive;
        const QString upTo = params.value("upto").toString().trimmed();
        const bool recursive = params.value("recursive").toBool();
        QVector<const Node *> doomed{&n};
        QString spec = n.name;
        if (!upTo.isEmpty() && !upTo.startsWith('(')) {
            // A range: this snapshot and another of the same dataset, with everything between them.
            int other = -1;
            for (int i = 0; i < s.siblings.size(); ++i)
                if (s.siblings[i]->name.section('@', 1) == upTo)
                    other = i;
            if (other < 0 || other == s.index) {
                p.blockers << QStringLiteral("%1 has no other snapshot called %2.").arg(s.dataset_, upTo);
                return;
            }
            const int from = qMin(other, s.index), to = qMax(other, s.index);
            doomed = s.siblings.mid(from, to - from + 1);
            spec = QStringLiteral("%1@%2%%3").arg(s.dataset_, s.siblings[from]->name.section('@', 1), s.siblings[to]->name.section('@', 1));
            if (recursive)
                p.blockers << "A range and 'also below' cannot be combined; destroy the range on each dataset.";
        } else if (recursive) {
            // The snapshots of the same name on every dataset below.
            doomed.clear();
            for (const QString &d : descendants(t, s.dataset->id))
                if (const Node *same = t.node("snapshot:" + t.node(d)->name + '@' + s.name))
                    doomed << same;
        }
        p.title = doomed.size() == 1 ? QStringLiteral("Destroy snapshot %1").arg(n.name) : QStringLiteral("Destroy %1 snapshots of %2").arg(doomed.size()).arg(s.dataset_);
        for (const Node *d : doomed)
            p.affected << d->name;
        p.blockers << destroyObstacles(t, doomed);
        p.confirmToken = s.name;
        p.confirmPrompt = QStringLiteral("Type the name of the snapshot (%1) to confirm:").arg(s.name);
        if (!p.blockers.isEmpty())
            return;
        addReclaim(ctx, spec, p);
        p.changes << (doomed.size() == 1 ? QStringLiteral("Destroy the snapshot %1").arg(n.name)
                                         : QStringLiteral("Destroy the %1 snapshots listed below").arg(doomed.size()));
        p.changes << "The live datasets are not touched; what is lost is the ability to go back to those points in time";
        QStringList argv{"zfs", "destroy"};
        if (recursive)
            argv << "-r";
        argv << spec;
        p.steps.push_back({"Destroy the snapshot(s)", argv, false});
    } else {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
}

void snapshotActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    const Snap s = describe(t, n);
    if (!s.node || !s.dataset)
        return;
    out.push_back({"zfs.clone", n.id, "Clone as a new dataset", true, {},
                   {{"name", "Full name of the new dataset", "string", s.dataset_ + "-" + s.name}}});
    out.push_back({"zfs.hold", n.id, "Hold (protect from being destroyed)", true, {}, {{"tag", "Tag for the hold", "string", "storm"}}});
    if (!n.attrs.contains("holds") || n.num("holds") > 0)
        out.push_back({"zfs.release", n.id, "Release a hold", true, {}, {{"tag", "Tag of the hold to release", "string", "storm"}}});
    Action rollback{"zfs.rollback", n.id, QStringLiteral("Roll %1 back to this snapshot").arg(s.dataset_), true, {}, {}};
    rollback.advanced = true;
    out.push_back(rollback);
    QStringList others{"(only this one)"};
    for (const Node *o : s.siblings)
        if (o != &n)
            others << o->name.section('@', 1);
    const QString why = destroyObstacles(t, {&n}).value(0);
    Action destroy{"zfs.snapshot.destroy", n.id, "Destroy snapshot", why.isEmpty(), why,
                   {{"upto", "Also destroy every snapshot between this one and", "choice", "(only this one)", others},
                    {"recursive", "Also destroy the snapshots of this name on all datasets below", "bool", false}}};
    destroy.advanced = true;
    out.push_back(destroy);
}

}  // namespace planning
}  // namespace storm
