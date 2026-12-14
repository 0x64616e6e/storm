// Planner helpers shared by every operation: what a node is, why it is busy, and the safeguards for destructive plans.
#include "plan_p.h"

namespace storm {
namespace planning {

static const FuseMount kFuseMounts[] = {
    {"ntfs", "fs.ntfs", "ntfs-3g", "/usr/local/bin/ntfs-3g", "NTFS"},
    {"exfat", "fs.exfat.mount", "mount.exfat-fuse", "/usr/local/sbin/mount.exfat-fuse", "exFAT"},
};
const FuseMount *fuseMount(const QString &fs)
{
    for (const FuseMount &m : kFuseMounts)
        if (fs == m.fs)
            return &m;
    return nullptr;
}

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
    if (n.str("keystatus") == "unavailable")
        return QStringLiteral("%1 is encrypted and locked. Unlock %2 first.").arg(n.name, n.str("encryptionroot").isEmpty() ? QStringLiteral("it") : n.str("encryptionroot"));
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

// Why the contents of a provider cannot be destroyed right now: everything
// built on it that is live. Empty when nothing is using it.
QStringList inUseReasons(const Topology &t, const Node &n)
{
    QStringList why;
    QStringList stack = t.allAbove(n.id);
    QStringList pools;
    for (const QString &id : stack) {
        const Node *a = t.node(id);
        // A mount counts only if the device it is mounted *from* is this node or built on it.
        // Being reachable through the mount hierarchy (mounted inside one of our filesystems)
        // does not make it ours: /boot/efi sits below / without living on the root pool's disk.
        bool mountedFromHere = false;
        if (a->kind == "mount" && a->str("fstype") != "zfs")
            for (const QString &source : t.below(id))
                mountedFromHere = mountedFromHere || (t.node(source)->kind != "mount" && (source == n.id || stack.contains(source)));
        if (mountedFromHere)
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
void guardDestructive(const Topology &t, const Node &n, Plan &p)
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

bool hasTable(const Node &n) { return n.attrs.value("table").isObject(); }

// Device name as it appears in a backup file name. Must match the label rule
// in stormd's JobManager::saveBackup.
QString backupName(QString device)
{
    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9._-]"));
    return device.replace(unsafe, "_");
}

// "512M", "20G", "1.5T" -> bytes (binary units); -1 when not understood.
qint64 parseSize(const QString &text)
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

// Empty when the capability is present; otherwise what is missing and how to get it.
QString missingCapability(const Topology &t, const QString &id)
{
    const Node *m = t.node("meta:missing");
    return m ? m->str(id) : QString();
}

}  // namespace planning
}  // namespace storm
