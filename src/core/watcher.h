#pragma once

#include <QObject>

class QSocketNotifier;

namespace storm {

// Emits changed() when the kernel reports storage-related events: devd
// notifications (device arrival/removal, GEOM, ZFS) and mount-table changes.
class SystemWatcher : public QObject {
    Q_OBJECT
public:
    explicit SystemWatcher(QObject *parent = nullptr);
    ~SystemWatcher() override;

signals:
    void changed();

private:
    void connectDevd();
    void closeDevd();

    int devd_ = -1, kq_ = -1;
    QSocketNotifier *devdNotifier_ = nullptr;
};

}  // namespace storm
