// Changing and resetting ZFS dataset properties. What STORM knows about a
// property (the values it takes, whether it can be changed at all) lives in
// one table, which the GUI also reads to build its editor.
#include "plan_p.h"

namespace storm {

namespace {

enum Kind { Choice, Size, Path, Text, ReadOnly, CreateOnly };

struct Known {
    const char *name;
    Kind kind;
    const char *choices;  // "a|b|c" for Choice
    const char *hint;
};

const Known *known(const QString &name)
{
    static const Known table[] = {
        // The ones most people change.
        {"compression", Choice, "on|off|lz4|zstd|gzip|zle|lzjb", "Applies to data written from now on. zstd-N and gzip-N levels are also accepted."},
        {"recordsize", Size, "", "A power of two from 512 bytes to 16M. Applies to files written from now on."},
        {"atime", Choice, "on|off", "Whether reading a file updates its access time."},
        {"quota", Size, "", "Limit for this dataset and everything below it; 'none' for no limit."},
        {"refquota", Size, "", "Limit for this dataset alone, not counting snapshots and children; 'none' for no limit."},
        {"reservation", Size, "", "Space guaranteed to this dataset and everything below it; 'none' for no guarantee."},
        {"refreservation", Size, "", "Space guaranteed to this dataset alone; 'none' for no guarantee."},
        {"mountpoint", Path, "", "An absolute path, 'none', or 'legacy' (mounted through /etc/fstab)."},
        {"readonly", Choice, "on|off", "Whether the dataset can be written."},
        {"exec", Choice, "on|off", "Whether programs on this filesystem can be run."},
        {"canmount", Choice, "on|off|noauto", "Whether the filesystem may be mounted, and whether it is at boot."},
        {"sync", Choice, "standard|always|disabled", "How synchronous writes are handled."},
        // The rest that STORM can validate.
        {"relatime", Choice, "on|off", ""}, {"setuid", Choice, "on|off", ""}, {"devices", Choice, "on|off", ""},
        {"snapdir", Choice, "hidden|visible", "Whether the .zfs directory shows up in listings."},
        {"xattr", Choice, "on|off|sa|dir", ""}, {"copies", Choice, "1|2|3", "Applies to data written from now on."},
        {"checksum", Choice, "on|off|fletcher4|sha256|sha512|skein|edonr|blake3", "Applies to data written from now on."},
        {"dedup", Choice, "on|off|verify|sha256|sha512|skein|blake3", "Applies to data written from now on."},
        {"primarycache", Choice, "all|none|metadata", ""}, {"secondarycache", Choice, "all|none|metadata", ""},
        {"logbias", Choice, "latency|throughput", ""}, {"redundant_metadata", Choice, "all|most|some|none", ""},
        {"aclmode", Choice, "discard|groupmask|passthrough|restricted", ""},
        {"aclinherit", Choice, "discard|noallow|restricted|passthrough|passthrough-x", ""},
        {"dnodesize", Choice, "legacy|auto|1k|2k|4k|8k|16k", ""}, {"special_small_blocks", Size, "", "0 or a power of two up to 1M."},
        {"volsize", Size, "", "The size of a volume. Making it smaller destroys what lies beyond the new end."},
        {"sharenfs", Text, "", "'on', 'off', or NFS export options."}, {"sharesmb", Text, "", ""},
        // Reported by ZFS, never set.
        {"used", ReadOnly, "", ""}, {"available", ReadOnly, "", ""}, {"referenced", ReadOnly, "", ""}, {"compressratio", ReadOnly, "", ""},
        {"refcompressratio", ReadOnly, "", ""}, {"mounted", ReadOnly, "", ""}, {"origin", ReadOnly, "", ""}, {"creation", ReadOnly, "", ""},
        {"type", ReadOnly, "", ""}, {"guid", ReadOnly, "", ""}, {"written", ReadOnly, "", ""}, {"logicalused", ReadOnly, "", ""},
        {"logicalreferenced", ReadOnly, "", ""}, {"usedbysnapshots", ReadOnly, "", ""}, {"usedbydataset", ReadOnly, "", ""},
        {"usedbychildren", ReadOnly, "", ""}, {"usedbyrefreservation", ReadOnly, "", ""}, {"createtxg", ReadOnly, "", ""},
        {"objsetid", ReadOnly, "", ""}, {"clones", ReadOnly, "", ""}, {"defer_destroy", ReadOnly, "", ""}, {"userrefs", ReadOnly, "", ""},
        {"keystatus", ReadOnly, "", ""}, {"encryptionroot", ReadOnly, "", ""}, {"snapshots_changed", ReadOnly, "", ""},
        {"receive_resume_token", ReadOnly, "", ""}, {"inconsistent", ReadOnly, "", ""}, {"redact_snaps", ReadOnly, "", ""},
        // Fixed when the dataset is created.
        {"casesensitivity", CreateOnly, "", ""}, {"normalization", CreateOnly, "", ""}, {"utf8only", CreateOnly, "", ""},
        {"volblocksize", CreateOnly, "", ""}, {"encryption", CreateOnly, "", ""}, {"keyformat", CreateOnly, "", ""},
        {"pbkdf2iters", CreateOnly, "", ""}, {"volmode", Choice, "default|full|geom|dev|none", "Takes effect when the volume is next opened or the pool imported."},
    };
    for (const Known &k : table)
        if (name == k.name)
            return &k;
    return nullptr;
}

bool isPowerOfTwo(qint64 v) { return v > 0 && (v & (v - 1)) == 0; }

// What a property is when nobody has ever set it, as `zfs get -p` prints it. From the
// property table of OpenZFS (zfs_prop.c); mountpoint has no fixed default and is left out.
QString defaultOf(const QString &name)
{
    static const QHash<QString, QString> table{
        {"compression", "on"}, {"recordsize", "131072"}, {"atime", "on"}, {"quota", "0"}, {"refquota", "0"},
        {"reservation", "0"}, {"refreservation", "0"}, {"readonly", "off"}, {"exec", "on"}, {"canmount", "on"},
        {"sync", "standard"}, {"relatime", "off"}, {"setuid", "on"}, {"devices", "on"}, {"snapdir", "hidden"},
        {"xattr", "sa"}, {"copies", "1"}, {"checksum", "on"}, {"dedup", "off"}, {"primarycache", "all"},
        {"secondarycache", "all"}, {"logbias", "latency"}, {"redundant_metadata", "all"}, {"aclmode", "discard"},
        {"aclinherit", "restricted"}, {"dnodesize", "legacy"}, {"special_small_blocks", "0"}, {"volmode", "default"},
        {"sharenfs", "off"}, {"sharesmb", "off"},
    };
    return table.value(name);
}

}  // namespace

PropertyInfo datasetPropertyInfo(const QString &name)
{
    PropertyInfo info;
    info.name = name;
    info.defaultValue = defaultOf(name);
    if (const Known *k = known(name)) {
        info.known = true;
        info.editable = k->kind != ReadOnly && k->kind != CreateOnly;
        info.choices = QString(k->choices).split('|', Qt::SkipEmptyParts);
        info.hint = k->kind == ReadOnly ? QStringLiteral("Reported by ZFS; it cannot be set.")
                  : k->kind == CreateOnly ? QStringLiteral("Fixed when the dataset is created; it cannot be changed afterwards.")
                  : QString::fromUtf8(k->hint);
        if (k->kind == Size && info.hint.isEmpty())
            info.hint = "A size such as 10G.";
    } else {
        info.editable = true;
        info.hint = name.contains(':') ? QStringLiteral("A user property: any text.")
                                       : QStringLiteral("STORM does not know this property; ZFS itself checks the value.");
    }
    return info;
}

QStringList commonDatasetProperties()
{
    return {"compression", "recordsize", "atime", "quota", "reservation", "mountpoint", "readonly", "exec", "canmount", "sync"};
}

namespace planning {

// The filesystems whose mounting changes when this dataset's mount-related property changes:
// itself and the children below it. Returns blockers for anything using them.
static QStringList remountObstacles(const Topology &t, const Node &n, const PlanContext &ctx)
{
    QStringList why;
    for (const QString &d : descendants(t, n.id)) {
        for (const QString &m : t.above(d)) {
            const Node *mount = t.node(m);
            if (mount->kind != "mount")
                continue;
            if (mount->name == "/")
                return {QStringLiteral("%1 holds the root filesystem of the running system.").arg(t.node(d)->name)};
            for (const QString &inside : t.above(m))
                if (t.node(inside)->kind == "mount" && t.node(inside)->str("fstype") != "zfs")
                    why << QStringLiteral("Unmount %1 first: it is mounted inside %2.").arg(t.node(inside)->name, mount->name);
            if (ctx.holders)
                for (const QString &h : ctx.holders(mount->name))
                    why << QStringLiteral("%1 is in use by %2.").arg(mount->name, h);
        }
    }
    if (why.size() > 8)
        why = why.mid(0, 8) << QStringLiteral("…and %1 more.").arg(why.size() - 8);
    return why;
}

void planDatasetProperty(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const bool inherit = op == "zfs.inherit";
    const QString name = params.value("property").toString().trimmed();
    QString value = params.value("value").toString().trimmed();
    p.title = inherit ? QStringLiteral("Reset %1 on %2").arg(name.isEmpty() ? QStringLiteral("a property") : name, n.name)
                      : QStringLiteral("Set %1 on %2").arg(name.isEmpty() ? QStringLiteral("a property") : name, n.name);
    p.danger = Danger::Caution;
    if (n.kind != "dataset") {
        p.blockers << "Properties can be changed on ZFS filesystems and volumes.";
        return;
    }
    p.locks << "pool:" + n.name.section('/', 0, 0);
    // A native property, or a user property "module:name" (the module part may contain dots, as in com.example).
    static const QRegularExpression okName(QStringLiteral("^([a-z][a-z0-9_]*|[a-z0-9][a-z0-9_.-]*:[A-Za-z0-9_.:-]+)$"));
    if (!okName.match(name).hasMatch()) {
        p.blockers << "Choose a property.";
        return;
    }
    const Known *k = known(name);
    if (k && (k->kind == ReadOnly || k->kind == CreateOnly)) {
        p.blockers << QStringLiteral("%1: %2").arg(name, datasetPropertyInfo(name).hint);
        return;
    }
    p.facts.push_back({"Dataset", QStringLiteral("%1 (%2)").arg(n.name, n.str("type"))});
    const QString current = n.str(name);  // known for the properties the topology carries
    if (!current.isEmpty())
        p.facts.push_back({"Now", QStringLiteral("%1 = %2").arg(name, current)});

    qint64 bytes = -1;
    if (!inherit) {
        static const QRegularExpression plain(QStringLiteral("^[\\x20-\\x7e]{0,1024}$"));
        if (!plain.match(value).hasMatch()) {
            p.blockers << "The value must be plain text on one line.";
            return;
        }
        if (k && k->kind == Choice) {
            static const QRegularExpression levels(QStringLiteral("^(gzip-[1-9]|zstd-(1[0-9]|[1-9])|zstd-fast(-[0-9]+)?)$"));
            const QStringList allowed = QString(k->choices).split('|');
            if (!allowed.contains(value) && !(name == "compression" && levels.match(value).hasMatch()))
                p.blockers << QStringLiteral("%1 can be: %2.").arg(name, allowed.join(", "));
        } else if (k && k->kind == Size) {
            const bool none = value == "none" || value == "0";
            bytes = none ? 0 : parseSize(value);
            if (bytes < 0 && !value.isEmpty() && value.contains(QRegularExpression(QStringLiteral("^[0-9]+$"))))
                bytes = value.toLongLong();  // plain bytes, as ZFS itself prints them
            if (bytes < 0 || value.isEmpty())
                p.blockers << QStringLiteral("Give %1 as a size such as 10G%2.").arg(name, name == "recordsize" || name == "volsize" ? "" : ", or 'none'");
            else if (name == "recordsize" && (!isPowerOfTwo(bytes) || bytes < 512 || bytes > (16 << 20)))
                p.blockers << "recordsize must be a power of two between 512 bytes and 16M.";
            else if (name == "special_small_blocks" && bytes != 0 && (!isPowerOfTwo(bytes) || bytes > (1 << 20)))
                p.blockers << "special_small_blocks must be 0 or a power of two up to 1M.";
            else if (name == "volsize" && (n.str("type") != "volume" || bytes == 0))
                p.blockers << (n.str("type") != "volume" ? "Only volumes have a size." : "A volume cannot have size zero.");
            else if ((name == "quota") && bytes > 0 && bytes < n.num("used"))
                p.blockers << QStringLiteral("%1 already uses %2, more than that quota.").arg(n.name, humanSize(n.num("used")));
            else if (name == "refquota" && bytes > 0 && bytes < n.num("refer"))
                p.blockers << QStringLiteral("%1 already references %2, more than that quota.").arg(n.name, humanSize(n.num("refer")));
            if (p.blockers.isEmpty())
                value = none ? QStringLiteral("none") : QString::number(name == "volsize" ? bytes / 1048576 * 1048576 : bytes);
            if (name == "special_small_blocks" && bytes == 0)
                value = "0";
        } else if (k && k->kind == Path) {
            static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f]*$"));
            if (value != "none" && value != "legacy" && !okPath.match(value).hasMatch())
                p.blockers << "The mount point must be an absolute path, 'none' or 'legacy'.";
            else if (value.startsWith('/') && t.contains("mount:" + value) && !mountsOf(t, n.id).contains("mount:" + value))
                p.blockers << QStringLiteral("Something else is already mounted at %1.").arg(value);
        } else if (!k) {
            p.warnings << (name.contains(':') ? QStringLiteral("%1 is a user property: ZFS stores the text without interpreting it.").arg(name)
                                              : QStringLiteral("STORM does not know the property %1. ZFS checks the value; if it is wrong the job fails and nothing changes.").arg(name));
        }
        if (p.blockers.isEmpty() && !current.isEmpty() && current == value)
            p.blockers << QStringLiteral("%1 is already %2.").arg(name, value);
    }
    if (!p.blockers.isEmpty())
        return;

    // What the change does beyond the property itself.
    const bool affectsMounting = name == "mountpoint" || name == "canmount" || (name == "readonly");
    const bool mounted = n.str("mounted") == "yes";
    if (name == "mountpoint" || (name == "canmount" && (inherit || value == "off"))) {
        p.blockers << remountObstacles(t, n, ctx);
        const int below = descendants(t, n.id).size() - 1;
        p.changes << (name == "mountpoint" ? QStringLiteral("Unmount %1 and mount it again at its new place").arg(n.name)
                                           : QStringLiteral("Unmount %1; it is no longer mounted").arg(n.name));
        if (below > 0)
            p.warnings << QStringLiteral("The %1 filesystem(s) below %2 whose mount point follows it move with it.").arg(below).arg(n.name);
    } else if (name == "readonly" && mounted) {
        p.changes << QStringLiteral("Remount %1 %2").arg(n.name, inherit ? "according to the inherited setting" : value == "on" ? "read-only" : "read-write");
        if (value == "on")
            p.warnings << "Programs that are writing to this filesystem start getting errors.";
    }
    if (name == "sync" && value == "disabled")
        p.warnings << "With sync=disabled, programs are told their data is safely on disk before it is. A crash or power loss can lose "
                      "the last few seconds of writes, including ones a database believed were committed.";
    if (name == "dedup" && !inherit && value != "off")
        p.warnings << "Deduplication needs a large table in memory for as long as the data exists. On a pool of any size it can make "
                      "the whole system slow, and turning it off later does not undo it for data already written.";
    if (name == "volsize" && bytes > 0) {
        qint64 now = 0;
        for (const QString &a : t.above(n.id))
            if (t.node(a)->kind == "geom")
                now = t.node(a)->num("size");
        if (now > 0 && bytes < now) {
            p.danger = Danger::Destructive;
            p.confirmToken = n.name;
            p.confirmPrompt = QStringLiteral("Type the full name of the volume (%1) to confirm:").arg(n.name);
            p.warnings << QStringLiteral("The volume shrinks from %1 to %2. Whatever is stored beyond the new end is destroyed; shrink the "
                                         "filesystem or partition table inside it first.").arg(humanSize(now), humanSize(bytes));
            for (const QString &a : t.above(n.id))
                if (t.node(a)->kind == "geom")
                    p.blockers << inUseReasons(t, *t.node(a));
        } else {
            p.warnings << "Whatever is inside the volume (a filesystem, a partition table, a guest) does not grow by itself.";
        }
    }
    if (!p.blockers.isEmpty()) {
        p.changes.clear();
        return;
    }
    const Known *info = k;
    if (inherit) {
        const bool root = !n.name.contains('/');
        p.changes.prepend(root ? QStringLiteral("Remove the setting of %1 on %2, so that the ZFS default applies").arg(name, n.name)
                               : QStringLiteral("Remove the setting of %1 on %2, so that it follows %3 (or the ZFS default)").arg(name, n.name, n.name.section('/', 0, -2)));
        p.steps.push_back({"Reset the property", {"zfs", "inherit", name, n.name}, !affectsMounting});
    } else {
        p.changes.prepend(QStringLiteral("Set %1 to %2 on %3").arg(name, bytes > 0 ? humanSize(bytes) : value.isEmpty() ? QStringLiteral("(empty)") : value, n.name));
        if (info && *info->hint)
            p.changes << QString::fromUtf8(info->hint);
        p.steps.push_back({"Set the property", {"zfs", "set", name + "=" + value, n.name}, !affectsMounting});
    }
    const int below = descendants(t, n.id).size() - 1;
    if (below > 0 && name != "mountpoint" && name != "canmount" && name != "quota" && name != "reservation" && name != "volsize")
        p.changes << QStringLiteral("The %1 dataset(s) below that inherit %2 change with it").arg(below).arg(name);
}

void propertyActions(const Node &n, QVector<Action> &out)
{
    if (n.kind != "dataset")
        return;
    out.push_back({"zfs.set", n.id, "Change a property", true, {},
                   {{"property", "Property", "choice", "compression", commonDatasetProperties()},
                    {"value", "New value", "string", ""}}});
    out.push_back({"zfs.inherit", n.id, "Reset a property to its inherited value", true, {},
                   {{"property", "Property", "choice", "compression", commonDatasetProperties()}}});
}

}  // namespace planning
}  // namespace storm
