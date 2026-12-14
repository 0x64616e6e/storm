#pragma once

#include "collect.h"
#include "topology.h"

#include <QFutureWatcher>
#include <QJsonArray>
#include <QObject>
#include <QTimer>
#include <functional>

namespace storm {

// Owns the current topology. Discovery runs on a worker thread, is coalesced,
// and is triggered by kernel events, a slow poll, and explicit requests.
class Engine : public QObject {
    Q_OBJECT
public:
    explicit Engine(QObject *parent = nullptr);
    ~Engine() override;

    void start(bool watchSystem = true);
    // Where stormd keeps saved partition tables; call before start().
    void setBackupDir(const QString &dir) { collector_.setBackupDir(dir); }

    const Topology &topology() const { return topology_; }
    quint64 generation() const { return generation_; }
    const QJsonArray &capabilities() const { return capabilities_; }
    bool ready() const { return generation_ > 0; }

    void refresh(bool dropCaches = false);
    // Runs `done` once a discovery pass that started after this call finishes.
    void refreshThen(std::function<void()> done);

    // zfs get all, as [{property, value, source}]. The dataset must exist in
    // the current topology.
    QJsonArray datasetProperties(const QString &dataset, QString *error) const;

signals:
    void topologyChanged();  // contents differ from the previous generation
    void refreshed();        // a pass finished, changed or not

private:
    struct Result {
        Topology topology;
        QJsonArray capabilities;
    };
    void launch();
    void finished();

    Collector collector_;
    Topology topology_;
    QByteArray digest_;
    QJsonArray capabilities_;
    quint64 generation_ = 0;
    QFutureWatcher<Result> watcher_;
    bool running_ = false, pending_ = false, dropCaches_ = false;
    QVector<std::function<void()>> current_, next_;
    QTimer debounce_, poll_;
};

}  // namespace storm
