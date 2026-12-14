// Internal to the planner: declarations shared between the plan_*.cpp files.
// Not part of the library's public interface; include plan.h instead.
#pragma once

#include "plan.h"

#include "capabilities.h"
#include "ext.h"
#include "format.h"
#include "fstab.h"
#include "layout.h"

#include <QRegularExpression>

namespace storm {
namespace planning {

// Filesystems the base system can mount directly with mount -t.
inline const QStringList kNativeFs{"ufs", "msdosfs", "ext2fs", "cd9660", "udf"};

// Filesystems mounted by a FUSE program rather than a kernel driver.
struct FuseMount {
    const char *fs, *capability, *program, *path, *title;
};

// One entry per filesystem STORM can create. Adding a filesystem means adding
// a row to kFormats in plan_fs.cpp, its argument builder there, and its capability.
struct Format {
    const char *op, *fs, *title, *capability;
};
const Format *formatFor(const QString &op);

const FuseMount *fuseMount(const QString &fs);
bool isProvider(const Node &n);
QStringList names(const Topology &t, const QStringList &ids);
QString providerMountObstacle(const Topology &t, const Node &n);
QString datasetMountObstacle(const Node &n);
QString unmountObstacle(const Topology &t, const Node &mount);
QString scrubObstacle(const Node &pool);
QStringList descendants(const Topology &t, const QString &dataset);
void describeBacking(const Topology &t, const QString &id, Plan &p);
QStringList inUseReasons(const Topology &t, const Node &n);
void guardDestructive(const Topology &t, const Node &n, Plan &p);
bool hasTable(const Node &n);
QString backupName(QString device);
qint64 parseSize(const QString &text);
QString missingCapability(const Topology &t, const QString &id);
void planMount(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p);
void planUnmount(const Topology &t, const Node &m, const QString &mode, const PlanContext &ctx, Plan &p);
QString stableDevice(const Topology &t, const Node &n, QString *how);
QString fstabAddObstacle(const Topology &t, const Node &n);
void appendMountSteps(const Topology &t, const QString &fs, const QString &dev, const QString &mp, bool readOnly, const QString &description, Plan &p);
FstabEntry bootEntry(const QString &fs, const QString &device, const QString &mp, const QString &options, Plan &p);
void planFstabAdd(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p);
QString fstabRemoveObstacle(const Node &n);
void planFstabRemove(const Node &n, Plan &p);
void extMountCheck(const Topology &t, const Node &n, bool readOnly, Plan &p);
void planSnapshot(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planScrub(const Node &n, Plan &p);
QString tableObstacle(const Topology &t, const Node &n);
void planDestroyTable(const Topology &t, const Node &n, Plan &p);
QStringList backupsFor(const Topology &t, const Node &n);
QString tableCreateObstacle(const Topology &t, const Node &n);
void planCreateTable(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planBackupTable(const Node &n, Plan &p);
void planRestoreTable(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planRecoverTable(const Node &n, Plan &p);
const Node *tableOwner(const Topology &t, const Node &part);
QStringList partitionTypes(const QString &scheme);
QString regionChoice(const Region &r);
QString scheme(const Node &owner);
QString tableEditObstacle(const Node &owner);
Step saveTableStep(const Node &owner);
QString labelObstacle(const Topology &t, const Node &owner, const QString &label);
void planAddPartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
QString partitionDeleteObstacle(const Topology &t, const Node &n);
void planDeletePartition(const Topology &t, const Node &n, Plan &p);
void planResizePartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planModifyPartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void partitionActions(const Topology &t, const Node &n, QVector<Action> &out);
QString formatObstacle(const Topology &t, const Node &n, const QString &capability);
QString deviceAfterFormat(const Topology &t, const Node &n, const QString &newLabelPath, QString *how);
void appendFstabStep(const Node &n, const FstabEntry &e, const QString &how, Plan &p);
void planFormat(const Topology &t, const Node &n, const Format &f, const QJsonObject &params, const PlanContext &ctx, Plan &p);
QString fsToolObstacle(const Topology &t, const Node &n, const QString &capability);
void planFsCheck(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planExtResize(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
QStringList activeSwap(const Topology &t, const Node &n);
QString swapOnObstacle(const Topology &t, const Node &n);
void planSwapOn(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planSwapOff(const Topology &t, const Node &n, Plan &p);
void formatActions(const Topology &t, const Node &n, QVector<Action> &out);

inline QString inUseReasonFor(const Topology &t, const Node &n) { return inUseReasons(t, n).value(0); }

// plan_zpool.cpp
QStringList poolCandidates(const Topology &t);
const Node *candidateDevice(const Topology &t, const QString &choice);

// plan_multipath.cpp
void planMultipath(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p);
void multipathActions(const Topology &t, const Node &n, QVector<Action> &out);

// plan_graid.cpp
void planRaidCreate(const Topology &t, const QJsonObject &params, Plan &p);
void planRaid(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p);
void raidActions(const Topology &t, const QString &nodeId, QVector<Action> &out);

// plan_geli.cpp
void planGeli(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p);
void geliActions(const Topology &t, const Node &n, QVector<Action> &out);

// plan_glabel.cpp
void planGlabel(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p);
void glabelActions(const Topology &t, const Node &n, QVector<Action> &out);

// plan_snapshot.cpp
void planSnapshot(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, const PlanContext &ctx, Plan &p);
void snapshotActions(const Topology &t, const Node &n, QVector<Action> &out);

// plan_props.cpp
void planDatasetProperty(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, const PlanContext &ctx, Plan &p);
void propertyActions(const Node &n, QVector<Action> &out);

// plan_dataset.cpp
void planDatasetKey(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, const PlanContext &ctx, Plan &p);
void planDatasetCreate(const Topology &t, const Node &parent, const QString &op, const QJsonObject &params, Plan &p);
void planDatasetRename(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p);
void planDatasetPromote(const Topology &t, const Node &n, Plan &p);
void planDatasetDestroy(const Topology &t, const Node &n, const PlanContext &ctx, Plan &p);
void datasetActions(const Topology &t, const Node &n, QVector<Action> &out);

// plan_poolmaint.cpp
void planPoolMaintenance(const Topology &t, const Node &pool, const QString &op, const QJsonObject &params, Plan &p);
void poolMaintenanceActions(const Topology &t, const Node &pool, QVector<Action> &out);

// plan_vdev.cpp
void planVdev(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p);
void vdevActions(const Topology &t, const QString &nodeId, QVector<Action> &out);
void planPoolExport(const Topology &t, const Node &pool, const PlanContext &ctx, Plan &p);
void planPoolDestroy(const Topology &t, const Node &pool, const PlanContext &ctx, Plan &p);
void planPoolRename(const Topology &t, const Node &pool, const QJsonObject &params, const PlanContext &ctx, Plan &p);
void planPoolImport(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p);
void planPoolCreate(const Topology &t, const QJsonObject &params, Plan &p);
void poolActions(const Topology &t, const QString &nodeId, QVector<Action> &out);

// plan_boot.cpp
void planBootcode(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planPartitionAttribute(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void bootActions(const Topology &t, const Node &n, QVector<Action> &out);
void planEfiLoader(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
QString poolBootcodeObstacle(const Topology &t, const Node &pool);
void planPoolBootcode(const Topology &t, const Node &pool, Plan &p);

// plan_device.cpp
void planCamRescan(Plan &p);
void planCamReprobe(const Node &n, Plan &p);
void planDiskStandby(const Topology &t, const Node &n, Plan &p);
void planDiskStart(const Node &n, Plan &p);
void planDiskEject(const Topology &t, const Node &n, Plan &p);
void deviceActions(const Topology &t, const Node &n, QVector<Action> &out);

// plan_trim.cpp
void planTrimDevice(const Topology &t, const Node &n, Plan &p);
void planTrimFree(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planUfsTrimFree(const Topology &t, const Node &n, Plan &p);
void trimActions(const Topology &t, const Node &n, QVector<Action> &out);

void planFstabChange(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p);

// plan_fsmaint.cpp
void planFsLabel(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void planUfsGrow(const Topology &t, const Node &n, Plan &p);
void planUfsTune(const Topology &t, const Node &n, const QJsonObject &params, Plan &p);
void maintenanceActions(const Topology &t, const Node &n, QVector<Action> &out);

}  // namespace planning
}  // namespace storm
