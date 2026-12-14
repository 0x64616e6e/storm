// Mount, unmount and /etc/fstab plans.
#include "plan_p.h"

namespace storm {
namespace planning {

void planMount(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    if (n.kind == "dataset") {
        p.title = QStringLiteral("Mount ZFS dataset %1 at %2").arg(n.name, n.str("mountpoint"));
        const QString why = datasetMountObstacle(n);
        if (!why.isEmpty()) {
            p.blockers << why;
            return;
        }
        p.facts.push_back({"Dataset", n.name});
        p.facts.push_back({"Mount point", n.str("mountpoint") + " (from the dataset's mountpoint property)"});
        p.changes << QStringLiteral("Mount %1 at %2").arg(n.name, n.str("mountpoint"));
        p.steps.push_back({"Mount the dataset", {"zfs", "mount", n.name}, true});
        return;
    }
    const QString mp = params.value("mountpoint").toString();
    const bool ro = params.value("readonly").toBool();
    const QString fs = contentOf(t, n.id);
    p.title = QStringLiteral("Mount %1 at %2").arg(n.name, mp.isEmpty() ? QStringLiteral("…") : mp);
    if (!isProvider(n)) {
        p.blockers << "This object cannot be mounted.";
        return;
    }
    const QString why = providerMountObstacle(t, n);
    if (!why.isEmpty())
        p.blockers << why;
    static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f]*$"));
    if (!okPath.match(mp).hasMatch() || mp.contains("/../") || mp.endsWith("/.."))
        p.blockers << "The mount point must be an absolute path.";
    else if (t.contains("mount:" + mp))
        p.blockers << QStringLiteral("Something is already mounted at %1.").arg(mp);
    else if (ctx.dirExists && !ctx.dirExists(mp))
        p.blockers << QStringLiteral("%1 is not an existing directory. STORM does not create mount points.").arg(mp);
    if (fs == "ext2fs")
        extMountCheck(t, n, ro, p);
    describeBacking(t, n.id, p);
    const Node *src = t.node(n.id);
    p.facts.push_back({"Filesystem", QStringLiteral("%1 (detected via %2)").arg(fs, src->str("contentSource").isEmpty()
                                                         ? QStringLiteral("label") : src->str("contentSource"))});
    p.facts.push_back({"Persistence", "This session only — /etc/fstab is not changed"});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Mount /dev/%1 (%2) at %3%4").arg(n.name, fs, mp, ro ? " read-only" : "");
    appendMountSteps(t, fs, "/dev/" + n.name, mp, ro, "Mount the filesystem", p);
}

// `mount` and everything mounted below it, deepest first, ending with `mount` itself.
static QStringList mountTree(const Topology &t, const QString &mountId)
{
    QStringList order;
    std::function<void(const QString &)> walk = [&](const QString &id) {
        for (const QString &a : t.above(id))
            if (t.node(a)->kind == "mount")
                walk(a);
        order << id;
    };
    walk(mountId);
    return order;
}

// mode: "unmount" (this filesystem only), "unmount.tree" (with everything
// mounted below it) or "unmount.force" (even though it is in use).
void planUnmount(const Topology &t, const Node &m, const QString &mode, const PlanContext &ctx, Plan &p)
{
    const bool tree = mode == "unmount.tree", force = mode == "unmount.force";
    p.title = tree ? QStringLiteral("Unmount %1 and everything mounted below it").arg(m.name)
            : force ? QStringLiteral("Force unmount %1").arg(m.name) : QStringLiteral("Unmount %1").arg(m.name);
    p.danger = force ? Danger::Destructive : Danger::Caution;
    if (m.kind != "mount") {
        p.blockers << "Not a mounted filesystem.";
        return;
    }
    const QStringList targets = tree ? mountTree(t, m.id) : QStringList{m.id};
    const QString why = unmountObstacle(t, m);
    if (!why.isEmpty() && !(tree && m.name != "/"))
        p.blockers << why;
    p.facts.push_back({"Mounted", QStringLiteral("%1 (%2) from %3").arg(m.name, m.str("fstype"), m.str("source"))});
    describeBacking(t, m.id, p);
    for (const QString &id : targets) {
        const QString name = t.node(id)->name;
        bool system = false;
        for (const char *sys : {"/usr", "/var", "/tmp", "/boot", "/etc", "/home"})
            system = system || name == sys || name.startsWith(QString(sys) + '/');
        if (system)
            p.warnings << QStringLiteral("%1 is part of the running system; unmounting it can disrupt services and sessions.").arg(name);
    }

    // Who is using it right now.
    QStringList holders;
    if (ctx.holders) {
        for (const QString &id : targets)
            for (const QString &h : ctx.holders(t.node(id)->name))
                holders << (targets.size() > 1 ? t.node(id)->name + ": " + h : h);
        QString shown = holders.mid(0, 12).join("; ");
        if (holders.size() > 12)
            shown += QStringLiteral("; and %1 more").arg(holders.size() - 12);
        p.facts.push_back({"In use by", holders.isEmpty() ? QStringLiteral("Nothing found") : shown});
        if (!holders.isEmpty() && !force)
            p.blockers << QStringLiteral("Still in use by: %1. Close these first; otherwise the unmount fails with 'Device busy'.").arg(shown);
        if (!ctx.holdersComplete)
            p.warnings << "STORM is not running through the root stormd service, so it can only see your own processes. "
                          "Something else may still be using the filesystem.";
    } else if (!force) {
        p.warnings << "Open files are checked by the kernel when the command runs: if anything is still using "
                      "the filesystem the unmount fails with 'Device busy'.";
    }
    if (tree)
        for (const QString &id : targets)
            p.affected << t.node(id)->name;
    if (force) {
        p.affected = holders;  // if who gets cut off changes after review, the plan is refused
        p.confirmToken = m.name;
        p.confirmPrompt = QStringLiteral("Type the mount point (%1) to confirm:").arg(m.name);
        p.warnings << "A forced unmount pulls the filesystem out from under whatever is using it. Those programs get errors "
                      "on every further access, and anything they have not yet written to disk is lost.";
    }
    if (!p.blockers.isEmpty())
        return;

    if (tree && targets.size() > 1)
        p.changes << QStringLiteral("Unmount %1 filesystems, deepest first").arg(targets.size());
    p.changes << QStringLiteral("%1 will no longer be accessible until it is mounted again").arg(m.name);
    p.changes << "Persistent configuration (/etc/fstab, ZFS properties) is not changed";
    for (const QString &id : targets) {
        const Node *target = t.node(id);
        QStringList argv = target->str("fstype") == "zfs" ? QStringList{"zfs", "unmount"} : QStringList{"umount"};
        if (force)
            argv << "-f";
        argv << (target->str("fstype") == "zfs" ? target->str("source") : target->name);
        p.steps.push_back({QStringLiteral("%1 %2").arg(force ? "Force unmount" : "Unmount", target->name), argv, true});
    }
}

// ---- /etc/fstab ------------------------------------------------------------

// The device path to write into fstab: a label that survives disks being
// added or reordered when there is one. `how` is empty for a raw device name.
QString stableDevice(const Topology &t, const Node &n, QString *how)
{
    if (n.kind == "label") {
        *how = "GEOM label";
        return "/dev/" + n.name;
    }
    static const QStringList order{"gpt", "ufs", "msdosfs", "ext2fs", "ntfs", "iso9660", "ufsid", "gptid"};
    QString best;
    int rank = order.size();
    for (const QString &a : t.above(n.id)) {
        const Node *l = t.node(a);
        const int r = l->kind == "label" ? order.indexOf(l->name.section('/', 0, 0)) : -1;
        if (r >= 0 && r < rank) {
            rank = r;
            best = l->name;
        }
    }
    if (best.isEmpty()) {
        how->clear();
        return "/dev/" + n.name;
    }
    *how = rank == 0 ? "GPT partition label" : rank >= 6 ? "unique id" : "filesystem label";
    return "/dev/" + best;
}

QString fstabAddObstacle(const Topology &t, const Node &n)
{
    const QStringList have = fstabOf(t, n.id);
    if (!have.isEmpty())
        return QStringLiteral("Already listed in /etc/fstab (%1).").arg(names(t, have).join(", "));
    const QString c = contentOf(t, n.id);
    if (c == "swap")
        return {};
    if (c == "zfs-member")
        return "ZFS datasets are mounted at boot through their mountpoint property, not /etc/fstab.";
    if (c.isEmpty())
        return n.attrs.value("table").isObject() ? QStringLiteral("This device holds a partition table; choose one of its partitions.")
                                                 : QStringLiteral("No recognised filesystem on this provider.");
    if (const FuseMount *m = fuseMount(c)) {
        const QString missing = missingCapability(t, m->capability);
        return missing.isEmpty() ? QString() : "Not available on this system. " + missing;
    }
    if (!kNativeFs.contains(c))
        return QStringLiteral("STORM cannot write fstab entries for '%1' filesystems yet.").arg(c);
    return {};
}

// The steps that mount `fs` from `dev` at `mp` now. FUSE filesystems need the
// kernel module, which is loaded as its own visible step when it is not already.
void appendMountSteps(const Topology &t, const QString &fs, const QString &dev, const QString &mp, bool readOnly,
                             const QString &description, Plan &p)
{
    QStringList argv;
    if (const FuseMount *m = fuseMount(fs)) {
        const Node *meta = t.node("meta:discovery");
        if (!meta || !meta->attrs.value("fusefs").toBool())
            p.steps.push_back({"Load the FUSE kernel module (does nothing if already loaded)", {"kldload", "-n", "fusefs"}, true});
        p.warnings << QStringLiteral("%1 is mounted through %2, a FUSE program, not a kernel driver. It is slower than a native "
                                     "filesystem, and the mount lasts only as long as that program keeps running.").arg(m->title, m->program);
        argv << m->program;
    } else {
        argv << "mount" << "-t" << fs;
    }
    if (readOnly)
        argv << "-o" << "ro";
    argv << dev << mp;
    p.steps.push_back({description, argv, true});
}

// The fstab entry that mounts `fs` at boot. FUSE filesystems go through
// mount(8)'s mountprog option and must wait until late in startup.
FstabEntry bootEntry(const QString &fs, const QString &device, const QString &mp, const QString &options, Plan &p)
{
    FstabEntry e;
    e.device = device;
    e.mountpoint = mp;
    e.fstype = fs;
    e.options = options;
    e.dump = e.pass = (fs == "ufs" || fs == "msdosfs") ? 2 : 0;
    if (const FuseMount *m = fuseMount(fs)) {
        QStringList opts = options.split(',', Qt::SkipEmptyParts);
        opts.removeAll("late");
        e.options = QStringLiteral("mountprog=%1,late").arg(m->path) + (opts.isEmpty() ? QString() : "," + opts.join(','));
        p.warnings << "This entry only works if the FUSE kernel module is loaded at boot. STORM does not change rc.conf: "
                      "run  sysrc kld_list+=fusefs  once if it is not already there.";
    }
    return e;
}

void planFstabAdd(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const QString fs = contentOf(t, n.id);
    const bool swap = fs == "swap";
    const QString mp = params.value("mountpoint").toString();
    const QString options = swap ? QStringLiteral("sw") : params.value("options").toString(QStringLiteral("rw"));
    p.title = swap ? QStringLiteral("Use %1 as swap at every boot").arg(n.name)
                   : QStringLiteral("Mount %1 at %2 at every boot").arg(n.name, mp.isEmpty() ? QStringLiteral("…") : mp);
    p.danger = Danger::Caution;
    p.locks << "file:/etc/fstab";
    if (!isProvider(n)) {
        p.blockers << "Only disks, partitions and GEOM providers can be added to /etc/fstab.";
        return;
    }
    const QString why = fstabAddObstacle(t, n);
    if (!why.isEmpty())
        p.blockers << why;
    if (!swap) {
        static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f#]*$"));
        static const QRegularExpression okOptions(QStringLiteral("^[A-Za-z0-9_=.:/+-]+(,[A-Za-z0-9_=.:/+-]+)*$"));
        if (!okPath.match(mp).hasMatch() || mp.contains("/../") || mp.endsWith("/.."))
            p.blockers << "The mount point must be an absolute path.";
        else if (t.contains("fstab:" + mp))
            p.blockers << QStringLiteral("/etc/fstab already has an entry for %1.").arg(mp);
        else if (ctx.dirExists && !ctx.dirExists(mp))
            p.blockers << QStringLiteral("%1 is not an existing directory. STORM does not create mount points.").arg(mp);
        if (!okOptions.match(options).hasMatch())
            p.blockers << "Mount options must be a comma-separated list such as rw,noatime.";
    }
    QString how;
    const QString device = stableDevice(t, n, &how);
    const FstabEntry e = bootEntry(fs, device, swap ? QStringLiteral("none") : mp, options, p);

    describeBacking(t, n.id, p);
    p.facts.push_back({"Content", fs.isEmpty() ? QStringLiteral("unknown") : fs});
    p.facts.push_back({"Named in fstab as", how.isEmpty() ? e.device + " (raw device name)" : QStringLiteral("%1 (%2)").arg(e.device, how)});
    if (how.isEmpty())
        p.warnings << QStringLiteral("%1 has no label, so the entry uses its raw device name. Raw names can change when disks "
                                     "are added, removed or reordered; the entry would then point at the wrong device or at nothing.").arg(n.name);
    bool removable = false;
    for (const QString &d : rootDisks(t, n.id))
        removable = removable || t.node(d)->str("transport") == "USB";
    if (removable && !e.hasOption("noauto") && !e.hasOption("failok"))
        p.warnings << "This is a USB device. If it is not attached at boot, startup stops in single-user mode; "
                      "add noauto or failok to the options to avoid that.";
    if (fs == "ext2fs")
        extMountCheck(t, n, e.hasOption("ro"), p);
    if (!p.blockers.isEmpty())
        return;

    const QString line = Fstab::format(e);
    p.preview = "/etc/fstab\n+ " + line;
    p.changes << "Add one line to /etc/fstab; nothing else in the file is touched";
    p.changes << (swap ? "Swap is not turned on now; it starts at the next boot"
                       : "Nothing is mounted now; the filesystem is mounted at the next boot");
    p.changes << "A copy of the current /etc/fstab is saved by stormd first";
    p.steps.push_back({"Add the entry to /etc/fstab", {}, true, {}, QJsonObject{{"action", "add"}, {"line", line}}});
}

QString fstabRemoveObstacle(const Node &n)
{
    return n.str("mountpoint") == "/" ? QStringLiteral("The entry for the root filesystem cannot be removed here.") : QString();
}

// Changes where, or with which options, an existing entry mounts. The device and
// filesystem type stay as they are; the line keeps its place in the file.
void planFstabChange(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    p.title = QStringLiteral("Change the /etc/fstab entry for %1").arg(n.name);
    p.danger = Danger::Caution;
    p.locks << "file:/etc/fstab";
    if (n.kind != "fstab") {
        p.blockers << "Not an /etc/fstab entry.";
        return;
    }
    const bool swap = n.str("fstype") == "swap";
    const QString oldMp = n.str("mountpoint"), oldOptions = n.str("options");
    const QString mp = swap ? oldMp : params.value("mountpoint").toString(oldMp).trimmed();
    const QString options = params.value("options").toString(oldOptions).trimmed();
    p.facts.push_back({"Entry", QStringLiteral("line %1: %2").arg(n.num("line")).arg(n.str("raw").simplified())});
    static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f#]*$"));
    static const QRegularExpression okOptions(QStringLiteral("^[A-Za-z0-9_=.:/+-]+(,[A-Za-z0-9_=.:/+-]+)*$"));
    if (oldMp == "/" && mp != oldMp)
        p.blockers << "The root filesystem's mount point cannot be changed.";
    else if (!swap && (!okPath.match(mp).hasMatch() || mp.contains("/../") || mp.endsWith("/..")))
        p.blockers << "The mount point must be an absolute path.";
    else if (mp != oldMp && t.contains("fstab:" + mp))
        p.blockers << QStringLiteral("/etc/fstab already has an entry for %1.").arg(mp);
    else if (mp != oldMp && ctx.dirExists && !ctx.dirExists(mp))
        p.blockers << QStringLiteral("%1 is not an existing directory. STORM does not create mount points.").arg(mp);
    if (!okOptions.match(options).hasMatch())
        p.blockers << "Mount options must be a comma-separated list such as rw,noatime.";
    if (p.blockers.isEmpty() && mp == oldMp && options == oldOptions)
        p.blockers << "Nothing would change.";
    if (!p.blockers.isEmpty())
        return;
    FstabEntry e;
    e.device = n.str("device");
    e.mountpoint = mp;
    e.fstype = n.str("fstype");
    e.options = options;
    e.dump = int(n.num("dump"));
    e.pass = int(n.num("pass"));
    const QString line = Fstab::format(e);
    p.preview = QStringLiteral("/etc/fstab\n- %1\n+ %2").arg(n.str("raw"), line);
    p.changes << QStringLiteral("Rewrite line %1 of /etc/fstab; nothing else in the file is touched").arg(n.num("line"));
    p.changes << "This takes effect at the next boot. What is mounted now stays as it is until it is unmounted and mounted again";
    p.changes << "A copy of the current /etc/fstab is saved by stormd first";
    if (mp != oldMp && !mountsOf(t, n.id).isEmpty())
        p.warnings << QStringLiteral("%1 is mounted now and stays there; the new mount point is used from the next boot.").arg(oldMp);
    p.steps.push_back({"Change the entry in /etc/fstab", {}, true, {}, QJsonObject{{"action", "replace"}, {"line", n.str("raw")}, {"newLine", line}}});
}

void planFstabRemove(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Remove %1 from /etc/fstab").arg(n.name);
    p.danger = Danger::Caution;
    p.locks << "file:/etc/fstab";
    if (n.kind != "fstab") {
        p.blockers << "Not an /etc/fstab entry.";
        return;
    }
    const QString why = fstabRemoveObstacle(n);
    if (!why.isEmpty())
        p.blockers << why;
    p.facts.push_back({"Entry", QStringLiteral("line %1: %2").arg(n.num("line")).arg(n.str("raw").simplified())});
    const QString mp = n.str("mountpoint");
    if (n.str("fstype") == "swap")
        p.warnings << "The system will start without this swap space from the next boot.";
    for (const char *sys : {"/usr", "/var", "/tmp", "/boot", "/etc", "/home"})
        if (mp == sys || mp.startsWith(QString(sys) + '/')) {
            p.warnings << QStringLiteral("%1 is part of the running system. Without this entry it is not mounted at the next boot.").arg(mp);
            break;
        }
    if (!p.blockers.isEmpty())
        return;
    p.preview = "/etc/fstab\n- " + n.str("raw");
    p.changes << QStringLiteral("Remove line %1 from /etc/fstab; nothing else in the file is touched").arg(n.num("line"));
    p.changes << "Anything mounted or swapped on now stays that way until it is unmounted or the system restarts";
    p.changes << "A copy of the current /etc/fstab is saved by stormd first";
    p.steps.push_back({"Remove the entry from /etc/fstab", {}, true, {}, QJsonObject{{"action", "remove"}, {"line", n.str("raw")}}});
}

// Says what FreeBSD's driver will do with this particular ext filesystem,
// from its feature flags when stormd could read them.
void extMountCheck(const Topology &t, const Node &n, bool readOnly, Plan &p)
{
    const Node *src = &n;
    if (n.str("ext.native").isEmpty())
        for (const QString &b : t.below(n.id))
            if (!t.node(b)->str("ext.native").isEmpty())
                src = t.node(b);
    const QString native = src->str("ext.native");
    if (native == "none")
        p.blockers << src->str("ext.reason");
    else if (native == "read-only" && !readOnly)
        p.blockers << src->str("ext.reason") + " Mount it read-only instead.";
    else if (native.isEmpty())
        p.warnings << "STORM could not read this filesystem's feature flags (that needs e2fsprogs and the stormd service), so it "
                      "cannot tell whether FreeBSD's ext2fs driver accepts it. The mount may fail or be read-only.";
    if (src->str("ext.features").split(' ').contains("has_journal") && !readOnly)
        p.warnings << "FreeBSD does not use the ext journal. After a crash or power loss, check the filesystem before mounting it again.";
}

}  // namespace planning
}  // namespace storm
