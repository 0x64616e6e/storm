// Boot code for BIOS booting, the partition attributes boot loaders look at, and the
// loader file a UEFI machine starts from, which lives on the EFI system partition.
#include "plan_p.h"

namespace storm {
namespace planning {

// Where boot code can be installed on this node, and which images apply.
// "gpt": a freebsd-boot partition on a GPT disk. "mbr": a disk with an MBR table.
static QString bootTarget(const Topology &t, const Node &n, QStringList *images, QString *suggested)
{
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (owner && scheme(*owner) == "GPT" && n.str("type") == "freebsd-boot") {
        *images = {"gptzfsboot", "gptboot"};
        // Suggest the loader that matches what is on the disk.
        *suggested = "gptboot";
        for (const QString &sibling : t.above(owner->id))
            if (t.node(sibling)->str("type") == "freebsd-zfs")
                *suggested = "gptzfsboot";
        return "gpt";
    }
    if (hasTable(n) && scheme(n) == "MBR") {
        *images = {"mbr", "boot0"};
        *suggested = "mbr";
        return "mbr";
    }
    return {};
}

void planBootcode(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    QStringList images;
    QString suggested;
    const QString where = bootTarget(t, n, &images, &suggested);
    const QString image = params.value("loader").toString(suggested);
    p.title = QStringLiteral("Install BIOS boot code on %1").arg(n.name);
    p.danger = Danger::Caution;
    if (where.isEmpty()) {
        p.blockers << "Boot code goes on a freebsd-boot partition of a GPT disk, or on a disk with an MBR partition table.";
        return;
    }
    const QString missing = missingCapability(t, "boot.bios");
    if (!missing.isEmpty()) {
        p.blockers << "Not available on this system. " + missing;
        return;
    }
    if (!images.contains(image)) {
        p.blockers << QStringLiteral("Choose one of: %1.").arg(images.join(", "));
        return;
    }
    describeBacking(t, n.id, p);
    p.warnings << "This is for machines that start through BIOS (legacy boot). A machine that starts through UEFI does not "
                  "use it: its loader is a file on the EFI system partition, installed from that partition's own actions.";
    p.warnings << "The boot code on the device now is overwritten and is not saved.";
    if (where == "gpt") {
        const Node *owner = tableOwner(t, n);
        p.warnings << "gptzfsboot starts a system on ZFS; gptboot starts one on UFS. With the wrong one the machine does not boot.";
        if (image != suggested)
            p.warnings << QStringLiteral("%1 has %2 freebsd-zfs partition, so %3 is the usual choice.")
                              .arg(owner->name, suggested == "gptzfsboot" ? "a" : "no", suggested);
        p.changes << QStringLiteral("Write the protective MBR boot code to %1").arg(owner->name);
        p.changes << QStringLiteral("Write %1 into %2 (%3); gpart refuses if it does not fit").arg(image, n.name, humanSize(n.num("size")));
        p.changes << "The partition table and all other partitions are not touched";
        p.steps.push_back({"Install the boot code", {"gpart", "bootcode", "-b", "/boot/pmbr", "-p", "/boot/" + image,
                                                     "-i", n.str("index"), owner->name}, false});
    } else {
        if (image == "boot0")
            p.warnings << "boot0 is a boot menu that asks which slice to start. It also keeps settings in the first sector of the disk.";
        p.changes << QStringLiteral("Write %1 to the first sector of %2")
                         .arg(image == "mbr" ? "the standard boot code, which starts the active partition," : "the boot0 boot menu", n.name);
        p.changes << "The partition table and all partitions are not touched";
        p.steps.push_back({"Install the boot code", {"gpart", "bootcode", "-b", "/boot/" + image, n.name}, false});
    }
}

// The file UEFI firmware looks for when nothing else is configured, by machine type.
static QString fallbackLoaderName()
{
    const QString arch = QSysInfo::currentCpuArchitecture();
    return arch == "arm64" ? "bootaa64.efi" : arch == "i386" ? "bootia32.efi" : arch == "riscv64" ? "bootriscv64.efi" : "bootx64.efi";
}

// Why the FreeBSD loader cannot be copied onto this EFI system partition; empty when it can.
static QString efiLoaderObstacle(const Topology &t, const Node &n, QString *mountpoint)
{
    if (n.kind != "partition" || n.str("type") != "efi")
        return "Not an EFI system partition.";
    const QString missing = missingCapability(t, "boot.efi");
    if (!missing.isEmpty())
        return "Not available on this system. " + missing;
    if (n.str("content") != "msdosfs")
        return QStringLiteral("%1 does not hold a FAT filesystem. Format it first.").arg(n.name);
    const QStringList mounts = mountsOf(t, n.id);
    if (mounts.isEmpty())
        return QStringLiteral("%1 is not mounted. Mount it first; STORM copies the loader into the mounted filesystem.").arg(n.name);
    const Node *m = t.node(mounts.first());
    if (m->str("options").split(',').contains("read-only"))
        return QStringLiteral("%1 is mounted read-only.").arg(m->name);
    *mountpoint = m->name;
    return {};
}

void planEfiLoader(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Install the FreeBSD UEFI loader on %1").arg(n.name);
    p.danger = Danger::Caution;
    QString mp;
    const QString why = efiLoaderObstacle(t, n, &mp);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    const bool fallback = params.value("fallback").toBool(false);
    const QString own = mp + "/efi/freebsd/loader.efi", generic = mp + "/efi/boot/" + fallbackLoaderName();
    describeBacking(t, n.id, p);
    p.facts.push_back({"Mounted at", mp});
    p.changes << QStringLiteral("Copy /boot/loader.efi to %1, replacing the loader that is there").arg(own);
    p.steps.push_back({"Make sure the folder exists", {"mkdir", "-p", mp + "/efi/freebsd"}, true});
    p.steps.push_back({"Copy the loader", {"cp", "/boot/loader.efi", own}, false});
    if (fallback) {
        p.changes << QStringLiteral("Copy it to %1 as well: the file firmware starts when it has no boot entry of its own").arg(generic);
        p.warnings << QStringLiteral("If another operating system put its loader at %1, it is overwritten and that system may no longer start by itself.").arg(generic);
        p.steps.push_back({"Make sure the folder exists", {"mkdir", "-p", mp + "/efi/boot"}, true});
        p.steps.push_back({"Copy the loader to the fallback location", {"cp", "/boot/loader.efi", generic}, false});
    }
    p.changes << "The firmware's own boot entries are not created or changed";
    p.warnings << "The loader being replaced is not saved. If the new one does not start the system, it has to be repaired from other boot media.";
    p.warnings << "This is for machines that start through UEFI. A machine that starts through BIOS does not use it.";
}

// The disks under a pool that have a freebsd-boot partition: where BIOS boot code for the pool lives.
static QVector<QPair<const Node *, const Node *>> poolBootPartitions(const Topology &t, const Node &pool, int *efiDisks)
{
    QVector<QPair<const Node *, const Node *>> out;  // (disk with the table, its freebsd-boot partition)
    QSet<QString> seen;
    QStringList queue = t.below(pool.id);
    while (!queue.isEmpty()) {
        const Node *v = t.node(queue.takeFirst());
        if (!v || seen.contains(v->id))
            continue;
        seen << v->id;
        if (v->kind == "vdev") {
            queue += t.below(v->id);
            continue;
        }
        const Node *owner = v->kind == "partition" ? tableOwner(t, *v) : nullptr;
        if (!owner || scheme(*owner) != "GPT" || seen.contains("table:" + owner->id))
            continue;
        seen << "table:" + owner->id;
        for (const QString &sibling : t.above(owner->id)) {
            const Node *s = t.node(sibling);
            if (s->kind != "partition")
                continue;
            if (s->str("type") == "freebsd-boot")
                out.push_back({owner, s});
            else if (s->str("type") == "efi" && efiDisks)
                ++*efiDisks;
        }
    }
    return out;
}

QString poolBootcodeObstacle(const Topology &t, const Node &pool)
{
    const QString missing = missingCapability(t, "boot.bios");
    if (!missing.isEmpty())
        return "Not available on this system. " + missing;
    if (poolBootPartitions(t, pool, nullptr).isEmpty())
        return QStringLiteral("None of the disks of pool %1 has a freebsd-boot partition, which is where BIOS boot code goes.").arg(pool.name);
    return {};
}

void planPoolBootcode(const Topology &t, const Node &pool, Plan &p)
{
    p.title = QStringLiteral("Install BIOS boot code on the disks of pool %1").arg(pool.name);
    p.danger = Danger::Caution;
    const QString why = poolBootcodeObstacle(t, pool);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    int efiDisks = 0;
    const auto targets = poolBootPartitions(t, pool, &efiDisks);
    for (const auto &d : targets) {
        p.facts.push_back({d.first->name, QStringLiteral("boot partition %1 (%2)").arg(d.second->name, humanSize(d.second->num("size")))});
        p.changes << QStringLiteral("Write the protective MBR boot code to %1 and gptzfsboot into %2").arg(d.first->name, d.second->name);
        p.affected << d.second->name;
        p.steps.push_back({QStringLiteral("Install the boot code on %1").arg(d.first->name),
                           {"gpart", "bootcode", "-b", "/boot/pmbr", "-p", "/boot/gptzfsboot", "-i", d.second->str("index"), d.first->name}, false});
    }
    p.changes << "Partition tables and all other partitions are not touched";
    p.changes << "With the same boot code on every disk, the machine can start from any of them when one fails";
    p.warnings << "The boot code on these disks now is overwritten and is not saved.";
    p.warnings << "This is for machines that start through BIOS (legacy boot). A machine that starts through UEFI does not use it.";
    if (efiDisks > 0)
        p.warnings << QStringLiteral("%1 of the pool's disks also ha%2 an EFI system partition. Its loader is a file, installed separately from that partition's own actions.")
                          .arg(efiDisks).arg(efiDisks == 1 ? "s" : "ve");
    if (pool.str("bootfs") == "-" || pool.str("bootfs").isEmpty())
        p.warnings << QStringLiteral("Pool %1 has no boot filesystem set (bootfs); boot code alone does not make it startable.").arg(pool.name);
}

// The attributes STORM manages for a partition scheme.
static QStringList manageableAttributes(const QString &scheme)
{
    if (scheme == "GPT")
        return {"bootme", "bootonce"};  // bootfailed belongs to the loader; lenovofix rewrites the protective MBR
    if (scheme == "MBR" || scheme == "EBR")
        return {"active"};
    return {};
}

void planPartitionAttribute(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString attribute = params.value("attribute").toString(), state = params.value("state").toString(QStringLiteral("set"));
    p.title = QStringLiteral("%1 the %2 attribute on %3").arg(state == "unset" ? "Clear" : "Set", attribute.isEmpty() ? QStringLiteral("…") : attribute, n.name);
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
    const QStringList allowed = manageableAttributes(scheme(*owner));
    if (!allowed.contains(attribute)) {
        p.blockers << (allowed.isEmpty() ? QStringLiteral("%1 partitions have no attributes STORM manages.").arg(scheme(*owner))
                                         : QStringLiteral("Choose one of: %1.").arg(allowed.join(", ")));
        return;
    }
    if (state != "set" && state != "unset") {
        p.blockers << "Choose set or unset.";
        return;
    }
    const bool present = n.str("attrib").split(',', Qt::SkipEmptyParts).contains(attribute);
    if (present == (state == "set")) {
        p.blockers << QStringLiteral("%1 %2 the %3 attribute.").arg(n.name, present ? "already has" : "does not have", attribute);
        return;
    }
    describeBacking(t, n.id, p);
    p.facts.push_back({"Attributes now", n.str("attrib").isEmpty() ? QStringLiteral("none") : n.str("attrib")});
    if (attribute == "active")
        p.changes << (state == "set" ? QStringLiteral("Mark %1 as the partition the BIOS boot code starts; any other partition loses the mark").arg(n.name)
                                     : QStringLiteral("Remove the active mark from %1; the disk then has no partition to boot").arg(n.name));
    else if (attribute == "bootme")
        p.changes << (state == "set" ? QStringLiteral("Let the gptboot loader try to start the system from %1").arg(n.name)
                                     : QStringLiteral("Stop the gptboot loader from trying %1").arg(n.name));
    else
        p.changes << (state == "set" ? QStringLiteral("Let the gptboot loader try %1 once, at the next boot only (this also sets bootme)").arg(n.name)
                                     : QStringLiteral("Cancel the one-time boot attempt from %1").arg(n.name));
    p.changes << "The data inside the partition is not touched";
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    p.warnings << "These attributes only matter to BIOS boot code (gptboot, the MBR boot code). UEFI firmware ignores them.";
    p.steps.push_back(saveTableStep(*owner));
    p.steps.push_back({"Change the attribute", {"gpart", state, "-a", attribute, "-i", n.str("index"), owner->name}, false});
}

void bootActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    QStringList images;
    QString suggested;
    if (!bootTarget(t, n, &images, &suggested).isEmpty()) {
        const QString missing = missingCapability(t, "boot.bios");
        const QString why = missing.isEmpty() ? QString() : "Not available on this system. " + missing;
        Action a{"gpart.bootcode", n.id, "Install BIOS boot code", why.isEmpty(), why,
                 {{"loader", "Boot code", "choice", suggested, images}}};
        a.advanced = true;
        out.push_back(a);
    }
    if (n.kind == "partition" && n.str("type") == "efi") {
        QString mp;
        const QString why = efiLoaderObstacle(t, n, &mp);
        Action a{"efi.loader", n.id, "Install the FreeBSD UEFI loader", why.isEmpty(), why,
                 {{"fallback", QStringLiteral("Also install it as the fallback loader (efi/boot/%1)").arg(fallbackLoaderName()), "bool", false}}};
        a.advanced = true;
        out.push_back(a);
    }
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner)
        return;
    const QStringList attributes = manageableAttributes(scheme(*owner));
    if (attributes.isEmpty())
        return;
    const QString why = tableEditObstacle(*owner);
    const bool has = n.str("attrib").split(',', Qt::SkipEmptyParts).contains(attributes.first());
    Action a{"gpart.attribute", n.id, "Set or clear a boot attribute", why.isEmpty(), why,
             {{"attribute", "Attribute", "choice", attributes.first(), attributes},
              {"state", "Change", "choice", has ? "unset" : "set", {"set", "unset"}}}};
    a.advanced = true;
    out.push_back(a);
}

}  // namespace planning
}  // namespace storm
