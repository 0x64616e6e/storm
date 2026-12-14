// Device administration through CAM: look for new devices, re-read a
// device's size, spin disks down and up, and make removable media safe to unplug.
#include "plan_p.h"

namespace storm {
namespace planning {

// The CAM peripheral driver behind a disk node, from its name: "ada", "da", "cd" or empty.
static QString camDriver(const Node &n)
{
    static const QRegularExpression unit(QStringLiteral("^(ada|da|cd)\\d+$"));
    const auto m = unit.match(n.name);
    return n.kind == "disk" && m.hasMatch() ? m.captured(1) : QString();
}

void planCamRescan(Plan &p)
{
    p.title = "Look for new storage devices";
    p.changes << "Ask every storage controller to scan its buses for devices that were attached or removed";
    p.changes << "Devices already known are not changed";
    p.steps.push_back({"Rescan all buses", {"camcontrol", "rescan", "all"}, true});
}

void planCamReprobe(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Re-read the size and identity of %1").arg(n.name);
    const QString driver = camDriver(n);
    if (driver != "ada" && driver != "da") {
        p.blockers << "Only SATA, SAS, SCSI and USB disks can be re-read this way.";
        return;
    }
    p.facts.push_back({"Size known now", humanSize(n.num("size"))});
    p.changes << QStringLiteral("Ask %1 for its capacity again and pass any change on to the rest of the system").arg(n.name);
    p.changes << "Useful after a virtual disk or a storage-array volume was resized; nothing on the device is changed";
    p.steps.push_back({"Re-read the device", {"camcontrol", "reprobe", n.name}, true});
}

void planDiskStandby(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Spin down %1").arg(n.name);
    p.danger = Danger::Caution;
    const QString driver = camDriver(n);
    if (driver != "ada" && driver != "da") {
        p.blockers << "Only SATA, SAS, SCSI and USB disks can be spun down here.";
        return;
    }
    describeBacking(t, n.id, p);
    const QStringList busy = inUseReasons(t, n);
    if (driver == "ada") {
        p.changes << QStringLiteral("Put %1 into standby: the platters stop and the heads park").arg(n.name);
        p.changes << "It wakes up by itself the next time anything reads or writes it";
        if (!busy.isEmpty())
            p.warnings << QStringLiteral("%1 is in use, so it will probably spin up again almost immediately.").arg(n.name);
        p.steps.push_back({"Put the disk into standby", {"camcontrol", "standby", n.name}, true});
    } else {
        // A stopped SCSI unit does not wake up by itself; I/O to it fails until it is started.
        for (const QString &b : busy)
            p.blockers << b;
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Stop %1").arg(n.name);
        p.warnings << QStringLiteral("%1 stays stopped until it is started again or reattached; reads and writes fail in the meantime.").arg(n.name);
        p.steps.push_back({"Stop the unit", {"camcontrol", "stop", n.name}, true});
    }
}

void planDiskStart(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Start %1").arg(n.name);
    if (camDriver(n) != "da") {
        p.blockers << "Only SAS, SCSI and USB disks have a start command; SATA disks wake up by themselves.";
        return;
    }
    p.changes << QStringLiteral("Spin %1 up so that it accepts reads and writes again").arg(n.name);
    p.steps.push_back({"Start the unit", {"camcontrol", "start", n.name}, true});
}

static bool removable(const Node &n)
{
    return camDriver(n) == "cd" || (camDriver(n) == "da" && n.str("transport") == "USB");
}

void planDiskEject(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Make %1 safe to remove").arg(n.name);
    p.danger = Danger::Caution;
    if (!removable(n)) {
        p.blockers << "Only USB disks and optical drives can be ejected here.";
        return;
    }
    describeBacking(t, n.id, p);
    p.blockers << inUseReasons(t, n);
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Flush and stop %1 (or open the tray of an optical drive)").arg(n.name);
    p.changes << "It can be unplugged afterwards; plugging it in again brings it back";
    p.steps.push_back({"Eject the device", {"camcontrol", "eject", n.name}, true});
}

void deviceActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    const QString driver = camDriver(n);
    if (driver.isEmpty())
        return;
    if (removable(n)) {
        const QString why = inUseReasons(t, n).value(0);
        out.push_back({"disk.eject", n.id, "Make safe to remove (eject)", why.isEmpty(), why, {}});
    }
    if (driver == "cd")
        return;
    out.push_back({"cam.reprobe", n.id, "Re-read size and identity", true, {}, {}});
    if (driver == "ada") {
        out.push_back({"disk.standby", n.id, "Spin down", true, {}, {}});
    } else {
        const QString why = inUseReasons(t, n).value(0);
        out.push_back({"disk.standby", n.id, "Stop (spin down)", why.isEmpty(), why, {}});
        out.push_back({"disk.start", n.id, "Start (spin up)", true, {}, {}});
    }
}

}  // namespace planning
}  // namespace storm
