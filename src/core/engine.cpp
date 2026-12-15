#include "engine.h"

#include "build.h"
#include "capabilities.h"
#include "runner.h"
#include "watcher.h"

#include <QJsonObject>
#include <QtConcurrent>

namespace storm {

static Engine::PropertyResult queryProperties(const Topology &topology, const QString &dataset)
{
    Engine::PropertyResult result;
    if (!topology.contains("dataset:" + dataset) && !topology.contains("snapshot:" + dataset)) {
        result.error = QStringLiteral("unknown dataset %1").arg(dataset);
        return result;
    }
    const RunResult r = runCommand({"zfs", "get", "-Hp", "-o", "property,value,source", "all", dataset});
    if (!r.ok()) {
        result.error = QString::fromUtf8(r.err).simplified();
        return result;
    }
    for (const QString &line : QString::fromUtf8(r.out).split('\n', Qt::SkipEmptyParts)) {
        const QStringList f = line.split('\t');
        if (f.size() >= 3)
            result.properties.append(QJsonObject{{"property", f[0]}, {"value", f[1]}, {"source", f[2]}});
    }
    return result;
}

Engine::Engine(QObject *parent, PropertyQuery propertyQuery) : QObject(parent), propertyQuery_(std::move(propertyQuery))
{
    if (!propertyQuery_)
        propertyQuery_ = queryProperties;
    connect(&watcher_, &QFutureWatcher<Result>::finished, this, &Engine::finished);
    connect(&propertyWatcher_, &QFutureWatcher<PropertyResult>::finished, this, &Engine::propertiesFinished);
    debounce_.setSingleShot(true);
    debounce_.setInterval(500);
    connect(&debounce_, &QTimer::timeout, this, [this] { refresh(); });
    poll_.setInterval(30000);
    connect(&poll_, &QTimer::timeout, this, [this] { refresh(); });
}

Engine::~Engine()
{
    disconnect(&propertyWatcher_, nullptr, this, nullptr);
    propertyWatcher_.waitForFinished();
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

void Engine::datasetProperties(const QString &dataset, PropertyCallback done)
{
    propertyRequests_.push_back({dataset, std::move(done)});
    launchProperties();
}

void Engine::launchProperties()
{
    if (propertiesRunning_ || propertyRequests_.isEmpty())
        return;
    propertiesRunning_ = true;
    const Topology topology = topology_;
    const QString dataset = propertyRequests_.constFirst().dataset;
    propertyWatcher_.setFuture(QtConcurrent::run(
        [query = propertyQuery_, topology, dataset] { return query(topology, dataset); }));
}

void Engine::propertiesFinished()
{
    const PropertyResult result = propertyWatcher_.result();
    const PropertyRequest request = propertyRequests_.takeFirst();
    propertiesRunning_ = false;
    request.done(result);
    launchProperties();
}

}  // namespace storm
