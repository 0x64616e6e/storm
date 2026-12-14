// TRIM / discard. Three different things that must never look like one:
// discarding everything on a provider, discarding a free region of a
// partition table, and discarding the free blocks inside a UFS filesystem.
// Whole-device sanitize and secure erase are not here.
#include "plan_p.h"

namespace storm {
namespace planning {

// "yes", "no" or "unknown" for the disks under a node, and why.
static QString trimSupport(const Topology &t, const Node &n, QString *detail)
{
    QString verdict = "yes";
    QStringList notes;
    for (const QString &d : rootDisks(t, n.id)) {
        const Node *disk = t.node(d);
        const QString s = disk->str("trim");
        if (s == "no") {
            verdict = "no";
            notes << QStringLiteral("%1 does not support TRIM (delete method: %2)").arg(disk->name, disk->str("trimMethod"));
        } else if (s != "yes") {
            if (verdict == "yes")
                verdict = "unknown";
            notes << QStringLiteral("%1 does not say whether it supports TRIM").arg(disk->name);
        }
    }
    if (rootDisks(t, n.id).isEmpty())
        verdict = "unknown";
    *detail = notes.join("; ");
    return verdict;
}

// Blockers and warnings every discard shares.
static void trimCommon(const Topology &t, const Node &n, Plan &p)
{
    QString detail;
    const QString support = trimSupport(t, n, &detail);
    if (support == "no")
        p.blockers << detail + ".";
    else if (support == "unknown")
        p.warnings << (detail.isEmpty() ? QStringLiteral("STORM cannot tell whether this device supports TRIM") : detail)
                          + ". If it does not, the command fails or does nothing.";
    p.warnings << "Discarded blocks cannot be recovered by any tool: the device is told it may forget them. This is still "
                  "not a secure erase; a device may keep the old data internally for a while. Use sanitize for that.";
}

static QString trimDeviceObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 holds a partition table. Discard its partitions, or destroy the table first.").arg(n.name);
    QString detail;
    if (trimSupport(t, n, &detail) == "no")
        return detail + ".";
    return inUseReasons(t, n).value(0);
}

void planTrimDevice(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Discard everything on %1 (TRIM)").arg(n.name);
    if (!isProvider(n) || n.kind == "label") {
        p.blockers << "Choose the disk or partition itself.";
        return;
    }
    if (hasTable(n)) {
        p.blockers << trimDeviceObstacle(t, n);
        return;
    }
    guardDestructive(t, n, p);
    trimCommon(t, n, p);
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Tell the device that all %1 of %2 no longer hold data").arg(humanSize(n.num("size")), n.name);
    p.changes << "Whatever filesystem or data is there now is gone afterwards";
    p.steps.push_back({"Discard all blocks", {"trim", "-f", "/dev/" + n.name}, false});
}

static QString trimFreeObstacle(const Topology &t, const Node &n, QStringList *regions)
{
    for (const Region &r : partitionLayout(t, n.id).regions)
        if (r.free)
            *regions << regionChoice(r);
    if (regions->isEmpty())
        return "There is no free space of at least 1 MiB in this partition table.";
    QString detail;
    if (trimSupport(t, n, &detail) == "no")
        return detail + ".";
    // The kernel refuses to open a device for writing while any of its partitions is open.
    const QString busy = inUseReasons(t, n).value(0);
    return busy.isEmpty() ? QString() : busy + " The kernel does not allow part of a device to be discarded while any of its partitions is in use.";
}

void planTrimFree(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Discard a free region of %1 (TRIM)").arg(n.name);
    if (!hasTable(n)) {
        p.blockers << "There is no partition table on this device.";
        return;
    }
    const Layout layout = partitionLayout(t, n.id);
    const qint64 wanted = params.value("region").toString().section(' ', 0, 0).toLongLong();
    Region region;
    for (const Region &r : layout.regions)
        if (r.free && r.start == wanted)
            region = r;
    if (!region.free) {
        p.blockers << "That free region no longer exists.";
        return;
    }
    guardDestructive(t, n, p);  // blocks while any partition is in use, which the kernel requires anyway
    trimCommon(t, n, p);
    p.facts.push_back({"Free region", QStringLiteral("sectors %1 to %2, %3").arg(region.start).arg(region.end).arg(humanSize(region.bytes))});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Tell the device that sectors %1 to %2 (%3) no longer hold data").arg(region.start).arg(region.end).arg(humanSize(region.bytes));
    p.changes << "The partition table and the existing partitions are not touched";
    p.changes << "Anything left in that region by partitions deleted earlier can no longer be recovered";
    p.steps.push_back({"Discard the free region", {"trim", "-f", "-o", QString::number(region.start * layout.sectorSize),
                                                  "-l", QString::number(region.bytes), "/dev/" + n.name}, false});
}

static QString ufsTrimObstacle(const Topology &t, const Node &n)
{
    QString detail;
    if (trimSupport(t, n, &detail) == "no")
        return detail + ".";
    return fsToolObstacle(t, n, "fs.ufs");
}

void planUfsTrimFree(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Discard the free space inside the UFS filesystem on %1").arg(n.name);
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
    trimCommon(t, n, p);
    if (!p.blockers.isEmpty())
        return;
    p.changes << "Check the filesystem first; if it has any problem, stop without discarding anything";
    p.changes << "Tell the device that the blocks the filesystem is not using no longer hold data";
    p.changes << "Files and directories are not touched; deleted files can no longer be recovered";
    p.steps.push_back({"Check the filesystem without changing it", {"fsck_ffs", "-f", "-n", "/dev/" + n.name}, true});
    p.steps.push_back({"Discard the unused blocks", {"fsck_ffs", "-f", "-E", "-y", "/dev/" + n.name}, false});
}

void trimActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (!isProvider(n) || n.kind == "label")
        return;
    if (contentOf(t, n.id) == "ufs") {
        const QString why = ufsTrimObstacle(t, n);
        out.push_back({"ufs.trimfree", n.id, "Discard free space inside the filesystem (TRIM)", why.isEmpty(), why, {}});
    }
    if (hasTable(n)) {
        QStringList regions;
        const QString why = trimFreeObstacle(t, n, &regions);
        if (!regions.isEmpty()) {
            Action a{"trim.free", n.id, "Discard a free region (TRIM)", why.isEmpty(), why,
                     {{"region", "Free region", "choice", regions.first(), regions}}};
            a.advanced = true;
            out.push_back(a);
        }
    } else {
        const QString why = trimDeviceObstacle(t, n);
        Action a{"trim.device", n.id, QStringLiteral("Discard everything on %1 (TRIM)").arg(n.name), why.isEmpty(), why, {}};
        a.advanced = true;
        out.push_back(a);
    }
}

}  // namespace planning
}  // namespace storm
