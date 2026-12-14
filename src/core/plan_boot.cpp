// Boot code for BIOS booting, and the partition attributes boot loaders look at.
// UEFI booting is different: its loader is a file on the EFI system partition,
// which STORM does not manage.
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
                  "use it: its loader is a file on the EFI system partition, which STORM does not manage.";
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
