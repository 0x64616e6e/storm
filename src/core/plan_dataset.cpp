// ZFS filesystems and volumes: create, rename, promote, destroy.
// Encrypted datasets are not handled here: passing a passphrase or key needs
// the secrets support the job runner does not have yet.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

QString poolOf(const Node &dataset) { return dataset.name.section('/', 0, 0); }

bool isRootDataset(const Node &dataset) { return !dataset.name.contains('/'); }

// The dataset, every dataset below it, and all their snapshots.
QStringList subtree(const Topology &t, const Node &dataset)
{
    QStringList out;
    for (const QString &d : descendants(t, dataset.id)) {
        out << d;
        for (const QString &a : t.above(d))
            if (t.node(a)->kind == "snapshot")
                out << a;
    }
    return out;
}

// What stops a dataset (and everything below it) from being unmounted, moved or removed.
QStringList datasetBusyReasons(const Topology &t, const Node &dataset, const PlanContext *ctx)
{
    QStringList why;
    const QStringList tree = subtree(t, dataset);
    QStringList mounts;
    for (const QString &id : tree)
        for (const QString &a : t.above(id))
            if (t.node(a)->kind == "mount")
                mounts << a;
    for (const QString &m : mounts)
        if (t.node(m)->name == "/")
            return {QStringLiteral("%1 holds the root filesystem of the running system.").arg(dataset.name)};
    const Node *pool = t.node("pool:" + poolOf(dataset));
    const QString bootfs = pool ? pool->str("bootfs") : QString();
    if (!bootfs.isEmpty() && bootfs != "-" && tree.contains("dataset:" + bootfs))
        why << QStringLiteral("The pool boots from %1 (its bootfs property). Point bootfs elsewhere first.").arg(bootfs);
    for (const QString &m : mounts)
        for (const QString &below : t.above(m))
            if (t.node(below)->kind == "mount" && !mounts.contains(below))
                why << QStringLiteral("Unmount %1 first: it is mounted inside %2.").arg(t.node(below)->name, t.node(m)->name);
    // A volume can be used like a disk: swap, a filesystem, a pool member.
    for (const QString &id : tree)
        for (const QString &a : t.above(id))
            if (t.node(a)->kind == "geom")
                for (const QString &r : inUseReasons(t, *t.node(a)))
                    why << r;
    if (ctx && ctx->holders) {
        QStringList holders;
        for (const QString &m : mounts)
            for (const QString &h : ctx->holders(t.node(m)->name))
                holders << t.node(m)->name + ": " + h;
        if (!holders.isEmpty())
            why << QStringLiteral("Still in use by: %1%2. Close these first.")
                       .arg(holders.mid(0, 10).join("; "), holders.size() > 10 ? QStringLiteral("; and %1 more").arg(holders.size() - 10) : QString());
    }
    return why;
}

QString componentObstacle(const QString &name)
{
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.:-]{0,254}$"));
    return ok.match(name).hasMatch() ? QString()
                                     : QStringLiteral("A dataset name starts with a letter or digit and may contain letters, digits and _ . : - (no / or @).");
}

void describeDataset(const Topology &t, const Node &n, Plan &p)
{
    p.facts.push_back({"Dataset", QStringLiteral("%1 (%2), %3 used").arg(n.name, n.str("type"), humanSize(n.num("used")))});
    if (n.str("type") == "filesystem")
        p.facts.push_back({"Mount point", QStringLiteral("%1%2").arg(n.str("mountpoint"), n.str("mounted") == "yes" ? ", mounted" : ", not mounted")});
    if (!n.str("origin").isEmpty())
        p.facts.push_back({"Clone of", n.str("origin")});
    Q_UNUSED(t);
}

}  // namespace

void planDatasetCreate(const Topology &t, const Node &parent, const QString &op, const QJsonObject &params, Plan &p)
{
    const bool volume = op == "zfs.create.volume";
    const QString name = params.value("name").toString().trimmed();
    const QString full = parent.name + '/' + name;
    p.title = QStringLiteral("Create %1 %2").arg(volume ? "volume" : "filesystem", name.isEmpty() ? parent.name + "/…" : full);
    if (parent.kind != "dataset" || parent.str("type") != "filesystem") {
        p.blockers << "New datasets are created inside a ZFS filesystem.";
        return;
    }
    p.locks << "pool:" + poolOf(parent);
    const QString bad = componentObstacle(name);
    if (!bad.isEmpty())
        p.blockers << bad;
    else if (t.contains("dataset:" + full))
        p.blockers << QStringLiteral("%1 already exists.").arg(full);
    p.facts.push_back({"Inside", QStringLiteral("%1, %2 available").arg(parent.name, humanSize(parent.num("avail")))});

    QStringList argv{"zfs", "create"};
    if (volume) {
        const qint64 bytes = parseSize(params.value("size").toString());
        const qint64 size = bytes / 1048576 * 1048576;  // whole MiB, a multiple of any block size
        const bool sparse = params.value("sparse").toBool();
        if (bytes < 0 || size <= 0)
            p.blockers << "Give the volume size as a number with a unit, such as 512M or 20G.";
        else if (!sparse && size > parent.num("avail"))
            p.blockers << QStringLiteral("%1 has only %2 available. Make the volume smaller, or sparse.").arg(parent.name, humanSize(parent.num("avail")));
        if (!p.blockers.isEmpty())
            return;
        if (sparse) {
            argv << "-s";
            p.warnings << "A sparse volume promises more space than it reserves. If the pool fills up, writes to the volume fail, "
                          "which a filesystem or guest on top of it sees as a failing disk.";
        } else {
            p.changes << QStringLiteral("Reserve %1 of the pool for it").arg(humanSize(size));
        }
        argv << "-V" << QString::number(size) << full;
        p.changes << QStringLiteral("Create the volume %1 of %2; it appears as the device /dev/zvol/%1").arg(full, humanSize(size));
        p.steps.push_back({"Create the volume", argv, true});
        return;
    }
    const QString compression = params.value("compression").toString(QStringLiteral("inherit"));
    static const QStringList algorithms{"inherit", "on", "off", "lz4", "zstd", "gzip", "zle"};
    if (!algorithms.contains(compression))
        p.blockers << QStringLiteral("Compression can be: %1.").arg(algorithms.join(", "));
    const QString mountpoint = params.value("mountpoint").toString().trimmed();
    static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f]*$"));
    if (!mountpoint.isEmpty() && mountpoint != "none" && mountpoint != "legacy" && !okPath.match(mountpoint).hasMatch())
        p.blockers << "The mount point must be an absolute path, 'none', 'legacy', or empty to follow the parent.";
    else if (okPath.match(mountpoint).hasMatch() && t.contains("mount:" + mountpoint))
        p.blockers << QStringLiteral("Something is already mounted at %1.").arg(mountpoint);
    const QString quotaText = params.value("quota").toString().trimmed();
    const qint64 quota = quotaText.isEmpty() ? 0 : parseSize(quotaText);
    if (quota < 0)
        p.blockers << "Give the quota as a number with a unit, such as 50G, or leave it empty for none.";
    if (!p.blockers.isEmpty())
        return;
    if (compression != "inherit")
        argv << "-o" << "compression=" + compression;
    if (!mountpoint.isEmpty())
        argv << "-o" << "mountpoint=" + mountpoint;
    if (quota > 0)
        argv << "-o" << QStringLiteral("quota=%1").arg(quota);
    // Encryption: a dataset inside an encrypted one shares its key; otherwise it can get its own passphrase.
    const QString inherited = parent.str("encryption");
    const bool parentEncrypted = !inherited.isEmpty() && inherited != "off" && inherited != "-";
    const bool ownKey = params.value("encrypt").toBool() && !parentEncrypted;
    if (ownKey) {
        argv << "-o" << "encryption=on" << "-o" << "keyformat=passphrase" << "-o" << "keylocation=prompt";
        p.secrets.push_back({"passphrase", QStringLiteral("New passphrase for %1 (at least 8 characters)").arg(full), true});
        p.changes << "Encrypt it with its own passphrase, which STORM does not store";
        p.warnings << "Without the passphrase the data cannot be recovered by anyone. After a restart the dataset stays locked "
                      "and unmounted until the passphrase is given again.";
    } else if (parentEncrypted) {
        p.changes << QStringLiteral("It is encrypted with the same key as %1").arg(parent.str("encryptionroot").isEmpty() ? parent.name : parent.str("encryptionroot"));
    }
    argv << full;
    const QString parentMount = parent.str("mountpoint");
    const QString where = !mountpoint.isEmpty() ? mountpoint
                        : parentMount.startsWith('/') ? (parentMount == "/" ? "" : parentMount) + "/" + name : QString();
    p.changes << QStringLiteral("Create the filesystem %1").arg(full);
    p.changes << (where.startsWith('/') ? QStringLiteral("Mount it at %1").arg(where)
                                        : QStringLiteral("It is not mounted (mount point: %1)").arg(where.isEmpty() ? parentMount : where));
    if (quota > 0)
        p.changes << QStringLiteral("Limit it, with everything below it, to %1").arg(humanSize(quota));
    if (compression == "inherit")
        p.changes << QStringLiteral("Other settings follow %1 (compression: %2)").arg(parent.name, parent.str("compression"));
    p.steps.push_back({"Create the filesystem", argv, true, {}, {}, {}, {}, ownKey ? QStringLiteral("passphrase") : QString()});
}

void planDatasetRename(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const QString target = params.value("name").toString().trimmed();
    p.title = QStringLiteral("Rename %1 to %2").arg(n.name, target.isEmpty() ? QStringLiteral("…") : target);
    p.danger = Danger::Caution;
    if (n.kind != "dataset") {
        p.blockers << "Not a ZFS dataset.";
        return;
    }
    p.locks << "pool:" + poolOf(n);
    describeDataset(t, n, p);
    if (isRootDataset(n)) {
        p.blockers << "This is the pool's root dataset; rename the pool instead.";
        return;
    }
    const QString newParent = target.section('/', 0, -2), leaf = target.section('/', -1);
    if (!target.contains('/') || !componentObstacle(leaf).isEmpty())
        p.blockers << QStringLiteral("Give the full new name, such as %1/newname.").arg(n.name.section('/', 0, -2));
    else if (target == n.name)
        p.blockers << "That is already its name.";
    else if (target.section('/', 0, 0) != poolOf(n))
        p.blockers << QStringLiteral("A dataset cannot be renamed into another pool (%1); that takes send and receive.").arg(target.section('/', 0, 0));
    else if (t.contains("dataset:" + target))
        p.blockers << QStringLiteral("%1 already exists.").arg(target);
    else if (!t.contains("dataset:" + newParent) || t.node("dataset:" + newParent)->str("type") != "filesystem")
        p.blockers << QStringLiteral("%1 does not exist or is not a filesystem; create it first.").arg(newParent);
    else if (target.startsWith(n.name + '/'))
        p.blockers << "A dataset cannot be moved inside itself.";
    p.blockers << datasetBusyReasons(t, n, &ctx);
    if (!p.blockers.isEmpty())
        return;
    const QStringList tree = subtree(t, n);
    for (const QString &id : tree)
        p.affected << t.node(id)->name;
    p.changes << QStringLiteral("Rename %1 and the %2 dataset(s) and snapshot(s) below it").arg(n.name).arg(tree.size() - 1);
    p.changes << "Filesystems whose mount point follows their name are remounted at the new place";
    p.warnings << "Anything that refers to the old name (scripts, jails, backup jobs, /etc/fstab for legacy mounts) must be updated by hand.";
    p.steps.push_back({"Rename the dataset", {"zfs", "rename", n.name, target}, false});
}

void planDatasetPromote(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Promote the clone %1").arg(n.name);
    p.danger = Danger::Caution;
    if (n.kind != "dataset" || n.str("origin").isEmpty()) {
        p.blockers << "Only a clone can be promoted.";
        return;
    }
    p.locks << "pool:" + poolOf(n);
    describeDataset(t, n, p);
    const QString origin = n.str("origin"), parent = origin.section('@', 0, 0);
    p.changes << QStringLiteral("Make %1 independent: it takes over the snapshot %2 and the ones before it").arg(n.name, origin);
    p.changes << QStringLiteral("%1 becomes a clone of %2 in turn, and can then be destroyed without affecting it").arg(parent, n.name);
    p.changes << "No data is copied or lost";
    p.steps.push_back({"Promote the clone", {"zfs", "promote", n.name}, false});
}

void planDatasetDestroy(const Topology &t, const Node &n, const PlanContext &ctx, Plan &p)
{
    p.title = QStringLiteral("Destroy %1").arg(n.name);
    p.danger = Danger::Destructive;
    if (n.kind != "dataset") {
        p.blockers << "Not a ZFS dataset.";
        return;
    }
    p.locks << "pool:" + poolOf(n);
    describeDataset(t, n, p);
    if (isRootDataset(n)) {
        p.blockers << "This is the pool's root dataset. To remove everything, destroy the pool instead.";
        return;
    }
    const QStringList tree = subtree(t, n);
    for (const QString &id : tree)
        p.affected << t.node(id)->name;
    // Clones elsewhere that depend on a snapshot in this subtree would have to go too; that is never done silently.
    for (const QString &id : tree)
        if (t.node(id)->kind == "snapshot")
            for (const QString &clone : t.above(id))
                if (t.node(clone)->kind == "dataset" && !tree.contains(clone))
                    p.blockers << QStringLiteral("%1 is a clone of %2. Promote or destroy that clone first.").arg(t.node(clone)->name, t.node(id)->name);
    p.blockers << datasetBusyReasons(t, n, &ctx);
    p.confirmToken = n.name;
    p.confirmPrompt = QStringLiteral("Type the full name of the dataset (%1) to confirm:").arg(n.name);
    if (!p.blockers.isEmpty())
        return;
    p.changes << (tree.size() > 1 ? QStringLiteral("Destroy %1 together with the %2 dataset(s) and snapshot(s) listed below").arg(n.name).arg(tree.size() - 1)
                                  : QStringLiteral("Destroy %1").arg(n.name));
    p.changes << "The space they use is returned to the pool. There is no undo";
    QStringList argv{"zfs", "destroy"};
    if (tree.size() > 1)
        argv << "-r";
    argv << n.name;
    p.steps.push_back({"Destroy the dataset", argv, false});
}

// Unlocking, locking and re-keying an encrypted dataset. These act on the
// encryption root: the dataset that owns the key the ones below it share.
void planDatasetKey(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    p.title = QStringLiteral("Encryption key of %1").arg(n.name);
    p.danger = Danger::Caution;
    const QString encryption = n.str("encryption"), status = n.str("keystatus");
    if (n.kind != "dataset" || encryption.isEmpty() || encryption == "off" || encryption == "-") {
        p.blockers << "Not an encrypted ZFS dataset.";
        return;
    }
    if (!n.str("encryptionroot").isEmpty() && n.str("encryptionroot") != n.name) {
        p.blockers << QStringLiteral("%1 uses the key of %2. Unlock, lock or re-key that dataset.").arg(n.name, n.str("encryptionroot"));
        return;
    }
    p.locks << "pool:" + poolOf(n);
    describeDataset(t, n, p);
    p.facts.push_back({"Key", status == "available" ? QStringLiteral("loaded (unlocked)") : status == "unavailable" ? QStringLiteral("not loaded (locked)") : QStringLiteral("state unknown")});

    if (op == "zfs.loadkey") {
        p.title = QStringLiteral("Unlock %1").arg(n.name);
        if (status == "available")
            p.blockers << QStringLiteral("%1 is already unlocked.").arg(n.name);
        if (!p.blockers.isEmpty())
            return;
        p.secrets.push_back({"passphrase", QStringLiteral("Passphrase for %1").arg(n.name), false});
        p.changes << QStringLiteral("Load the key of %1, which unlocks it and every dataset below that shares the key").arg(n.name);
        p.steps.push_back({"Load the key", {"zfs", "load-key", n.name}, true, {}, {}, {}, {}, "passphrase"});
        const QString mp = n.str("mountpoint");
        if (params.value("mount").toBool(true) && n.str("type") == "filesystem" && n.str("canmount") != "off" && mp.startsWith('/')) {
            p.changes << QStringLiteral("Mount it at %1").arg(mp);
            p.steps.push_back({"Mount the dataset", {"zfs", "mount", n.name}, true});
        }
        p.warnings << "A wrong passphrase makes the job fail; nothing is changed and you can try again.";
    } else if (op == "zfs.unloadkey") {
        p.title = QStringLiteral("Lock %1").arg(n.name);
        if (status == "unavailable")
            p.blockers << QStringLiteral("%1 is already locked.").arg(n.name);
        p.blockers << datasetBusyReasons(t, n, &ctx);
        if (!p.blockers.isEmpty())
            return;
        // Everything sharing the key has to be unmounted first, deepest first.
        QStringList mounted;
        for (const QString &d : descendants(t, n.id))
            if (t.node(d)->str("mounted") == "yes")
                mounted.prepend(t.node(d)->name);
        for (const QString &name : mounted) {
            p.affected << name;
            p.steps.push_back({"Unmount " + name, {"zfs", "unmount", name}, true});
        }
        p.changes << (mounted.isEmpty() ? QStringLiteral("Forget the key of %1").arg(n.name)
                                        : QStringLiteral("Unmount the %1 filesystem(s) listed below, then forget the key of %2").arg(mounted.size()).arg(n.name));
        p.changes << "The data becomes unreadable until the passphrase is given again; nothing is deleted";
        p.steps.push_back({"Unload the key", {"zfs", "unload-key", n.name}, true});
    } else if (op == "zfs.changekey") {
        p.title = QStringLiteral("Change the passphrase of %1").arg(n.name);
        if (status != "available")
            p.blockers << QStringLiteral("%1 has to be unlocked before its passphrase can be changed.").arg(n.name);
        if (!p.blockers.isEmpty())
            return;
        p.secrets.push_back({"passphrase", QStringLiteral("New passphrase for %1 (at least 8 characters)").arg(n.name), true});
        p.changes << QStringLiteral("Replace the passphrase that protects %1; the old one stops working").arg(n.name);
        p.changes << "The data itself is not re-encrypted, so this is quick";
        p.warnings << "Snapshots and copies sent elsewhere earlier still open with the old passphrase.";
        p.steps.push_back({"Change the passphrase", {"zfs", "change-key", "-o", "keyformat=passphrase", "-o", "keylocation=prompt", n.name},
                           false, {}, {}, {}, {}, "passphrase"});
    } else {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
}

void datasetActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    // An encryption root can be unlocked, locked and given a new passphrase.
    const QString encryption = n.str("encryption");
    if (n.kind == "dataset" && !encryption.isEmpty() && encryption != "off" && encryption != "-"
        && (n.str("encryptionroot").isEmpty() || n.str("encryptionroot") == n.name)) {
        if (n.str("keystatus") != "available")
            out.push_back({"zfs.loadkey", n.id, "Unlock with passphrase", true, {}, {{"mount", "Mount it afterwards", "bool", true}}});
        if (n.str("keystatus") != "unavailable") {
            const QString busy = datasetBusyReasons(t, n, nullptr).value(0);
            out.push_back({"zfs.unloadkey", n.id, "Lock (unload key)", busy.isEmpty(), busy, {}});
            out.push_back({"zfs.changekey", n.id, "Change passphrase", n.str("keystatus") == "available",
                           n.str("keystatus") == "available" ? QString() : QStringLiteral("Unlock it first."), {}});
        }
    }
    if (n.kind != "dataset")
        return;
    if (n.str("type") == "filesystem") {
        out.push_back({"zfs.create", n.id, "Create filesystem inside", true, {},
                       {{"name", QStringLiteral("Name (inside %1)").arg(n.name), "string", ""},
                        {"compression", "Compression", "choice", "inherit", {"inherit", "on", "off", "lz4", "zstd", "gzip", "zle"}},
                        {"mountpoint", "Mount point (empty = follow the parent)", "string", ""},
                        {"quota", "Quota (e.g. 50G; empty = none)", "string", ""},
                        {"encrypt", "Encrypt with its own passphrase", "bool", false}}});
        out.push_back({"zfs.create.volume", n.id, "Create volume inside", true, {},
                       {{"name", QStringLiteral("Name (inside %1)").arg(n.name), "string", ""},
                        {"size", "Size (e.g. 20G)", "string", ""},
                        {"sparse", "Sparse: do not reserve the space", "bool", false}}});
    }
    if (isRootDataset(n))
        return;  // the pool's root dataset is renamed and destroyed with the pool
    const QString busy = datasetBusyReasons(t, n, nullptr).value(0);
    out.push_back({"zfs.rename", n.id, "Rename or move", busy.isEmpty(), busy, {{"name", "New full name", "string", n.name}}});
    if (!n.str("origin").isEmpty())
        out.push_back({"zfs.promote", n.id, "Promote clone", true, {}, {}});
    Action destroy{"zfs.destroy", n.id, "Destroy dataset", busy.isEmpty(), busy, {}};
    destroy.advanced = true;
    out.push_back(destroy);
}

}  // namespace planning
}  // namespace storm
