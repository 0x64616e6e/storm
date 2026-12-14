// Maintenance of existing filesystems: grow and tune UFS, change labels.
#include "plan_p.h"

namespace storm {
namespace planning {

// How each filesystem's label is changed. FAT is absent: the base system has
// no tool that relabels an existing FAT filesystem.
struct Labeller {
    const char *fs, *capability, *title, *labelClass, *pattern, *rule;
};
static const Labeller *labellerFor(const QString &fs)
{
    static const Labeller table[] = {
        {"ufs", "fs.ufs", "UFS", "ufs", "^[A-Za-z0-9_-]{1,32}$", "letters, digits, _ and -, at most 32 characters"},
        {"ext2fs", "fs.ext.tools", "ext", "ext2fs", "^[A-Za-z0-9_.-]{1,16}$", "letters, digits, _ . and -, at most 16 characters"},
        {"ntfs", "fs.ntfs", "NTFS", "ntfs", "^[A-Za-z0-9_.-]{1,32}$", "letters, digits, _ . and -, at most 32 characters"},
        {"exfat", "fs.exfat.tools", "exFAT", "", "^[A-Za-z0-9_.-]{1,15}$", "letters, digits, _ . and -, at most 15 characters"},
    };
    for (const Labeller &l : table)
        if (fs == l.fs)
            return &l;
    return nullptr;
}

// The filesystem label currently exposed for this provider, e.g. "data" for /dev/ufs/data.
static QString currentFsLabel(const Topology &t, const Node &n, const Labeller &l)
{
    if (!*l.labelClass)
        return {};
    const QString prefix = QString(l.labelClass) + '/';
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "label" && t.node(a)->name.startsWith(prefix))
            return t.node(a)->name.mid(prefix.size());
    return {};
}

void planFsLabel(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString label = params.value("label").toString();
    const Labeller *l = isProvider(n) && n.kind != "label" ? labellerFor(contentOf(t, n.id)) : nullptr;
    p.title = QStringLiteral("Change the filesystem label on %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!l) {
        p.blockers << "There is no filesystem on this device whose label STORM can change.";
        return;
    }
    const QString why = fsToolObstacle(t, n, l->capability);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    describeBacking(t, n.id, p);
    p.blockers << inUseReasons(t, n);
    const QString old = currentFsLabel(t, n, *l);
    const QString cls = l->labelClass;
    if (!QRegularExpression(QString::fromLatin1(l->pattern)).match(label).hasMatch())
        p.blockers << QStringLiteral("%1 labels here may contain %2.").arg(l->title, l->rule);
    else if (label == old)
        p.blockers << "That is already the label.";
    else if (!cls.isEmpty() && t.contains("label:" + cls + '/' + label))
        p.blockers << QStringLiteral("The label '%1' is already used by another filesystem; /dev/%2/%1 would be ambiguous.").arg(label, cls);
    // Whatever names the filesystem by its old label stops finding it.
    if (!old.isEmpty()) {
        QStringList users;
        for (const QString &u : t.above("label:" + cls + '/' + old))
            if (t.node(u)->kind == "fstab")
                users << t.node(u)->name;
        if (!users.isEmpty())
            p.blockers << QStringLiteral("/etc/fstab refers to this filesystem as /dev/%1/%2 (%3). Remove or change that entry first.")
                              .arg(cls, old, users.join(", "));
    }
    p.facts.push_back({"Current label", old.isEmpty() ? QStringLiteral("none known") : old});
    if (!p.blockers.isEmpty())
        return;
    p.changes << (cls.isEmpty() ? QStringLiteral("Label the %1 filesystem on %2 \"%3\"").arg(l->title, n.name, label)
                                : QStringLiteral("Label the %1 filesystem on %2 \"%3\", which makes it available as /dev/%4/%3")
                                      .arg(l->title, n.name, label, cls));
    if (!old.isEmpty())
        p.changes << QStringLiteral("/dev/%1/%2 no longer exists afterwards").arg(cls, old);
    p.changes << "The data in the filesystem is not touched";
    const QString dev = "/dev/" + n.name;
    const QString fs = l->fs;
    const QStringList argv = fs == "ufs" ? QStringList{"tunefs", "-L", label, dev}
                           : fs == "ext2fs" ? QStringList{"e2label", dev, label}
                           : fs == "ntfs" ? QStringList{"ntfslabel", dev, label}
                                          : QStringList{"exfatlabel", dev, label};
    p.steps.push_back({"Change the label", argv, false});
}

void planUfsGrow(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Grow the UFS filesystem on %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!isProvider(n) || n.kind == "label" || contentOf(t, n.id) != "ufs") {
        p.blockers << "There is no UFS filesystem on this device.";
        return;
    }
    const QString missing = missingCapability(t, "fs.ufs");
    if (!missing.isEmpty()) {
        p.blockers << "Not available on this system. " + missing;
        return;
    }
    describeBacking(t, n.id, p);
    p.facts.push_back({"Size of " + n.name, humanSize(n.num("size"))});
    p.changes << QStringLiteral("Grow the filesystem to fill %1 (%2)").arg(n.name, humanSize(n.num("size")));
    p.changes << "Nothing is moved or deleted; the filesystem can stay mounted";
    p.warnings << "If the filesystem already fills the device, growfs says so and the job is reported as failed; nothing is changed.";
    if (!mountsOf(t, n.id).isEmpty())
        p.warnings << "Writes to the filesystem are suspended for a moment while it grows.";
    p.steps.push_back({"Grow the filesystem", {"growfs", "-y", "/dev/" + n.name}, false});
}

void planUfsTune(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Change UFS options on %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!isProvider(n) || n.kind == "label" || contentOf(t, n.id) != "ufs") {
        p.blockers << "There is no UFS filesystem on this device.";
        return;
    }
    const QString why = fsToolObstacle(t, n, "fs.ufs");
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    describeBacking(t, n.id, p);
    p.blockers << inUseReasons(t, n);
    static const struct {
        const char *param, *flag, *name;
    } options[] = {{"softupdates", "-n", "soft updates"}, {"journal", "-j", "soft updates journaling"}, {"trim", "-t", "TRIM"}};
    QStringList args;
    for (const auto &o : options) {
        const QString v = params.value(o.param).toString(QStringLiteral("leave"));
        if (v == "leave")
            continue;
        if (v != "enable" && v != "disable") {
            p.blockers << QStringLiteral("Choose leave, enable or disable for %1.").arg(o.name);
            continue;
        }
        args << o.flag << v;
        p.changes << QStringLiteral("%1 %2").arg(v == "enable" ? "Enable" : "Disable", o.name);
    }
    if (params.value("softupdates").toString() == "disable" && params.value("journal").toString() != "disable")
        p.blockers << "Journaling depends on soft updates. To turn soft updates off, turn journaling off as well.";
    if (args.isEmpty() && p.blockers.isEmpty())
        p.blockers << "Nothing would change.";
    if (!p.blockers.isEmpty()) {
        p.changes.clear();
        return;
    }
    p.changes << "The data in the filesystem is not touched";
    p.steps.push_back({"Change the filesystem options", QStringList{"tunefs"} + args + QStringList{"/dev/" + n.name}, false});
}

void maintenanceActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (!isProvider(n) || n.kind == "label")
        return;
    const QString fs = contentOf(t, n.id);
    if (fs == "ufs") {
        const QString missing = missingCapability(t, "fs.ufs");
        const QString growWhy = missing.isEmpty() ? QString() : "Not available on this system. " + missing;
        out.push_back({"ufs.grow", n.id, QStringLiteral("Grow UFS filesystem to fill %1").arg(n.name), growWhy.isEmpty(), growWhy, {}});
        const QString why = fsToolObstacle(t, n, "fs.ufs");
        const QStringList choice{"leave", "enable", "disable"};
        out.push_back({"ufs.tune", n.id, "Change UFS options", why.isEmpty(), why,
                       {{"softupdates", "Soft updates", "choice", "leave", choice},
                        {"journal", "Soft updates journaling", "choice", "leave", choice},
                        {"trim", "TRIM", "choice", "leave", choice}}});
    }
    if (const Labeller *l = labellerFor(fs)) {
        const QString why = fsToolObstacle(t, n, l->capability);
        out.push_back({"fs.label", n.id, "Change filesystem label", why.isEmpty(), why,
                       {{"label", QStringLiteral("New label (%1)").arg(l->rule), "string", currentFsLabel(t, n, *l)}}});
    }
}

}  // namespace planning
}  // namespace storm
