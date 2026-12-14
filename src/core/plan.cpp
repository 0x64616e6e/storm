#include "plan.h"

#include "capabilities.h"
#include "format.h"
#include "ext.h"
#include "fstab.h"
#include "layout.h"

#include <QRegularExpression>

namespace storm {

// ---- JSON ------------------------------------------------------------------

static QJsonArray toArray(const QStringList &l) { return QJsonArray::fromStringList(l); }
static QStringList toList(const QJsonValue &v)
{
    QStringList l;
    for (const QJsonValue &i : v.toArray())
        l << i.toString();
    return l;
}

static QJsonArray exits(const QVector<int> &v)
{
    QJsonArray a;
    for (int i : v)
        a.append(i);
    return a;
}
static QVector<int> exits(const QJsonValue &v)
{
    QVector<int> out;
    for (const QJsonValue &i : v.toArray())
        out << i.toInt();
    return out;
}

QJsonObject Plan::toJson() const
{
    QJsonArray fs, ss;
    for (const Fact &f : facts)
        fs.append(QJsonArray{f.label, f.value});
    for (const Step &s : steps)
        ss.append(QJsonObject{{"description", s.description}, {"argv", toArray(s.argv)}, {"cancelSafe", s.cancelSafe}, {"capture", s.capture}, {"edit", s.edit}, {"stdinBackup", s.stdinBackup}, {"okExits", exits(s.okExits)}});
    QJsonObject fp;
    for (auto i = fingerprints.begin(); i != fingerprints.end(); ++i)
        fp[i.key()] = i.value();
    return {{"id", id}, {"op", op}, {"target", target}, {"title", title}, {"params", params},
            {"danger", static_cast<int>(danger)}, {"facts", fs}, {"changes", toArray(changes)},
            {"affected", toArray(affected)}, {"warnings", toArray(warnings)},
            {"blockers", toArray(blockers)}, {"steps", ss}, {"confirmPrompt", confirmPrompt},
            {"confirmToken", confirmToken}, {"preview", preview}, {"fingerprints", fp}, {"locks", toArray(locks)},
            {"generation", static_cast<qint64>(generation)}, {"requestedBy", requestedBy},
            {"created", created.toString(Qt::ISODate)}};
}

Plan Plan::fromJson(const QJsonObject &o)
{
    Plan p;
    p.id = o["id"].toString();
    p.op = o["op"].toString();
    p.target = o["target"].toString();
    p.title = o["title"].toString();
    p.params = o["params"].toObject();
    p.danger = static_cast<Danger>(o["danger"].toInt());
    for (const QJsonValue &f : o["facts"].toArray())
        p.facts.push_back({f.toArray().at(0).toString(), f.toArray().at(1).toString()});
    p.changes = toList(o["changes"]);
    p.affected = toList(o["affected"]);
    p.warnings = toList(o["warnings"]);
    p.blockers = toList(o["blockers"]);
    for (const QJsonValue &s : o["steps"].toArray())
        p.steps.push_back({s["description"].toString(), toList(s["argv"]), s["cancelSafe"].toBool(true), s["capture"].toString(), s["edit"].toObject(), s["stdinBackup"].toString(), exits(s["okExits"])});
    p.confirmPrompt = o["confirmPrompt"].toString();
    p.confirmToken = o["confirmToken"].toString();
    p.preview = o["preview"].toString();
    const QJsonObject fp = o["fingerprints"].toObject();
    for (auto i = fp.begin(); i != fp.end(); ++i)
        p.fingerprints[i.key()] = i.value().toString();
    p.locks = toList(o["locks"]);
    p.generation = static_cast<quint64>(o["generation"].toDouble());
    p.requestedBy = o["requestedBy"].toString();
    p.created = QDateTime::fromString(o["created"].toString(), Qt::ISODate);
    return p;
}

// ---- Helpers ---------------------------------------------------------------

static QString missingCapability(const Topology &t, const QString &id);

// Filesystems mounted by a FUSE program rather than a kernel driver.
struct FuseMount {
    const char *fs, *capability, *program, *path, *title;
};
static const FuseMount kFuseMounts[] = {
    {"ntfs", "fs.ntfs", "ntfs-3g", "/usr/local/bin/ntfs-3g", "NTFS"},
    {"exfat", "fs.exfat.mount", "mount.exfat-fuse", "/usr/local/sbin/mount.exfat-fuse", "exFAT"},
};
static const FuseMount *fuseMount(const QString &fs)
{
    for (const FuseMount &m : kFuseMounts)
        if (fs == m.fs)
            return &m;
    return nullptr;
}

namespace {

// Filesystems the base system can mount directly with mount -t.
const QStringList kNativeFs{"ufs", "msdosfs", "ext2fs", "cd9660", "udf"};

bool isProvider(const Node &n)
{
    return n.kind == "disk" || n.kind == "partition" || n.kind == "label" || n.kind == "geom";
}

QStringList names(const Topology &t, const QStringList &ids)
{
    QStringList out;
    for (const QString &i : ids)
        out << t.node(i)->name;
    return out;
}

// Why a provider cannot be mounted right now; empty when it can.
QString providerMountObstacle(const Topology &t, const Node &n)
{
    const QStringList mounted = mountsOf(t, n.id);
    if (!mounted.isEmpty())
        return QStringLiteral("Already mounted at %1.").arg(names(t, mounted).join(", "));
    const QString c = contentOf(t, n.id);
    if (c == "zfs-member")
        return "This provider belongs to a ZFS pool; mount its datasets instead.";
    if (c == "swap")
        return "This provider is swap space, not a filesystem.";
    if (c.isEmpty()) {
        if (n.attrs.value("table").isObject())
            return "This device holds a partition table; mount one of its partitions.";
        const bool priv = t.node("meta:discovery") && t.node("meta:discovery")->attrs.value("privileged").toBool();
        return priv ? QStringLiteral("No recognised filesystem on this provider.")
                    : QStringLiteral("Filesystem unknown: signatures can only be probed by the privileged stormd service.");
    }
    if (const FuseMount *m = fuseMount(c)) {
        const QString missing = missingCapability(t, m->capability);
        return missing.isEmpty() ? QString() : "Not available on this system. " + missing;
    }
    if (!kNativeFs.contains(c))
        return QStringLiteral("STORM cannot mount '%1' filesystems yet.").arg(c);
    return {};
}

QString datasetMountObstacle(const Node &n)
{
    if (n.str("type") != "filesystem")
        return "Volumes are not mounted directly.";
    if (n.str("mounted") == "yes")
        return QStringLiteral("Already mounted at %1.").arg(n.str("mountpoint"));
    if (n.str("canmount") == "off")
        return "The dataset has canmount=off.";
    const QString mp = n.str("mountpoint");
    if (mp == "none" || mp == "legacy" || mp == "-")
        return QStringLiteral("The dataset's mountpoint is '%1'; set a mountpoint first.").arg(mp);
    return {};
}

QString unmountObstacle(const Topology &t, const Node &mount)
{
    if (mount.name == "/")
        return "The root filesystem cannot be unmounted.";
    QStringList children;
    for (const QString &a : t.above(mount.id))
        if (t.node(a)->kind == "mount")
            children << t.node(a)->name;
    if (!children.isEmpty())
        return QStringLiteral("Unmount %1 first: mounted below %2.").arg(children.join(", "), mount.name);
    return {};
}

QString scrubObstacle(const Node &pool)
{
    const QString st = pool.str("state");
    if (st != "ONLINE" && st != "DEGRADED")
        return QStringLiteral("Pool is %1; it cannot be scrubbed in this state.").arg(st);
    const QJsonObject scan = pool.attrs.value("scan").toObject();
    if (scan.value("state").toString() == "SCANNING")
        return QStringLiteral("A %1 is already in progress on this pool.").arg(scan.value("function").toString().toLower());
    return {};
}

QStringList descendants(const Topology &t, const QString &dataset)
{
    QStringList out{dataset};
    for (int i = 0; i < out.size(); ++i)
        for (const QString &a : t.above(out[i]))
            if (t.node(a)->kind == "dataset" && t.relation(out[i], a) == "child")
                out << a;
    return out;
}

void describeBacking(const Topology &t, const QString &id, Plan &p)
{
    for (const QString &d : rootDisks(t, id)) {
        const Node *n = t.node(d);
        QString v = n->name;
        if (!n->str("descr").isEmpty()) v += " — " + n->str("descr");
        if (n->num("size") > 0) v += ", " + humanSize(n->num("size"));
        if (!n->str("ident").isEmpty()) v += ", serial " + n->str("ident");
        p.facts.push_back({"Device", v});
    }
}

}  // namespace

// ---- Actions ---------------------------------------------------------------

static QString tableObstacle(const Topology &t, const Node &n);
static QString fstabAddObstacle(const Topology &t, const Node &n);
static QString fstabRemoveObstacle(const Node &n);
static QString tableCreateObstacle(const Topology &t, const Node &n);
static QStringList backupsFor(const Topology &t, const Node &n);
static QStringList inUseReasons(const Topology &t, const Node &n);
static QString inUseReasonFor(const Topology &t, const Node &n) { return inUseReasons(t, n).value(0); }
static void partitionActions(const Topology &t, const Node &n, QVector<Action> &out);
static void formatActions(const Topology &t, const Node &n, QVector<Action> &out);
static void appendMountSteps(const Topology &t, const QString &fs, const QString &dev, const QString &mp, bool readOnly,
                             const QString &description, Plan &p);
static void extMountCheck(const Topology &t, const Node &n, bool readOnly, Plan &p);
static void planFsCheck(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
static void planExtResize(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);

QVector<Action> actionsFor(const Topology &t, const QString &nodeId)
{
    QVector<Action> out;
    const Node *n = t.node(nodeId);
    if (!n)
        return out;

    auto fstabRemoveAction = [&](const QString &entryId) {
        const Node *e = t.node(entryId);
        const QString why = fstabRemoveObstacle(*e);
        out.push_back({"fstab.remove", entryId, QStringLiteral("Remove %1 from /etc/fstab").arg(e->name), why.isEmpty(), why, {}});
    };
    auto unmountAction = [&](const QString &mountId) {
        const Node *m = t.node(mountId);
        const QString why = unmountObstacle(t, *m);
        out.push_back({"unmount", mountId, "Unmount " + m->name, why.isEmpty(), why, {}});
    };

    if (isProvider(*n)) {
        const QStringList mounted = mountsOf(t, nodeId);
        if (mounted.isEmpty()) {
            const QString why = providerMountObstacle(t, *n);
            out.push_back({"mount", nodeId, "Mount now", why.isEmpty(), why,
                           {{"mountpoint", "Mount point (existing directory)", "string", ""},
                            {"readonly", "Mount read-only", "bool", false}}});
        }
        for (const QString &m : mounted)
            unmountAction(m);
        if (n->attrs.value("table").isObject()) {
            const QString why = tableObstacle(t, *n);
            out.push_back({"gpart.destroy", nodeId, "Destroy partition table", why.isEmpty(), why, {}});
            out.push_back({"gpart.backup", nodeId, "Save partition table", true, {}, {}});
            if (n->attrs.value("table").toObject().value("state").toString() == "CORRUPT")
                out.push_back({"gpart.recover", nodeId, "Repair partition table", true, {}, {}});
        } else if (n->kind == "disk" || n->kind == "geom" || n->str("type") == "freebsd") {
            const QString why = tableCreateObstacle(t, *n);
            out.push_back({"gpart.create", nodeId, "Create partition table", why.isEmpty(), why,
                           {{"scheme", "Scheme", "choice", "GPT", {"GPT", "MBR", "BSD"}}}});
        }
        const QStringList saved = backupsFor(t, *n);
        if (!saved.isEmpty()) {
            const QString why = inUseReasonFor(t, *n);
            out.push_back({"gpart.restore", nodeId, "Restore saved partition table", why.isEmpty(), why,
                           {{"backup", "Saved table (newest first)", "choice", saved.first(), saved}}});
        }
        partitionActions(t, *n, out);
        formatActions(t, *n, out);
        const QStringList entries = fstabOf(t, nodeId);
        const QString content = contentOf(t, nodeId);
        if (entries.isEmpty() && (!content.isEmpty() || !n->attrs.value("table").isObject())) {
            const QString why = fstabAddObstacle(t, *n);
            if (content == "swap")
                out.push_back({"fstab.add", nodeId, "Use as swap at boot (add to /etc/fstab)", why.isEmpty(), why, {}});
            else
                out.push_back({"fstab.add", nodeId, "Mount at boot (add to /etc/fstab)", why.isEmpty(), why,
                               {{"mountpoint", "Mount point (existing directory)", "string", ""},
                                {"options", "Mount options", "string", "rw"}}});
        }
        for (const QString &e : entries)
            fstabRemoveAction(e);
    } else if (n->kind == "fstab") {
        fstabRemoveAction(nodeId);
    } else if (n->kind == "dataset") {
        for (const QString &e : fstabOf(t, nodeId))
            fstabRemoveAction(e);
        if (n->str("mounted") == "yes") {
            for (const QString &m : mountsOf(t, nodeId))
                unmountAction(m);
        } else if (n->str("type") == "filesystem") {
            const QString why = datasetMountObstacle(*n);
            out.push_back({"mount", nodeId, "Mount now", why.isEmpty(), why, {}});
        }
        out.push_back({"zfs.snapshot", nodeId, "Create snapshot", true, {},
                       {{"name", "Snapshot name", "string", "@timestamp"},
                        {"recursive", "Include all descendant datasets", "bool", false}}});
    } else if (n->kind == "mount") {
        unmountAction(nodeId);
    } else if (n->kind == "pool") {
        const QString why = scrubObstacle(*n);
        out.push_back({"zpool.scrub", nodeId, "Start scrub", why.isEmpty(), why, {}});
    }
    return out;
}

// ---- Planning --------------------------------------------------------------

static void planMount(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p)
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

static void planUnmount(const Topology &t, const Node &m, Plan &p)
{
    p.title = QStringLiteral("Unmount %1").arg(m.name);
    p.danger = Danger::Caution;
    if (m.kind != "mount") {
        p.blockers << "Not a mounted filesystem.";
        return;
    }
    const QString why = unmountObstacle(t, m);
    if (!why.isEmpty())
        p.blockers << why;
    p.facts.push_back({"Mounted", QStringLiteral("%1 (%2) from %3").arg(m.name, m.str("fstype"), m.str("source"))});
    describeBacking(t, m.id, p);
    for (const char *sys : {"/usr", "/var", "/tmp", "/boot", "/etc", "/home"})
        if (m.name == sys || m.name.startsWith(QString(sys) + '/')) {
            p.warnings << QStringLiteral("%1 is part of the running system; unmounting it can disrupt services and sessions.").arg(m.name);
            break;
        }
    p.warnings << "Open files are checked by the kernel when the command runs: if anything is still using "
                  "the filesystem the unmount fails with 'Device busy'. STORM never forces an unmount here.";
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("%1 will no longer be accessible until it is mounted again").arg(m.name);
    p.changes << "Persistent configuration (/etc/fstab, ZFS properties) is not changed";
    if (m.str("fstype") == "zfs")
        p.steps.push_back({"Unmount the dataset", {"zfs", "unmount", m.str("source")}, true});
    else
        p.steps.push_back({"Unmount the filesystem", {"umount", m.name}, true});
}

static void planSnapshot(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString name = params.value("name").toString();
    const bool recursive = params.value("recursive").toBool();
    p.title = QStringLiteral("Snapshot %1@%2%3").arg(n.name, name, recursive ? " (recursive)" : "");
    if (n.kind != "dataset") {
        p.blockers << "Snapshots can only be taken of ZFS datasets.";
        return;
    }
    static const QRegularExpression okName(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.:-]{0,127}$"));
    if (!okName.match(name).hasMatch()) {
        p.blockers << "Snapshot names may contain letters, digits and _ . : - and must start with a letter or digit.";
        return;
    }
    const QStringList sets = recursive ? descendants(t, n.id) : QStringList{n.id};
    for (const QString &d : sets) {
        const QString snap = t.node(d)->name + '@' + name;
        if (t.contains("snapshot:" + snap))
            p.blockers << QStringLiteral("%1 already exists.").arg(snap);
        p.affected << snap;
    }
    p.facts.push_back({"Dataset", n.name});
    p.facts.push_back({"Snapshots created", QString::number(p.affected.size())});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Create %1 snapshot(s); no existing data is modified").arg(p.affected.size());
    QStringList argv{"zfs", "snapshot"};
    if (recursive)
        argv << "-r";
    argv << n.name + '@' + name;
    p.steps.push_back({"Create the snapshot atomically", argv, true});
}

// Why the contents of a provider cannot be destroyed right now: everything
// built on it that is live. Empty when nothing is using it.
static QStringList inUseReasons(const Topology &t, const Node &n)
{
    QStringList why;
    QStringList stack = t.allAbove(n.id);
    QStringList pools;
    for (const QString &id : stack) {
        const Node *a = t.node(id);
        if (a->kind == "mount" && a->str("fstype") != "zfs" && !t.below(id).isEmpty() && t.node(t.below(id).first())->kind != "mount")
            why << QStringLiteral("Unmount %1 first (mounted from %2).").arg(a->name, a->str("source"));
        else if (a->kind == "swap")
            why << QStringLiteral("Turn off swap on %1 first.").arg(a->name);
        else if (a->kind == "pool")
            pools << a->name;
        else if (a->kind == "geom")
            why << QStringLiteral("%1 is part of %2 (GEOM %3); remove it from there first.").arg(n.name, a->name, a->str("class"));
    }
    // ZFS mounts and nested mounts are consequences of the pool or parent mount; report pools once.
    for (const QString &p : pools)
        why << QStringLiteral("%1 holds part of the imported ZFS pool '%2'; export the pool or remove the device from it first.").arg(n.name, p);
    // Anything else that has the device open, which the topology cannot name.
    stack.prepend(n.id);
    if (why.isEmpty()) {
        static const QRegularExpression mode(QStringLiteral("^r(\\d+)w(\\d+)e(\\d+)$"));
        for (const QString &id : stack) {
            const auto m = mode.match(t.node(id)->str("mode"));
            if (m.hasMatch() && (m.captured(2).toInt() > 0 || m.captured(3).toInt() > 0)) {
                why << QStringLiteral("%1 is open for writing by something STORM cannot identify.").arg(t.node(id)->name);
                break;
            }
        }
    }
    return why;
}

// Common to every operation that destroys what is on a provider: marks the
// plan destructive, states what is there now, blocks while anything is using
// it, and requires the device's serial suffix to be typed.
static void guardDestructive(const Topology &t, const Node &n, Plan &p)
{
    p.danger = Danger::Destructive;
    describeBacking(t, n.id, p);
    QStringList data;
    QStringList all = t.allAbove(n.id);
    all.prepend(n.id);
    for (const QString &id : all) {
        const Node *a = t.node(id);
        if (a->kind != "partition" && a->kind != "disk" && a->kind != "geom")
            continue;
        const QString c = a->str("content");
        if (c.isEmpty() && a->attrs.contains("table"))
            continue;
        QString d = QStringLiteral("%1: %2").arg(a->name, c.isEmpty() ? QStringLiteral("unknown content") : c);
        if (a->kind == "partition")
            d += QStringLiteral(", %1").arg(humanSize(a->num("size")));
        if (!a->str("label").isEmpty())
            d += QStringLiteral(", label \"%1\"").arg(a->str("label"));
        data << d;
    }
    p.facts.push_back({"Current data", data.isEmpty() ? QStringLiteral("Nothing recognised — not necessarily empty") : data.join("; ")});
    const QStringList busy = inUseReasons(t, n);
    p.facts.push_back({"In use", busy.isEmpty() ? QStringLiteral("No") : QStringLiteral("Yes")});
    p.blockers << busy;
    for (const QString &id : all) {
        if (t.node(id)->kind == "fstab")
            p.warnings << QStringLiteral("/etc/fstab still lists %1 (%2). Remove that entry too, or the next boot may stop in single-user mode.")
                              .arg(t.node(id)->str("device"), t.node(id)->name);
        const QString type = t.node(id)->str("type");
        if (type == "efi" || type == "freebsd-boot" || type == "bios-boot")
            p.warnings << QStringLiteral("%1 is a boot partition (%2). If this machine boots from this device it will no longer start.")
                              .arg(t.node(id)->name, type);
    }

    const QStringList disks = rootDisks(t, n.id);
    const QString serial = disks.size() == 1 ? t.node(disks.first())->str("ident") : QString();
    static const QRegularExpression plain(QStringLiteral("^[A-Za-z0-9_-]{4}$"));
    if (plain.match(serial.right(4)).hasMatch()) {
        p.confirmToken = serial.right(4);
        p.confirmPrompt = QStringLiteral("Type the last 4 characters of the serial number of %1 to confirm:").arg(t.node(disks.first())->name);
    } else {
        p.confirmToken = n.name;
        p.confirmPrompt = QStringLiteral("This device reports no usable serial number. Type its name (%1) to confirm:").arg(n.name);
    }
}

static QString tableObstacle(const Topology &t, const Node &n)
{
    if (!n.attrs.value("table").isObject())
        return "There is no partition table on this device.";
    return inUseReasons(t, n).value(0);
}

static void planDestroyTable(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Destroy the partition table on %1").arg(n.name);
    if (!n.attrs.value("table").isObject()) {
        p.blockers << "There is no partition table on this device.";
        return;
    }
    guardDestructive(t, n, p);
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "partition")
            p.affected << t.node(a)->name;
    p.facts.push_back({"Partition table", QStringLiteral("%1, %2 partition(s)")
                           .arg(n.attrs.value("table").toObject().value("scheme").toString()).arg(p.affected.size())});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Remove the partition table and all %1 partition entries from %2").arg(p.affected.size()).arg(n.name);
    p.changes << "The data inside the partitions is not overwritten, but becomes unreachable";
    p.changes << "A copy of the current table is saved by stormd first; if that fails, nothing is changed";
    p.warnings << "Getting the partitions back afterwards means restoring the saved table by hand with gpart restore.";
    p.steps.push_back({"Save the current partition table", {"gpart", "backup", n.name}, true, "gpart-backup-" + n.name});
    p.steps.push_back({"Destroy the partition table", {"gpart", "destroy", "-F", n.name}, false, {}});
}

static bool hasTable(const Node &n) { return n.attrs.value("table").isObject(); }

// Device name as it appears in a backup file name. Must match the label rule
// in stormd's JobManager::saveBackup.
static QString backupName(QString device)
{
    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9._-]"));
    return device.replace(unsafe, "_");
}

// Saved tables taken from a device of this name, newest first.
static QStringList backupsFor(const Topology &t, const Node &n)
{
    QStringList out;
    for (const QString &id : t.ofKind("backup"))
        if (t.node(id)->str("device") == backupName(n.name))
            out << t.node(id)->name;
    std::sort(out.begin(), out.end(), std::greater<QString>());
    return out;
}

static QString tableCreateObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 already has a %2 partition table; destroy it first.")
            .arg(n.name, n.attrs.value("table").toObject().value("scheme").toString());
    return inUseReasons(t, n).value(0);
}

static void planCreateTable(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString scheme = params.value("scheme").toString().toUpper();
    p.title = QStringLiteral("Create a %1 partition table on %2").arg(scheme.isEmpty() ? QStringLiteral("…") : scheme, n.name);
    if (!isProvider(n)) {
        p.blockers << "Partition tables can only be created on disks and GEOM providers.";
        return;
    }
    if (hasTable(n)) {
        p.blockers << tableCreateObstacle(t, n);
        return;
    }
    if (scheme != "GPT" && scheme != "MBR" && scheme != "BSD") {
        p.blockers << "Choose GPT, MBR or BSD.";
        return;
    }
    guardDestructive(t, n, p);
    const qint64 sectors = n.num("size") / qMax<qint64>(n.num("sectorsize"), 1);
    if (scheme != "GPT" && sectors > 0xFFFFFFFFLL)
        p.blockers << QStringLiteral("%1 cannot address a device of %2; use GPT.").arg(scheme, humanSize(n.num("size")));
    if (scheme == "MBR")
        p.warnings << "MBR is a legacy scheme: four primary partitions and at most 2 TiB. Use GPT unless something requires MBR.";
    if (scheme == "BSD" && n.kind != "partition")
        p.warnings << "BSD disklabels are normally created inside an MBR slice, not on a whole disk.";
    if (!p.blockers.isEmpty())
        return;
    const QString content = contentOf(t, n.id);
    if (!content.isEmpty())
        p.changes << QStringLiteral("Overwrite the start of the %1 data on %2, which makes it unusable").arg(content, n.name);
    p.changes << QStringLiteral("Write an empty %1 partition table to %2").arg(scheme, n.name);
    p.changes << "The device has no partitions afterwards, and nothing is formatted";
    p.steps.push_back({"Create the partition table", {"gpart", "create", "-s", scheme.toLower(), n.name}, false});
}

static void planBackupTable(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Save the partition table of %1").arg(n.name);
    if (!hasTable(n)) {
        p.blockers << "There is no partition table on this device.";
        return;
    }
    p.facts.push_back({"Partition table", n.attrs.value("table").toObject().value("scheme").toString()});
    p.changes << "Nothing on the device is changed";
    p.changes << "A copy of the partition table is saved in stormd's backup directory, readable by root only";
    p.steps.push_back({"Save the current partition table", {"gpart", "backup", n.name}, true, "gpart-backup-" + n.name});
}

static void planRestoreTable(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString file = params.value("backup").toString();
    p.title = QStringLiteral("Restore a saved partition table onto %1").arg(n.name);
    const Node *b = t.node("backup:" + file);
    if (!isProvider(n) || !b || b->str("device") != backupName(n.name)) {
        p.blockers << QStringLiteral("There is no saved partition table with that name taken from a device called %1.").arg(n.name);
        return;
    }
    guardDestructive(t, n, p);

    // gpart backup format: "<SCHEME> <entries>" then "<index> <type> <start> <size> [label] [attributes]".
    const QStringList rows = b->str("contents").split('\n', Qt::SkipEmptyParts);
    static const QRegularExpression space(QStringLiteral("\\s+"));
    qint64 needed = 0;
    bool wellFormed = rows.size() >= 1 && rows[0].split(space, Qt::SkipEmptyParts).size() == 2;
    for (int i = 1; i < rows.size() && wellFormed; ++i) {
        const QStringList f = rows[i].split(space, Qt::SkipEmptyParts);
        bool a = false, c = false;
        const qint64 start = f.value(2).toLongLong(&a), size = f.value(3).toLongLong(&c);
        wellFormed = f.size() >= 4 && a && c && start >= 0 && size > 0;
        needed = qMax(needed, start + size);
    }
    const qint64 sectors = n.num("size") / qMax<qint64>(n.num("sectorsize"), 1);
    if (!wellFormed)
        p.blockers << "The saved file is not a valid gpart backup.";
    else if (needed > sectors)
        p.blockers << QStringLiteral("The saved table needs %1 sectors but %2 has %3; it was taken from a different, larger device.")
                          .arg(needed).arg(n.name).arg(sectors);
    p.facts.push_back({"Saved table", QStringLiteral("%1, %2 partition(s), saved %3").arg(b->str("scheme")).arg(qMax(rows.size() - 1, 0)).arg(b->str("taken"))});
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "partition")
            p.affected << t.node(a)->name;
    p.warnings << "A device name is not an identity: make sure this is the same physical device the table was saved from.";
    if (!p.blockers.isEmpty())
        return;
    p.preview = QStringLiteral("Partition table to be written to %1\n%2").arg(n.name, b->str("contents").trimmed());
    if (hasTable(n)) {
        p.changes << QStringLiteral("Replace the current partition table on %1 (%2 partitions) with the saved one").arg(n.name).arg(p.affected.size());
        p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
        p.steps.push_back({"Save the current partition table", {"gpart", "backup", n.name}, true, "gpart-backup-" + n.name});
    } else {
        p.changes << QStringLiteral("Write the saved partition table to %1").arg(n.name);
    }
    p.changes << "Only the table is written. Partitions are usable again only if their data is still where the table says it is";
    p.steps.push_back({"Write the saved partition table", {"gpart", "restore", "-F", "-l", n.name}, false, {}, {}, file});
}

static void planRecoverTable(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Repair the partition table on %1").arg(n.name);
    p.danger = Danger::Caution;
    const QString state = n.attrs.value("table").toObject().value("state").toString();
    if (!hasTable(n) || state != "CORRUPT") {
        p.blockers << (hasTable(n) ? QStringLiteral("The partition table is not reported as corrupt (state: %1).").arg(state)
                                   : QStringLiteral("There is no partition table on this device."));
        return;
    }
    p.facts.push_back({"Partition table", QStringLiteral("%1, state %2").arg(n.attrs.value("table").toObject().value("scheme").toString(), state)});
    p.changes << "Rebuild the damaged copy of the partition table from the intact one";
    p.changes << "Partition entries and the data inside them are not changed";
    p.warnings << "A table usually becomes corrupt because the device changed size or something overwrote its start or end. "
                  "If you do not know why, find out before repairing.";
    p.steps.push_back({"Repair the partition table", {"gpart", "recover", n.name}, false});
}

// ---- Partitions ------------------------------------------------------------

static const Node *tableOwner(const Topology &t, const Node &part)
{
    for (const QString &b : t.below(part.id))
        if (hasTable(*t.node(b)))
            return t.node(b);
    return nullptr;
}

static QStringList partitionTypes(const QString &scheme)
{
    if (scheme == "GPT")
        return {"freebsd-ufs", "freebsd-zfs", "freebsd-swap", "efi", "freebsd-boot", "ms-basic-data", "linux-data", "linux-swap"};
    if (scheme == "MBR")
        return {"freebsd", "fat32", "fat32lba", "ntfs", "linux-data", "efi"};
    if (scheme == "BSD")
        return {"freebsd-ufs", "freebsd-swap", "freebsd-zfs"};
    return {};  // schemes STORM shows but does not edit
}

// "512M", "20G", "1.5T" -> bytes (binary units); -1 when not understood.
static qint64 parseSize(const QString &text)
{
    static const QRegularExpression re(QStringLiteral("^(\\d+(?:\\.\\d+)?)\\s*([KMGT])(?:iB|B)?$"),
                                       QRegularExpression::CaseInsensitiveOption);
    const auto m = re.match(text.trimmed());
    if (!m.hasMatch())
        return -1;
    double v = m.captured(1).toDouble();
    for (int i = QStringLiteral("KMGT").indexOf(m.captured(2).toUpper()); i >= 0; --i)
        v *= 1024.0;
    return v >= 1 && v < 9e18 ? static_cast<qint64>(v) : -1;
}

static QString regionChoice(const Region &r)
{
    return QStringLiteral("%1 — %2 free (sectors %1 to %3)").arg(r.start).arg(humanSize(r.bytes)).arg(r.end);
}

static QString scheme(const Node &owner)
{
    return owner.attrs.value("table").toObject().value("scheme").toString();
}

static QString tableEditObstacle(const Node &owner)
{
    const QString state = owner.attrs.value("table").toObject().value("state").toString();
    if (!state.isEmpty() && state != "OK")
        return QStringLiteral("The partition table on %1 is %2; repair it first.").arg(owner.name, state);
    if (partitionTypes(scheme(owner)).isEmpty())
        return QStringLiteral("STORM cannot edit %1 partition tables.").arg(scheme(owner));
    return {};
}

static Step saveTableStep(const Node &owner)
{
    return {"Save the current partition table", {"gpart", "backup", owner.name}, true, "gpart-backup-" + owner.name};
}

// A GPT label must be valid and must not collide with one already exposed as /dev/gpt/<label>.
static QString labelObstacle(const Topology &t, const Node &owner, const QString &label)
{
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,36}$"));
    if (scheme(owner) != "GPT")
        return "Only GPT partitions have labels.";
    if (!ok.match(label).hasMatch())
        return "Labels may contain letters, digits and _ . - and be at most 36 characters.";
    if (t.contains("label:gpt/" + label))
        return QStringLiteral("The label '%1' is already in use; /dev/gpt/%1 would be ambiguous.").arg(label);
    return {};
}

static void planAddPartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Add a partition to %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!hasTable(n)) {
        p.blockers << "There is no partition table on this device; create one first.";
        return;
    }
    const QString why = tableEditObstacle(n);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    const Layout layout = partitionLayout(t, n.id);
    const qint64 wanted = params.value("region").toString().section(' ', 0, 0).toLongLong();
    Region region;
    int used = 0;
    for (const Region &r : layout.regions) {
        used += !r.free;
        if (r.free && r.start == wanted)
            region = r;
    }
    if (!region.free) {
        p.blockers << "That free region no longer exists.";
        return;
    }
    const int entries = n.attrs.value("table").toObject().value("entries").toInt();
    if (entries > 0 && used >= entries)
        p.blockers << QStringLiteral("The %1 table on %2 is full (%3 entries).").arg(scheme(n), n.name).arg(entries);
    const QString type = params.value("type").toString();
    if (!partitionTypes(scheme(n)).contains(type))
        p.blockers << QStringLiteral("'%1' is not a partition type STORM offers for %2.").arg(type, scheme(n));
    const QString label = params.value("label").toString();
    if (!label.isEmpty()) {
        const QString bad = labelObstacle(t, n, label);
        if (!bad.isEmpty())
            p.blockers << bad;
    }

    // Start on a 1 MiB boundary when the region allows it, otherwise 4 KiB; sizes in 4 KiB steps.
    const qint64 ss = layout.sectorSize, k4 = qMax<qint64>(4096 / ss, 1), m1 = qMax<qint64>(1048576 / ss, 1);
    auto roundUp = [](qint64 v, qint64 to) { return (v + to - 1) / to * to; };
    qint64 start = roundUp(region.start, m1);
    if (region.end + 1 - start < m1)
        start = roundUp(region.start, k4);
    const qint64 available = (region.end + 1 - start) / k4 * k4;
    qint64 sectors = available;
    const QString sizeText = params.value("size").toString().trimmed();
    if (!sizeText.isEmpty()) {
        const qint64 bytes = parseSize(sizeText);
        sectors = bytes < 0 ? 0 : bytes / ss / k4 * k4;
        if (bytes < 0)
            p.blockers << "Give the size as a number with a unit, such as 512M or 20G, or leave it empty to use the whole region.";
        else if (sectors <= 0 || sectors > available)
            p.blockers << QStringLiteral("The region can hold a partition of at most %1.").arg(humanSize(available * ss));
    }
    if (available <= 0)
        p.blockers << "The free region is too small for an aligned partition.";

    describeBacking(t, n.id, p);
    p.facts.push_back({"Partition table", QStringLiteral("%1, %2 partition(s)").arg(scheme(n)).arg(used)});
    p.facts.push_back({"Free region", QStringLiteral("sectors %1 to %2, %3").arg(region.start).arg(region.end).arg(humanSize(region.bytes))});
    if (start != region.start)
        p.facts.push_back({"Alignment", QStringLiteral("starts at sector %1, the next %2 boundary").arg(start)
                                            .arg(start % m1 == 0 ? QStringLiteral("1 MiB") : QStringLiteral("4 KiB"))});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Create a %1 partition of %2 at sectors %3 to %4 of %5%6")
                     .arg(type, humanSize(sectors * ss)).arg(start).arg(start + sectors - 1)
                     .arg(n.name, label.isEmpty() ? QString() : QStringLiteral(", labelled \"%1\"").arg(label));
    p.changes << "The new partition is empty: no filesystem is created";
    p.changes << "Existing partitions and their data are not touched";
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    QStringList argv{"gpart", "add", "-t", type, "-b", QString::number(start), "-s", QString::number(sectors)};
    if (!label.isEmpty())
        argv << "-l" << label;
    argv << n.name;
    p.steps.push_back(saveTableStep(n));
    p.steps.push_back({"Add the partition", argv, false});
}

static QString partitionDeleteObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 contains its own partition table; destroy that first.").arg(n.name);
    return inUseReasons(t, n).value(0);
}

static void planDeletePartition(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Delete partition %1").arg(n.name);
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner) {
        p.blockers << "Not a partition.";
        return;
    }
    if (hasTable(n)) {
        p.blockers << partitionDeleteObstacle(t, n);
        return;
    }
    guardDestructive(t, n, p);
    const QString why = tableEditObstacle(*owner);
    if (!why.isEmpty())
        p.blockers << why;
    p.affected << n.name;
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Remove %1 (%2, %3) from the %4 table on %5")
                     .arg(n.name, n.str("type"), humanSize(n.num("size")), scheme(*owner), owner->name);
    p.changes << "The data inside is not overwritten, but becomes unreachable";
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    p.steps.push_back(saveTableStep(*owner));
    p.steps.push_back({"Delete the partition", {"gpart", "delete", "-i", n.str("index"), owner->name}, false});
}

static void planResizePartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Resize partition %1").arg(n.name);
    p.danger = Danger::Caution;
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner) {
        p.blockers << "Not a partition.";
        return;
    }
    const QString why = tableEditObstacle(*owner);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    // The partition can extend up to the next partition, or the end of the table.
    const Layout layout = partitionLayout(t, owner->id);
    const qint64 ss = layout.sectorSize, k4 = qMax<qint64>(4096 / ss, 1);
    const qint64 start = n.num("start"), current = n.num("end") - start + 1;
    qint64 limit = layout.last;
    for (const Region &r : layout.regions)
        if (!r.free && r.start > start)
            limit = qMin(limit, r.start - 1);
    const qint64 most = (limit + 1 - start) / k4 * k4;
    const QString sizeText = params.value("size").toString().trimmed();
    // With no size given this only ever grows: a partition already at the limit
    // (or ending off a 4 KiB boundary just short of it) is left alone.
    qint64 target = qMax(most, current);
    if (!sizeText.isEmpty()) {
        const qint64 bytes = parseSize(sizeText);
        if (bytes < 0) {
            p.blockers << "Give the size as a number with a unit, such as 512M or 20G, or leave it empty to grow into the free space after the partition.";
            return;
        }
        target = bytes / ss / k4 * k4;
    }
    if (target <= 0)
        p.blockers << "The new size is too small.";
    else if (target == current)
        p.blockers << (sizeText.isEmpty() ? QStringLiteral("There is no free space directly after %1 to grow into.").arg(n.name)
                                          : QStringLiteral("%1 already has that size.").arg(n.name));
    else if (target > most)
        p.blockers << QStringLiteral("%1 can grow to at most %2; the next partition or the end of the table is in the way. "
                                     "Partitions cannot be moved.").arg(n.name, humanSize(most * ss));
    if (target > 0 && target < current) {
        guardDestructive(t, n, p);  // also blocks while in use
        p.warnings << "Shrink the filesystem inside first. Anything stored beyond the new end of the partition is lost.";
    } else {
        describeBacking(t, n.id, p);
        p.warnings << "Only the partition grows. The filesystem or pool inside keeps its size until it is grown separately "
                      "(growfs for UFS, zpool online -e for ZFS).";
    }
    p.facts.push_back({"Current size", humanSize(current * ss)});
    p.facts.push_back({"New size", humanSize(target * ss)});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("%1 %2 from %3 to %4; its start does not move")
                     .arg(target < current ? "Shrink" : "Grow", n.name, humanSize(current * ss), humanSize(target * ss));
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    p.steps.push_back(saveTableStep(*owner));
    p.steps.push_back({"Resize the partition", {"gpart", "resize", "-i", n.str("index"), "-s", QString::number(target), owner->name}, false});
}

static void planModifyPartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Change the type or label of %1").arg(n.name);
    p.danger = Danger::Caution;
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner) {
        p.blockers << "Not a partition.";
        return;
    }
    const QString why = tableEditObstacle(*owner);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    describeBacking(t, n.id, p);
    QStringList args;
    const QString type = params.value("type").toString(), label = params.value("label").toString();
    if (!type.isEmpty() && type != n.str("type")) {
        if (!partitionTypes(scheme(*owner)).contains(type))
            p.blockers << QStringLiteral("'%1' is not a partition type STORM offers for %2.").arg(type, scheme(*owner));
        args << "-t" << type;
        p.changes << QStringLiteral("Change the type of %1 from %2 to %3").arg(n.name, n.str("type"), type);
        p.warnings << QStringLiteral("The type only says how the partition is meant to be used. It does not convert what is inside%1.")
                          .arg(contentOf(t, n.id).isEmpty() ? QString() : QStringLiteral(" (currently %1)").arg(contentOf(t, n.id)));
    }
    if (params.contains("label") && label != n.str("label")) {
        const QString bad = label.isEmpty() ? (scheme(*owner) == "GPT" ? QString() : QStringLiteral("Only GPT partitions have labels."))
                                            : labelObstacle(t, *owner, label);
        if (!bad.isEmpty())
            p.blockers << bad;
        // Whatever refers to /dev/gpt/<old label> stops working when the label goes away.
        const QString old = "label:gpt/" + n.str("label");
        QStringList users;
        for (const QString &u : t.above(old))
            users << (t.node(u)->kind == "mount" ? "mounted at " : t.node(u)->kind == "fstab" ? "/etc/fstab entry " : t.node(u)->kind + " ") + t.node(u)->name;
        if (!n.str("label").isEmpty() && !users.isEmpty())
            p.blockers << QStringLiteral("%1 is in use under the name /dev/gpt/%2 (%3); changing the label would break that.")
                              .arg(n.name, n.str("label"), users.join(", "));
        args << "-l" << label;
        p.changes << (label.isEmpty() ? QStringLiteral("Remove the label \"%1\" from %2").arg(n.str("label"), n.name)
                                      : QStringLiteral("Label %1 as \"%2\"%3").arg(n.name, label,
                                            n.str("label").isEmpty() ? QString() : QStringLiteral(" instead of \"%1\"").arg(n.str("label"))));
    }
    if (args.isEmpty())
        p.blockers << "Nothing would change.";
    if (!p.blockers.isEmpty()) {
        p.changes.clear();
        return;
    }
    p.changes << "The data inside the partition is not touched";
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    p.steps.push_back(saveTableStep(*owner));
    p.steps.push_back({"Change the partition entry", QStringList{"gpart", "modify", "-i", n.str("index")} + args + QStringList{owner->name}, false});
}

// Actions offered on a partition table and on a partition; declared here, used by actionsFor.
static void partitionActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (hasTable(n)) {
        QString why = tableEditObstacle(n);
        QStringList regions;
        QString largest;
        qint64 best = 0;
        for (const Region &r : partitionLayout(t, n.id).regions) {
            if (!r.free)
                continue;
            regions << regionChoice(r);
            if (r.bytes > best) {
                best = r.bytes;
                largest = regions.last();
            }
        }
        if (why.isEmpty() && regions.isEmpty())
            why = "There is no free space of at least 1 MiB in this partition table.";
        const QStringList types = partitionTypes(scheme(n));
        QVector<ParamSpec> params{{"region", "Free region", "choice", largest, regions},
                                  {"size", "Size (e.g. 20G; empty = whole region)", "string", ""},
                                  {"type", "Partition type", "choice", types.value(0), types}};
        if (scheme(n) == "GPT")
            params.push_back({"label", "Label (optional)", "string", ""});
        out.push_back({"gpart.add", n.id, "Add partition", why.isEmpty(), why, params});
    }
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner)
        return;
    const QString editWhy = tableEditObstacle(*owner);
    QString why = partitionDeleteObstacle(t, n);
    if (why.isEmpty())
        why = editWhy;
    out.push_back({"gpart.delete", n.id, "Delete partition", why.isEmpty(), why, {}});
    out.push_back({"gpart.resize", n.id, "Resize partition", editWhy.isEmpty(), editWhy,
                   {{"size", "New size (e.g. 20G; empty = grow into the free space after it)", "string", ""}}});
    QStringList types = partitionTypes(scheme(*owner));
    if (!types.contains(n.str("type")))
        types.prepend(n.str("type"));
    QVector<ParamSpec> params{{"type", "Partition type", "choice", n.str("type"), types}};
    if (scheme(*owner) == "GPT")
        params.push_back({"label", "Label (empty = none)", "string", n.str("label")});
    out.push_back({"gpart.modify", n.id, "Change type or label", editWhy.isEmpty(), editWhy, params});
}

// ---- /etc/fstab ------------------------------------------------------------

// The device path to write into fstab: a label that survives disks being
// added or reordered when there is one. `how` is empty for a raw device name.
static QString stableDevice(const Topology &t, const Node &n, QString *how)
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

static QString fstabAddObstacle(const Topology &t, const Node &n)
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
static void appendMountSteps(const Topology &t, const QString &fs, const QString &dev, const QString &mp, bool readOnly,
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
static FstabEntry bootEntry(const QString &fs, const QString &device, const QString &mp, const QString &options, Plan &p)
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

static void planFstabAdd(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p)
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

static QString fstabRemoveObstacle(const Node &n)
{
    return n.str("mountpoint") == "/" ? QStringLiteral("The entry for the root filesystem cannot be removed here.") : QString();
}

static void planFstabRemove(const Node &n, Plan &p)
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

// ---- Formatting and swap ---------------------------------------------------

// One entry per filesystem STORM can create. Adding a filesystem means adding
// a row here, its argument builder below, and its capability.
struct Format {
    const char *op, *fs, *title, *capability;
};
static const Format kFormats[] = {
    {"format.ufs", "ufs", "UFS", "fs.ufs"},
    {"format.msdosfs", "msdosfs", "FAT", "fs.msdosfs"},
    {"format.ext", "ext2fs", "ext2/3/4", "fs.ext.tools"},
    {"format.ntfs", "ntfs", "NTFS", "fs.ntfs"},
    {"format.exfat", "exfat", "exFAT", "fs.exfat.tools"},
};

// Empty when the capability is present; otherwise what is missing and how to get it.
static QString missingCapability(const Topology &t, const QString &id)
{
    const Node *m = t.node("meta:missing");
    return m ? m->str(id) : QString();
}

static QString formatObstacle(const Topology &t, const Node &n, const QString &capability)
{
    if (hasTable(n))
        return QStringLiteral("%1 holds a partition table. Format one of its partitions, or destroy the table first.").arg(n.name);
    const QString missing = missingCapability(t, capability);
    if (!missing.isEmpty())
        return "Not available on this system. " + missing;
    return inUseReasons(t, n).value(0);
}

// How fstab should name the device once it has been reformatted: an existing
// GPT label survives formatting; an old filesystem label does not.
static QString deviceAfterFormat(const Topology &t, const Node &n, const QString &newLabelPath, QString *how)
{
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "label" && t.node(a)->name.startsWith("gpt/")) {
            *how = "GPT partition label";
            return "/dev/" + t.node(a)->name;
        }
    if (!newLabelPath.isEmpty()) {
        *how = "the new filesystem label";
        return newLabelPath;
    }
    how->clear();
    return "/dev/" + n.name;
}

// Adds the "at every boot" part of a plan: one fstab line, written last.
static void appendFstabStep(const Node &n, const FstabEntry &e, const QString &how, Plan &p)
{
    const QString line = Fstab::format(e);
    p.locks << "file:/etc/fstab";
    p.facts.push_back({"Named in fstab as", how.isEmpty() ? e.device + " (raw device name)" : QStringLiteral("%1 (%2)").arg(e.device, how)});
    if (how.isEmpty())
        p.warnings << QStringLiteral("%1 has no label, so /etc/fstab will use its raw device name, which can change when disks "
                                     "are added, removed or reordered. Give it a label to avoid that.").arg(n.name);
    p.preview = "/etc/fstab\n+ " + line;
    p.changes << "Add one line to /etc/fstab, as the last step; a copy of the current file is saved first";
    p.steps.push_back({"Add the entry to /etc/fstab", {}, true, {}, QJsonObject{{"action", "add"}, {"line", line}}});
}

static void planFormat(const Topology &t, const Node &n, const Format &f, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const QString fs = f.fs, label = params.value("label").toString();
    const QString mp = params.value("mountpoint").toString().trimmed();
    const bool atBoot = params.value("fstab").toBool();
    p.title = QStringLiteral("Format %1 as %2%3").arg(n.name, f.title, mp.isEmpty() ? QString() : " and mount it at " + mp);
    if (!isProvider(n) || n.kind == "label") {
        p.blockers << "Choose the disk or partition itself, not a label or another kind of object.";
        return;
    }
    if (hasTable(n)) {
        p.blockers << formatObstacle(t, n, f.capability);
        return;
    }
    guardDestructive(t, n, p);
    const QString missing = missingCapability(t, f.capability);
    if (!missing.isEmpty())
        p.blockers << "Not available on this system. " + missing;

    QStringList argv, summary;
    QString labelPath;
    if (fs == "ufs") {
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_-]{1,32}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "UFS labels may contain letters, digits, _ and - and be at most 32 characters.";
        argv << "newfs";
        if (params.value("journal").toBool(true)) {
            argv << "-j";  // implies soft updates
            summary << "soft updates with journaling";
        } else if (params.value("softupdates").toBool(true)) {
            argv << "-U";
            summary << "soft updates";
        }
        if (params.value("trim").toBool()) {
            argv << "-t";
            summary << "TRIM enabled";
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/ufs/" + label;
        }
        if (n.kind == "partition" && n.str("type") != "freebsd-ufs" && n.str("type") != "freebsd")
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to freebsd-ufs afterwards so other tools recognise it.").arg(n.name, n.str("type"));
    } else if (fs == "msdosfs") {
        static const QRegularExpression ok(QStringLiteral("^[A-Z0-9_-]{1,11}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "FAT labels may contain capital letters, digits, _ and - and be at most 11 characters.";
        const QString width = params.value("fattype").toString(QStringLiteral("auto"));
        if (width != "auto" && width != "12" && width != "16" && width != "32")
            p.blockers << "Choose FAT12, FAT16, FAT32 or automatic.";
        argv << "newfs_msdos";
        if (width != "auto") {
            argv << "-F" << width;
            summary << "FAT" + width;
        }
        if (width == "32") {
            // FAT32 needs at least 65525 clusters, and newfs_msdos's default cluster size is often too
            // large for that on small devices (the FreeBSD installer passes -c 1 for the same reason).
            // Pick the largest cluster size, up to 32 KiB, that leaves a comfortable margin.
            const qint64 sectors = n.num("size") / qMax<qint64>(n.num("sectorsize"), 1);
            qint64 cluster = 0;
            for (qint64 c = 1; c <= 64 && sectors / c >= 68000; c *= 2)
                cluster = c;
            if (cluster == 0)
                p.blockers << QStringLiteral("%1 is too small for FAT32 (%2); choose automatic or FAT16.").arg(n.name, humanSize(n.num("size")));
            else
                argv << "-c" << QString::number(cluster);
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/msdosfs/" + label;
        }
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2, which does not say FAT. Change it afterwards (efi for an EFI "
                                         "system partition, ms-basic-data otherwise).").arg(n.name, n.str("type"));
    } else if (fs == "ntfs") {
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,32}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "NTFS labels here may contain letters, digits, _ . - and be at most 32 characters.";
        // -F: mkntfs would otherwise refuse whole disks and stop to ask about things this plan has established.
        argv << "mkntfs" << "-F";
        if (params.value("quick").toBool(true)) {
            argv << "-Q";
            summary << "quick format";
        } else {
            summary << "full format";
            p.warnings << "A full format writes zeroes to the whole device and checks it for bad sectors. On a large device this takes a long time.";
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/ntfs/" + label;
        }
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to ms-basic-data (GPT) or ntfs (MBR) afterwards so Windows recognises it.").arg(n.name, n.str("type"));
    } else if (fs == "exfat") {
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,15}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "exFAT labels here may contain letters, digits, _ . - and be at most 15 characters.";
        argv << "mkexfatfs";
        if (!label.isEmpty())
            argv << "-n" << label;  // FreeBSD exposes no /dev node for exFAT labels, so fstab cannot use it
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to ms-basic-data afterwards so other systems recognise it.").arg(n.name, n.str("type"));
    } else {
        const QString version = params.value("version").toString(QStringLiteral("ext4"));
        const QString features = extCreateFeatures(version);
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,16}$"));
        if (features.isEmpty())
            p.blockers << "Choose ext2, ext3 or ext4.";
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "ext labels may contain letters, digits, _ . - and be at most 16 characters.";
        p.title.replace("ext2/3/4", features.isEmpty() ? QStringLiteral("ext") : version);
        // -F: mke2fs would otherwise stop to ask about things this plan has already established.
        argv << "mke2fs" << "-q" << "-F" << "-t" << version;
        if (params.value("compatible").toBool(true)) {
            argv << "-O" << features;
            summary << version + ", limited to features FreeBSD mounts read-write";
        } else {
            summary << version + " with mke2fs's own default features";
            p.warnings << "With mke2fs's own defaults the result can use features FreeBSD's ext2fs driver will only mount "
                          "read-only, or not at all. STORM shows what the driver accepts once the filesystem exists.";
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/ext2fs/" + label;
        }
        if (version != "ext2")
            p.warnings << "FreeBSD does not use the ext journal. After a crash or power loss, check the filesystem before mounting it again.";
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to linux-data afterwards so other systems recognise it.").arg(n.name, n.str("type"));
    }
    argv << "/dev/" + n.name;
    if (!label.isEmpty() && t.contains("label:" + labelPath.mid(5)) && !t.above(n.id).contains("label:" + labelPath.mid(5)))
        p.blockers << QStringLiteral("The label '%1' is already used by another filesystem; %2 would be ambiguous.").arg(label, labelPath);

    static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f#]*$"));
    if (atBoot && mp.isEmpty())
        p.blockers << "Give a mount point to mount the filesystem at every boot.";
    if (!mp.isEmpty()) {
        if (!okPath.match(mp).hasMatch() || mp.contains("/../") || mp.endsWith("/.."))
            p.blockers << "The mount point must be an absolute path.";
        else if (t.contains("mount:" + mp))
            p.blockers << QStringLiteral("Something is already mounted at %1.").arg(mp);
        else if (ctx.dirExists && !ctx.dirExists(mp))
            p.blockers << QStringLiteral("%1 is not an existing directory. STORM does not create mount points.").arg(mp);
    }
    if (atBoot) {
        if (t.contains("fstab:" + mp))
            p.blockers << QStringLiteral("/etc/fstab already has an entry for %1.").arg(mp);
        const QStringList have = fstabOf(t, n.id);
        if (!have.isEmpty())
            p.blockers << QStringLiteral("%1 is already listed in /etc/fstab (%2); remove that entry first.").arg(n.name, names(t, have).join(", "));
    }
    if (!p.blockers.isEmpty())
        return;

    p.changes << QStringLiteral("Create a new %1 filesystem on %2, replacing everything on it%3")
                     .arg(f.title, n.name, summary.isEmpty() ? QString() : " (" + summary.join(", ") + ")");
    if (!label.isEmpty())
        p.changes << QStringLiteral("Label it \"%1\", which makes it available as %2").arg(label, labelPath);
    p.steps.push_back({"Create the filesystem", argv, false});
    if (!mp.isEmpty()) {
        p.changes << QStringLiteral("Mount it at %1").arg(mp);
        appendMountSteps(t, fs, "/dev/" + n.name, mp, false, "Mount the new filesystem", p);
    }
    if (atBoot) {
        QString how;
        const QString device = deviceAfterFormat(t, n, labelPath, &how);
        appendFstabStep(n, bootEntry(fs, device, mp, QStringLiteral("rw"), p), how, p);
    } else {
        p.changes << "/etc/fstab is not changed";
    }
}

// ---- ext2/3/4 --------------------------------------------------------------

// Says what FreeBSD's driver will do with this particular ext filesystem,
// from its feature flags when stormd could read them.
static void extMountCheck(const Topology &t, const Node &n, bool readOnly, Plan &p)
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

static QString fsToolObstacle(const Topology &t, const Node &n, const QString &capability)
{
    const QString missing = missingCapability(t, capability);
    if (!missing.isEmpty())
        return "Not available on this system. " + missing;
    const QStringList mounted = mountsOf(t, n.id);
    if (!mounted.isEmpty())
        return QStringLiteral("Unmount %1 first; a mounted filesystem cannot be checked or resized safely.").arg(names(t, mounted).join(", "));
    return {};
}

// How each filesystem is checked and repaired. An empty command means that
// mode does not exist for that filesystem.
struct Checker {
    const char *fs, *capability, *title;
    QStringList check, safe, all;
    QVector<int> ok;   // exit statuses, besides 0, that mean the repair worked
    const char *note;  // shown with any repair
};
static const Checker *checkerFor(const QString &fs)
{
    static const QVector<Checker> table{
        {"ufs", "fs.ufs", "UFS", {"fsck_ffs", "-n"}, {"fsck_ffs", "-f", "-p"}, {"fsck_ffs", "-f", "-y"}, {}, ""},
        {"msdosfs", "fs.msdosfs", "FAT", {"fsck_msdosfs", "-n"}, {"fsck_msdosfs", "-p"}, {"fsck_msdosfs", "-y"}, {}, ""},
        {"ext2fs", "fs.ext.tools", "ext", {"e2fsck", "-f", "-n"}, {"e2fsck", "-f", "-p"}, {"e2fsck", "-f", "-y"}, {1, 2}, ""},
        {"ntfs", "fs.ntfs", "NTFS", {"ntfsfix", "-n"}, {"ntfsfix"}, {}, {},
         "ntfsfix is not chkdsk. It repairs a few common inconsistencies and marks the volume so that Windows runs a full check the next time it starts."},
        {"exfat", "fs.exfat.tools", "exFAT", {"exfatfsck", "-n"}, {"exfatfsck", "-p"}, {"exfatfsck", "-y"}, {}, ""},
    };
    for (const Checker &c : table)
        if (fs == c.fs)
            return &c;
    return nullptr;
}

static void planFsCheck(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString mode = params.value("mode").toString(QStringLiteral("check only"));
    const Checker *c = isProvider(n) ? checkerFor(contentOf(t, n.id)) : nullptr;
    p.title = QStringLiteral("%1 the %2filesystem on %3").arg(mode == "check only" ? "Check" : "Repair", c ? QString(c->title) + " " : QString(), n.name);
    if (!c) {
        p.blockers << "There is no filesystem STORM can check on this device.";
        return;
    }
    const QString why = fsToolObstacle(t, n, c->capability);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    const QString dev = "/dev/" + n.name;
    const QStringList command = mode == "check only" ? c->check : mode == "repair safely" ? c->safe : mode == "repair everything" ? c->all : QStringList();
    if (command.isEmpty() && (mode == "repair safely" || mode == "repair everything")) {
        p.blockers << QStringLiteral("'%1' is not available for %2 filesystems.").arg(mode, c->title);
        return;
    }
    if (mode != "check only" && *c->note)
        p.warnings << c->note;
    if (mode == "check only") {
        describeBacking(t, n.id, p);
        p.changes << "Nothing is changed";
        p.changes << "If problems are found, the job is reported as failed and its output lists them";
        p.steps.push_back({"Check the filesystem without changing it", command + QStringList{dev}, true});
    } else if (mode == "repair safely") {
        p.danger = Danger::Caution;
        describeBacking(t, n.id, p);
        p.blockers << inUseReasons(t, n);
        p.changes << "Fix the problems that can be fixed without any risk to data";
        p.changes << "Stop without changing anything further if a problem needs a decision";
        p.steps.push_back({"Repair the filesystem (safe fixes only)", command + QStringList{dev}, false, {}, {}, {}, c->ok});
    } else if (mode == "repair everything") {
        guardDestructive(t, n, p);
        p.warnings << "This answers yes to every repair the checker proposes. Damaged files and directories can be removed or moved to lost+found.";
        p.changes << "Repair every problem found, discarding data where that is the only way to make the filesystem consistent";
        p.steps.push_back({"Repair the filesystem (all fixes)", command + QStringList{dev}, false, {}, {}, {}, c->ok});
    } else {
        p.blockers << "Choose check only, repair safely or repair everything.";
    }
    if (!p.blockers.isEmpty()) {
        p.steps.clear();
        p.changes.clear();
    }
}

static void planExtResize(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Resize the ext filesystem on %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!isProvider(n) || contentOf(t, n.id) != "ext2fs") {
        p.blockers << "There is no ext2/3/4 filesystem on this device.";
        return;
    }
    const QString why = fsToolObstacle(t, n, "fs.ext.tools");
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    describeBacking(t, n.id, p);
    p.blockers << inUseReasons(t, n);
    p.facts.push_back({"Size of " + n.name, humanSize(n.num("size"))});
    const QString sizeText = params.value("size").toString().trimmed();
    QStringList argv{"resize2fs", "/dev/" + n.name};
    if (sizeText.isEmpty()) {
        p.changes << QStringLiteral("Grow the filesystem to fill %1 (%2)").arg(n.name, humanSize(n.num("size")));
    } else {
        const qint64 bytes = parseSize(sizeText);
        if (bytes < 0)
            p.blockers << QStringLiteral("Give the size as a number with a unit, such as 512M or 20G, or leave it empty to fill %1.").arg(n.name);
        else if (bytes > n.num("size"))
            p.blockers << QStringLiteral("%1 is only %2. Grow the partition first.").arg(n.name, humanSize(n.num("size")));
        argv << QStringLiteral("%1K").arg(bytes / 1024);
        p.changes << QStringLiteral("Resize the filesystem to %1").arg(humanSize(bytes));
        p.warnings << "If this makes the filesystem smaller, resize2fs moves data out of the way first and refuses if it does not fit. "
                      "The partition itself is not resized.";
    }
    if (!p.blockers.isEmpty()) {
        p.changes.clear();
        return;
    }
    p.changes << "The filesystem is checked first; if it has problems that cannot be fixed safely, it is not resized";
    p.steps.push_back({"Check the filesystem first", {"e2fsck", "-f", "-p", "/dev/" + n.name}, false, {}, {}, {}, {1, 2}});
    p.steps.push_back({"Resize the filesystem", argv, false});
}

static QStringList activeSwap(const Topology &t, const Node &n)
{
    QStringList out;
    QStringList all = t.allAbove(n.id);
    for (const QString &id : all)
        if (t.node(id)->kind == "swap")
            out << id;
    return out;
}

static QString swapOnObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 holds a partition table. Use one of its partitions.").arg(n.name);
    if (!activeSwap(t, n).isEmpty())
        return QStringLiteral("%1 is already in use as swap.").arg(n.name);
    return inUseReasons(t, n).value(0);
}

static void planSwapOn(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Use %1 as swap").arg(n.name);
    if (!isProvider(n) || n.kind == "label") {
        p.blockers << "Choose the disk or partition itself.";
        return;
    }
    if (hasTable(n) || !activeSwap(t, n).isEmpty()) {
        p.blockers << swapOnObstacle(t, n);
        return;
    }
    guardDestructive(t, n, p);
    if (n.kind == "partition" && n.str("type") != "freebsd-swap")
        p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to freebsd-swap so other tools recognise it.").arg(n.name, n.str("type"));
    const QStringList have = fstabOf(t, n.id);
    const bool listedAsSwap = !have.isEmpty() && t.node(have.first())->str("fstype") == "swap";
    const bool atBoot = params.value("fstab").toBool(true) && !listedAsSwap;
    if (atBoot && !have.isEmpty())
        p.blockers << QStringLiteral("%1 is already listed in /etc/fstab (%2); remove that entry first.").arg(n.name, names(t, have).join(", "));
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Start swapping to %1. Whatever is stored on it now is overwritten as the system uses it").arg(n.name);
    p.steps.push_back({"Turn swap on", {"swapon", "/dev/" + n.name}, true});
    if (atBoot) {
        QString how;
        FstabEntry e;
        e.device = deviceAfterFormat(t, n, {}, &how);
        e.mountpoint = "none";
        e.fstype = "swap";
        e.options = "sw";
        appendFstabStep(n, e, how, p);
    } else {
        p.changes << (listedAsSwap ? "/etc/fstab already lists it as swap and is not changed" : "/etc/fstab is not changed: this lasts until the next restart");
    }
}

static void planSwapOff(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Stop using %1 as swap").arg(n.name);
    p.danger = Danger::Caution;
    const QStringList active = n.kind == "swap" ? QStringList{n.id} : activeSwap(t, n);
    if (active.isEmpty()) {
        p.blockers << QStringLiteral("%1 is not in use as swap.").arg(n.name);
        return;
    }
    describeBacking(t, n.id, p);
    p.warnings << "Everything swapped out to this device has to fit back into memory. If it does not, the command fails and swap stays on.";
    if (t.ofKind("swap").size() == 1)
        p.warnings << "This is the only swap device. Without swap the system cannot save a crash dump and may kill processes when memory runs out.";
    p.changes << QStringLiteral("Stop swapping to %1").arg(t.node(active.first())->name);
    p.changes << "/etc/fstab is not changed: if the device is listed there, swap comes back at the next restart";
    for (const QString &s : active)
        p.steps.push_back({"Turn swap off", {"swapoff", "/dev/" + t.node(s)->name}, true});
}

static void formatActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (!isProvider(n) || n.kind == "label")
        return;
    const QStringList swapping = activeSwap(t, n);
    if (!swapping.isEmpty())
        out.push_back({"swap.off", n.id, "Turn swap off", true, {}, {}});
    if (const Checker *c = checkerFor(contentOf(t, n.id))) {
        const QString why = fsToolObstacle(t, n, c->capability);
        QStringList modes{"check only"};
        if (!c->safe.isEmpty()) modes << "repair safely";
        if (!c->all.isEmpty()) modes << "repair everything";
        out.push_back({"fs.check", n.id, QStringLiteral("Check or repair %1 filesystem").arg(c->title), why.isEmpty(), why,
                       {{"mode", "What to do", "choice", "check only", modes}}});
    }
    if (contentOf(t, n.id) == "ext2fs") {
        const QString why = fsToolObstacle(t, n, "fs.ext.tools");
        out.push_back({"ext.resize", n.id, "Resize ext filesystem", why.isEmpty(), why,
                       {{"size", QStringLiteral("New size (e.g. 20G; empty = fill %1)").arg(n.name), "string", ""}}});
    }
    if (hasTable(n))
        return;  // format the partitions, not the device holding them
    bool solidState = false;
    for (const QString &d : rootDisks(t, n.id))
        solidState = solidState || t.node(d)->str("rotationrate") == "0";
    const ParamSpec mountpoint{"mountpoint", "Mount it now at (optional, existing directory)", "string", ""};
    const ParamSpec atBoot{"fstab", "Also mount it there at every boot (adds to /etc/fstab)", "bool", false};
    for (const Format &f : kFormats) {
        const QString why = formatObstacle(t, n, f.capability);
        QVector<ParamSpec> params;
        if (QString(f.fs) == "ufs")
            params = {{"label", "Label (optional)", "string", ""},
                      {"journal", "Soft updates journaling (recommended)", "bool", true},
                      {"softupdates", "Soft updates", "bool", true},
                      {"trim", "Enable TRIM (for SSDs)", "bool", solidState}};
        else if (QString(f.fs) == "msdosfs")
            params = {{"label", "Label (optional, capitals and digits, up to 11)", "string", ""},
                      {"fattype", "FAT size", "choice", n.str("type") == "efi" && n.num("size") >= (qint64(64) << 20) ? "32" : "auto",
                       {"auto", "12", "16", "32"}}};
        else if (QString(f.fs) == "ntfs")
            params = {{"label", "Label (optional, up to 32 characters)", "string", ""},
                      {"quick", "Quick format (do not zero the device or scan for bad sectors)", "bool", true}};
        else if (QString(f.fs) == "exfat")
            params = {{"label", "Label (optional, up to 15 characters)", "string", ""}};
        else
            params = {{"label", "Label (optional, up to 16 characters)", "string", ""},
                      {"version", "Version", "choice", "ext4", {"ext2", "ext3", "ext4"}},
                      {"compatible", "Only use features FreeBSD can mount read-write (recommended)", "bool", true}};
        params << mountpoint << atBoot;
        out.push_back({f.op, n.id, QStringLiteral("Format as %1").arg(f.title), why.isEmpty(), why, params});
    }
    if (swapping.isEmpty()) {
        const QString why = swapOnObstacle(t, n);
        out.push_back({"swap.on", n.id, "Use as swap", why.isEmpty(), why,
                       {{"fstab", "Also use it as swap at every boot (adds to /etc/fstab)", "bool", true}}});
    }
}

static void planScrub(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Scrub pool %1").arg(n.name);
    if (n.kind != "pool") {
        p.blockers << "Only ZFS pools can be scrubbed.";
        return;
    }
    const QString why = scrubObstacle(n);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    p.facts.push_back({"Pool", QStringLiteral("%1 — %2, %3 allocated").arg(n.name, n.str("state"), humanSize(n.num("alloc")))});
    p.changes << "Read and verify every allocated block; repair from redundancy where possible";
    p.changes << "The scrub runs in the background and can be paused or stopped";
    p.warnings << "Pool I/O is slower while the scrub runs.";
    p.steps.push_back({"Start the scrub", {"zpool", "scrub", n.name}, true});
}

Plan makePlan(const Topology &t, const QString &op, const QString &target,
              const QJsonObject &params, const PlanContext &ctx)
{
    Plan p;
    p.op = op;
    p.target = target;
    p.params = params;
    const Node *n = t.node(target);
    if (!n) {
        p.title = op;
        p.blockers << QStringLiteral("%1 no longer exists.").arg(target);
        return p;
    }
    const Format *format = nullptr;
    for (const Format &f : kFormats)
        if (op == f.op)
            format = &f;
    if (format) planFormat(t, *n, *format, params, ctx, p);
    else if (op == "mount") planMount(t, *n, params, ctx, p);
    else if (op == "unmount") planUnmount(t, *n, p);
    else if (op == "zfs.snapshot") planSnapshot(t, *n, params, p);
    else if (op == "zpool.scrub") planScrub(*n, p);
    else if (op == "gpart.destroy") planDestroyTable(t, *n, p);
    else if (op == "gpart.create") planCreateTable(t, *n, params, p);
    else if (op == "gpart.backup") planBackupTable(*n, p);
    else if (op == "gpart.restore") planRestoreTable(t, *n, params, p);
    else if (op == "gpart.recover") planRecoverTable(*n, p);
    else if (op == "gpart.add") planAddPartition(t, *n, params, p);
    else if (op == "gpart.delete") planDeletePartition(t, *n, p);
    else if (op == "gpart.resize") planResizePartition(t, *n, params, p);
    else if (op == "gpart.modify") planModifyPartition(t, *n, params, p);
    else if (op == "fs.check") planFsCheck(t, *n, params, p);
    else if (op == "ext.resize") planExtResize(t, *n, params, p);
    else if (op == "swap.on") planSwapOn(t, *n, params, p);
    else if (op == "swap.off") planSwapOff(t, *n, p);
    else if (op == "fstab.add") planFstabAdd(t, *n, params, ctx, p);
    else if (op == "fstab.remove") planFstabRemove(*n, p);
    else {
        p.title = op;
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }

    // Everything the target is built on is pinned and locked.
    QStringList pinned = t.allBelow(target);
    pinned.prepend(target);
    for (const QString &id : pinned) {
        p.fingerprints[id] = t.fingerprint(id);
        const QString k = t.node(id)->kind;
        if (id == target || k == "disk" || k == "pool")
            p.locks << id;
    }
    return p;
}

QString validatePlan(const Plan &reviewed, const Topology &fresh, const PlanContext &ctx)
{
    const Plan now = makePlan(fresh, reviewed.op, reviewed.target, reviewed.params, ctx);
    if (!now.blockers.isEmpty())
        return "No longer possible: " + now.blockers.join(' ');
    for (auto i = reviewed.fingerprints.begin(); i != reviewed.fingerprints.end(); ++i)
        if (now.fingerprints.value(i.key()) != i.value())
            return QStringLiteral("%1 changed after the plan was reviewed. Review a new plan.").arg(i.key());
    if (now.fingerprints.size() != reviewed.fingerprints.size())
        return "The storage stack under the target changed after the plan was reviewed.";
    if (now.preview != reviewed.preview)
        return "The exact change to be written is different from the one that was reviewed.";
    if (now.confirmToken != reviewed.confirmToken)
        return "The device identity changed after the plan was reviewed.";
    if (now.affected != reviewed.affected)
        return "The set of affected objects changed after the plan was reviewed.";
    if (now.steps.size() != reviewed.steps.size())
        return "The required commands changed after the plan was reviewed.";
    for (int i = 0; i < now.steps.size(); ++i)
        if (now.steps[i].argv != reviewed.steps[i].argv || now.steps[i].edit != reviewed.steps[i].edit
            || now.steps[i].stdinBackup != reviewed.steps[i].stdinBackup)
            return "The required commands changed after the plan was reviewed.";
    return {};
}

}  // namespace storm
