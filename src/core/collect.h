#pragma once

#include "rawinputs.h"

#include <QDateTime>

namespace storm {

// Reads raw discovery data from the running system. Not thread-safe; use from
// one thread at a time.
class Collector {
public:
    RawInputs collect();
    void dropCaches();  // forget probed signatures and health readings
    void setBackupDir(const QString &dir) { backupDir_ = dir; }


private:
    struct Cached {
        QString key;
        QString fstyp, dumpe2fs;
    };
    QHash<QString, Cached> fstypCache_;
    QHash<QString, QJsonObject> healthCache_;
    QDateTime healthAt_;
    QString backupDir_;
    QString importable_, importableDestroyed_;  // `zpool import` scans every device, so it is cached
    QDateTime importAt_;
};

}  // namespace storm
