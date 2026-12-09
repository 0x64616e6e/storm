#include "engine.h"

#include "build.h"
#include "capabilities.h"
#include "runner.h"
#include "watcher.h"

#include <QJsonObject>
#include <QtConcurrent>

namespace storm {

Engine::Engine(QObject *parent) : QObject(parent)
{
    connect(&watcher_, &QFutureWatcher<Result>::finished, this, &Engine::finished);
    debounce_.setSingleShot(true);
    debounce_.setInterval(500);
    connect(&debounce_, &QTimer::timeout, this, [this] { refresh(); });
    poll_.setInterval(30000);
    connect(&poll_, &QTimer::timeout, this, [this] { refresh(); });
}

Engine::~Engine()
{
    watcher_.waitForFinished();
}

void Engine::start(bool watchSystem)
{
    if (watchSystem) {
        auto *w = new SystemWatcher(this);
        connect(w, &SystemWatcher::changed, &debounce_, qOverload<>(&QTimer::start));
        poll_.start();
    }
    refresh();
}

void Engine::refresh(bool dropCaches)
{
    dropCaches_ = dropCaches_ || dropCaches;
    if (running_) {
        pending_ = true;
        return;
    }
    launch();
}

void Engine::refreshThen(std::function<void()> done)
{
    if (running_) {
        next_.push_back(std::move(done));
        pending_ = true;
    } else {
        current_.push_back(std::move(done));
        launch();
    }
}

void Engine::launch()
{
    running_ = true;
    pending_ = false;
    const bool drop = dropCaches_;
    dropCaches_ = false;
    Collector *c = &collector_;
    watcher_.setFuture(QtConcurrent::run([c, drop]() -> Result {
        if (drop)
            c->dropCaches();
        return {buildTopology(c->collect()), detectCapabilities()};
    }));
}

void Engine::finished()
{
    Result r = watcher_.result();
    running_ = false;
    const QByteArray d = r.topology.digest();
    const bool changed = d != digest_ || r.capabilities != capabilities_ || generation_ == 0;
    if (changed) {
        topology_ = std::move(r.topology);
        capabilities_ = r.capabilities;
        digest_ = d;
        ++generation_;
    }
    const auto callbacks = std::move(current_);
    current_ = std::move(next_);
    next_.clear();
    if (changed)
        emit topologyChanged();
    emit refreshed();
    for (const auto &cb : callbacks)
        cb();
    if ((pending_ || !current_.isEmpty()) && !running_)
        launch();
}

QJsonArray Engine::datasetProperties(const QString &dataset, QString *error) const
{
    QJsonArray out;
    if (!topology_.contains("dataset:" + dataset) && !topology_.contains("snapshot:" + dataset)) {
        if (error)
            *error = QStringLiteral("unknown dataset %1").arg(dataset);
        return out;
    }
    const RunResult r = runCommand({"zfs", "get", "-Hp", "-o", "property,value,source", "all", dataset});
    if (!r.ok()) {
        if (error)
            *error = QString::fromUtf8(r.err).simplified();
        return out;
    }
    for (const QString &line : QString::fromUtf8(r.out).split('\n', Qt::SkipEmptyParts)) {
        const QStringList f = line.split('\t');
        if (f.size() >= 3)
            out.append(QJsonObject{{"property", f[0]}, {"value", f[1]}, {"source", f[2]}});
    }
    return out;
}

}  // namespace storm
