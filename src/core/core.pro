include(../../common.pri)
TEMPLATE = lib
CONFIG += staticlib
TARGET = stormcore
QT = core concurrent
HEADERS += topology.h rawinputs.h build.h layout.h capabilities.h plan.h plan_p.h runner.h \
           collect.h engine.h watcher.h protocol.h format.h fstab.h ext.h holders.h
SOURCES += topology.cpp build.cpp layout.cpp capabilities.cpp plan.cpp runner.cpp \
           plan_common.cpp plan_mount.cpp plan_zfs.cpp plan_partition.cpp plan_fs.cpp plan_fsmaint.cpp plan_trim.cpp plan_device.cpp plan_boot.cpp plan_zpool.cpp plan_vdev.cpp plan_poolmaint.cpp plan_dataset.cpp plan_props.cpp plan_snapshot.cpp plan_glabel.cpp plan_geli.cpp plan_graid.cpp plan_multipath.cpp \
           collect.cpp engine.cpp watcher.cpp format.cpp fstab.cpp ext.cpp holders.cpp
