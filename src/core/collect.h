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

private:
    struct Cached {
        QString key;
        QString fstyp;
    };
    QHash<QString, Cached> fstypCache_;
    QHash<QString, QJsonObject> healthCache_;
    QDateTime healthAt_;
};

}  // namespace storm
