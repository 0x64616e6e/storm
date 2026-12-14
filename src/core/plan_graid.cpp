// GEOM software RAID: gmirror, gstripe and gconcat. Each combines several
// providers into one device under /dev/mirror, /dev/stripe or /dev/concat,
// keeping its metadata in the last sector of every member.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

struct Raid {
    const char *kind, *tool, *module, *cls, *capability, *what;
};
const Raid kRaids[] = {
    {"mirror", "gmirror", "geom_mirror", "MIRROR", "geom.mirror", "every device holds a full copy"},
    {"stripe", "gstripe", "geom_stripe", "STRIPE", "geom.stripe", "data is spread across the devices for speed, with no redundancy"},
    {"concat", "gconcat", "geom_concat", "CONCAT", "geom.concat", "the devices are joined end to end, with no redundancy"},
};

const Raid *raidOfKind(const QString &kind)
{
    for (const Raid &r : kRaids)
        if (kind == r.kind)
            return &r;
    return nullptr;
}

// The array a node is, if it is one: /dev/mirror/gm0 and the like.
const Raid *raidOf(const Node &n)
{
    if (n.kind != "geom")
        return nullptr;
    for (const Raid &r : kRaids)
        if (n.str("class") == r.cls)
            return &r;
    return nullptr;
}

QString shortName(const Node &array) { return array.name.section('/', 1); }

QStringList members(const Topology &t, const Node &array)
{
    QStringList out;
    for (const QString &b : t.below(array.id))
        out << t.node(b)->name;
    return out;
}

QString nameObstacle(const Topology &t, const Raid &r, const QString &name)
{
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_-]{0,14}$"));
    if (!ok.match(name).hasMatch())
        return "A name is at most 15 characters: letters, digits, _ and -";
    if (t.contains(QStringLiteral("geom:%1/%2").arg(r.kind, name)))
        return QStringLiteral("/dev/%1/%2 already exists.").arg(r.kind, name);
    return {};
}

QString capabilityObstacle(const Topology &t, const Raid &r)
{
    const QString missing = missingCapability(t, r.capability);
    return missing.isEmpty() ? QString() : "Not available on this system. " + missing;
}

// Pins a device the plan will overwrite, as the pool builder does.
void pin(const Topology &t, const Node &dev, Plan &p)
{
    QStringList pinned = t.allBelow(dev.id);
    pinned.prepend(dev.id);
    for (const QString &id : pinned)
        p.fingerprints[id] = t.fingerprint(id);
    p.locks << dev.id << rootDisks(t, dev.id);
    p.affected << dev.name;
}

}  // namespace

void planRaidCreate(const Topology &t, const QJsonObject &params, Plan &p)
{
    const QString name = params.value("name").toString().trimmed();
    const Raid *r = raidOfKind(params.value("kind").toString());
    p.title = QStringLiteral("Create a GEOM %1").arg(r ? QStringLiteral("%1 called %2").arg(r->kind, name.isEmpty() ? QStringLiteral("…") : name) : QStringLiteral("array"));
    p.danger = Danger::Destructive;
    if (!r) {
        p.blockers << "Choose mirror, stripe or concat.";
        return;
    }
    const QString cap = capabilityObstacle(t, *r);
    if (!cap.isEmpty())
        p.blockers << cap;
    const QString bad = nameObstacle(t, *r, name);
    if (!bad.isEmpty())
        p.blockers << bad;
    QStringList devs;
    qint64 smallest = 0, largest = 0;
    for (const QJsonValue &v : params.value("devices").toArray()) {
        const Node *dev = candidateDevice(t, v.toString());
        if (!dev) {
            p.blockers << QStringLiteral("%1 is not a device an array can be built on.").arg(v.toString().section(QStringLiteral(" — "), 0, 0));
            continue;
        }
        if (devs.contains(dev->name)) {
            p.blockers << QStringLiteral("%1 is listed twice.").arg(dev->name);
            continue;
        }
        p.blockers << inUseReasons(t, *dev);
        const QString content = contentOf(t, dev->id);
        QString what = QStringLiteral("%1, %2").arg(humanSize(dev->num("size")), content.isEmpty() ? QStringLiteral("nothing recognised (not necessarily empty)") : "currently " + content);
        for (const QString &d : rootDisks(t, dev->id))
            what += QStringLiteral(", on %1 %2 serial %3").arg(t.node(d)->name, t.node(d)->str("descr"), t.node(d)->str("ident"));
        p.facts.push_back({dev->name, what});
        pin(t, *dev, p);
        devs << dev->name;
        smallest = smallest == 0 ? dev->num("size") : qMin(smallest, dev->num("size"));
        largest = qMax(largest, dev->num("size"));
    }
    if (devs.size() < 2)
        p.blockers << QStringLiteral("A %1 needs at least 2 devices; %2 selected.").arg(r->kind).arg(devs.size());
    if (QString(r->kind) != "mirror")
        p.warnings << QStringLiteral("A %1 has no redundancy: losing any one device loses everything on it.").arg(r->kind);
    if (QString(r->kind) != "concat" && largest > 0 && smallest * 100 < largest * 95)
        p.warnings << QStringLiteral("The devices differ in size (%1 to %2); a %3 uses only as much of each as the smallest has.")
                          .arg(humanSize(smallest), humanSize(largest), r->kind);
    p.confirmToken = name;
    p.confirmPrompt = QStringLiteral("Type the name of the new %1 (%2) to confirm that everything on these %3 device(s) may be destroyed:").arg(r->kind, name).arg(devs.size());
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Combine %1 into /dev/%2/%3: %4").arg(devs.join(", "), r->kind, name, r->what);
    p.changes << "Whatever is on the devices now must be considered destroyed; the new device starts out without a filesystem";
    p.steps.push_back({QStringLiteral("Load the %1 kernel module (does nothing if already loaded)").arg(r->module), {"kldload", "-n", r->module}, true});
    if (params.value("persist").toBool(true)) {
        p.changes << QStringLiteral("Set %1_load=\"YES\" in /boot/loader.conf so that the array is there after a restart").arg(r->module);
        p.steps.push_back({"Load the module at every boot", {"sysrc", "-f", "/boot/loader.conf", QStringLiteral("%1_load=YES").arg(r->module)}, true});
    } else {
        p.warnings << QStringLiteral("Without %1 loaded at boot the array does not appear after a restart until the module is loaded by hand.").arg(r->module);
    }
    p.steps.push_back({"Create the array", QStringList{r->tool, "label", name} + devs, false});
}

void planRaid(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p)
{
    const Raid *r = raidOf(n);
    p.title = QStringLiteral("GEOM array %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!r) {
        p.blockers << "Not a GEOM mirror, stripe or concat.";
        return;
    }
    const QString cap = capabilityObstacle(t, *r);
    if (!cap.isEmpty()) {
        p.blockers << cap;
        return;
    }
    const QString name = shortName(n);
    const QStringList parts = members(t, n);
    const bool mirror = QString(r->kind) == "mirror";
    p.facts.push_back({"Array", QStringLiteral("/dev/%1, %2, state %3, members: %4").arg(n.name, humanSize(n.num("size")),
                                   n.str("geom.state").isEmpty() ? QStringLiteral("unknown") : n.str("geom.state"), parts.join(", "))});
    for (const QString &id : t.below(n.id))
        p.locks << rootDisks(t, id);

    if (op == "graid.destroy") {
        p.title = QStringLiteral("Destroy the %1 %2").arg(r->kind, name);
        p.danger = Danger::Destructive;
        p.blockers << inUseReasons(t, n);
        p.confirmToken = name;
        p.confirmPrompt = QStringLiteral("Type the name of the %1 (%2) to confirm:").arg(r->kind, name);
        p.affected = parts;
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Take /dev/%1 apart and erase its metadata from %2").arg(n.name, parts.join(", "));
        p.changes << (mirror ? "Each member still holds a copy of the data, minus the last sector, but they are no longer kept in step"
                             : "The data that was spread over the members can no longer be read as a whole");
        if (mirror) {
            p.steps.push_back({"Destroy the mirror", {"gmirror", "destroy", name}, false});
        } else {
            p.steps.push_back({"Stop the array", {r->tool, "stop", name}, false});
            p.steps.push_back({"Erase its metadata from the members", QStringList{r->tool, "clear"} + parts, false});
        }
        return;
    }
    if (!mirror) {
        p.blockers << QStringLiteral("Members of a %1 cannot be added, removed or rebuilt; it can only be destroyed.").arg(r->kind);
        return;
    }
    const QJsonArray states = n.attrs.value("components").toArray();
    auto stateOf = [&](const QString &member) {
        for (const QJsonValue &c : states)
            if (c.toObject().value("name").toString() == member)
                return c.toObject().value("state").toString();
        return QString();
    };
    if (op == "gmirror.insert") {
        p.title = QStringLiteral("Add a device to the mirror %1").arg(name);
        p.danger = Danger::Destructive;
        const Node *dev = candidateDevice(t, params.value("device").toString());
        if (!dev) {
            p.blockers << "Choose the device to add.";
            return;
        }
        guardDestructive(t, *dev, p);
        if (dev->num("size") < n.num("size"))
            p.blockers << QStringLiteral("%1 (%2) is smaller than the mirror (%3).").arg(dev->name, humanSize(dev->num("size")), humanSize(n.num("size")));
        pin(t, *dev, p);
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Add %1 to the mirror; everything on it is replaced by a copy of the mirror's contents").arg(dev->name);
        p.changes << "The mirror stays usable while the copy runs in the background";
        p.steps.push_back({"Add the device", {"gmirror", "insert", name, dev->name}, false});
    } else if (op == "gmirror.remove" || op == "gmirror.rebuild") {
        const QString member = params.value("member").toString();
        const bool remove = op == "gmirror.remove";
        p.title = remove ? QStringLiteral("Remove %1 from the mirror %2").arg(member.isEmpty() ? QStringLiteral("a device") : member, name)
                         : QStringLiteral("Rebuild %1 in the mirror %2").arg(member.isEmpty() ? QStringLiteral("a device") : member, name);
        if (!parts.contains(member)) {
            p.blockers << QStringLiteral("Choose one of the mirror's members: %1.").arg(parts.join(", "));
            return;
        }
        // The last up-to-date member is the data: it can be neither removed nor overwritten by a rebuild.
        int otherGood = 0;
        for (const QString &m : parts)
            otherGood += m != member && (stateOf(m).isEmpty() || stateOf(m) == "ACTIVE");
        if (otherGood == 0)
            p.blockers << QStringLiteral("%1 is the only up-to-date member of the mirror. %2 it would lose the data.").arg(member, remove ? "Removing" : "Rebuilding");
        if (!p.blockers.isEmpty())
            return;
        if (remove) {
            p.changes << QStringLiteral("Take %1 out of the mirror and erase the mirror's metadata from it").arg(member);
            if (parts.size() == 2)
                p.warnings << "The mirror is left with a single member: it keeps working, but without redundancy.";
            p.steps.push_back({"Remove the device", {"gmirror", "remove", name, member}, false});
        } else {
            p.changes << QStringLiteral("Copy the mirror's contents onto %1 again from the other members").arg(member);
            p.steps.push_back({"Rebuild the device", {"gmirror", "rebuild", name, member}, false});
        }
    } else if (op == "gmirror.forget") {
        p.title = QStringLiteral("Forget the missing members of the mirror %1").arg(name);
        p.changes << "Drop the members that are no longer present from the mirror's configuration";
        p.changes << "The mirror stops being reported as degraded on their account; the members that are present are not touched";
        p.warnings << "If a forgotten device comes back, it is not taken into the mirror again by itself.";
        p.steps.push_back({"Forget the missing members", {"gmirror", "forget", name}, true});
    } else {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
}

void raidActions(const Topology &t, const QString &nodeId, QVector<Action> &out)
{
    const QStringList candidates = poolCandidates(t);
    auto createParams = [&](const QJsonArray &preselected) {
        return QVector<ParamSpec>{{"kind", "Kind", "choice", "mirror", {"mirror", "stripe", "concat"}},
                                  {"name", "Name", "string", ""},
                                  {"devices", "Devices (everything on them is destroyed)", "multi", preselected, candidates},
                                  {"persist", "Load the kernel module at every boot (needed for the array to come back)", "bool", true}};
    };
    if (nodeId == "overview:") {
        const bool enough = candidates.size() >= 2;
        Action a{"graid.create", "meta:discovery", "Create a GEOM mirror, stripe or concat", enough,
                 enough ? QString() : QStringLiteral("An array needs at least two idle disks or partitions of 64 MiB or more."), createParams({})};
        a.advanced = true;
        out.push_back(a);
        return;
    }
    const Node *n = t.node(nodeId);
    const Raid *r = n ? raidOf(*n) : nullptr;
    if (!r)
        return;
    const QString busy = inUseReasons(t, *n).value(0);
    if (QString(r->kind) == "mirror") {
        const QStringList parts = members(t, *n);
        QStringList fits;
        for (const QString &c : candidates)
            if (const Node *dev = candidateDevice(t, c); dev && dev->num("size") >= n->num("size"))
                fits << c;
        out.push_back({"gmirror.insert", n->id, "Add a device to the mirror", !fits.isEmpty(),
                       fits.isEmpty() ? QStringLiteral("There is no idle device at least as large as the mirror.") : QString(),
                       {{"device", "New device (everything on it is destroyed)", "choice", fits.value(0), fits}}});
        out.push_back({"gmirror.remove", n->id, "Remove a device from the mirror", parts.size() > 1,
                       parts.size() > 1 ? QString() : QStringLiteral("The mirror has only one member."),
                       {{"member", "Member to remove", "choice", parts.value(parts.size() - 1), parts}}});
        out.push_back({"gmirror.rebuild", n->id, "Rebuild a device", parts.size() > 1,
                       parts.size() > 1 ? QString() : QStringLiteral("The mirror has only one member."),
                       {{"member", "Member to rebuild", "choice", parts.value(parts.size() - 1), parts}}});
        const bool degraded = n->str("geom.state") == "DEGRADED";
        out.push_back({"gmirror.forget", n->id, "Forget missing members", degraded,
                       degraded ? QString() : QStringLiteral("The mirror is not degraded; no member is missing."), {}});
    }
    Action destroy{"graid.destroy", n->id, QStringLiteral("Destroy the %1").arg(r->kind), busy.isEmpty(), busy, {}};
    destroy.advanced = true;
    out.push_back(destroy);
}

}  // namespace planning
}  // namespace storm
