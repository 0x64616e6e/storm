#pragma once

#include "core/engine.h"
#include "core/plan.h"

#include <QLocalSocket>

// Where the GUI gets its data and sends its requests. The GUI itself never
// runs storage commands.
class Backend : public QObject {
    Q_OBJECT
public:
    using QObject::QObject;

    const storm::Topology &topology() const { return topology_; }
    const QJsonArray &capabilities() const { return capabilities_; }
    const QJsonArray &jobs() const { return jobs_; }
    virtual QString description() const = 0;
    virtual QString cannotExecuteReason() const = 0;  // empty when plans can be executed

    virtual void refresh() = 0;
    virtual void requestPlan(const QString &op, const QString &target, const QJsonObject &params) = 0;
    virtual void execute(const QString &planId, const QString &confirmation, const QJsonObject &secrets = {}) = 0;
    virtual void requestProperties(const QString &dataset) = 0;
    virtual void cancelJob(const QString &jobId) { Q_UNUSED(jobId); }
    virtual void requestHistory() {}  // finished jobs from the audit journal; admins only

signals:
    void topologyChanged();
    void jobsChanged();
    void statusChanged();
    void planReady(const storm::Plan &plan);
    void propertiesReady(const QString &dataset, const QJsonArray &properties);
    void historyReady(const QJsonArray &records);
    void jobSubmitted(const QString &jobId);
    void failed(const QString &message);

protected:
    storm::Topology topology_;
    QJsonArray capabilities_, jobs_;
};

// Talks to stormd.
class RemoteBackend : public Backend {
    Q_OBJECT
public:
    explicit RemoteBackend(const QString &socketPath, QObject *parent = nullptr);
    bool connectNow(int timeoutMs, QString *error);

    QString description() const override;
    QString cannotExecuteReason() const override;
    void refresh() override;
    void cancelJob(const QString &jobId) override;
    void requestHistory() override;
    void requestPlan(const QString &op, const QString &target, const QJsonObject &params) override;
    void execute(const QString &planId, const QString &confirmation, const QJsonObject &secrets = {}) override;
    void requestProperties(const QString &dataset) override;

private:
    void send(const QString &method, const QJsonObject &params = {});
    void readLines();
    void handle(const QJsonObject &msg);

    QString path_;
    QLocalSocket socket_;
    QByteArray buffer_;
    QHash<int, QString> pending_;
    int nextId_ = 1;
    QJsonObject hello_;
    bool lost_ = false;
};

// In-process, read-only discovery for when stormd is not running. Plans can be
// previewed but never executed.
class LocalBackend : public Backend {
    Q_OBJECT
public:
    explicit LocalBackend(QObject *parent = nullptr);

    QString description() const override;
    QString cannotExecuteReason() const override;
    void refresh() override;
    void requestPlan(const QString &op, const QString &target, const QJsonObject &params) override;
    void execute(const QString &planId, const QString &confirmation, const QJsonObject &secrets = {}) override;
    void requestProperties(const QString &dataset) override;

private:
    storm::Engine engine_;
};
