#include "backend.h"

#include "core/holders.h"
#include "core/protocol.h"

#include <QFileInfo>
#include <QJsonDocument>
#include <QUuid>

using namespace storm;

// ---- RemoteBackend ---------------------------------------------------------

RemoteBackend::RemoteBackend(const QString &socketPath, QObject *parent) : Backend(parent), path_(socketPath)
{
    connect(&socket_, &QLocalSocket::readyRead, this, &RemoteBackend::readLines);
    connect(&socket_, &QLocalSocket::disconnected, this, [this] {
        lost_ = true;
        emit statusChanged();
        emit failed("The connection to stormd was lost. The view is no longer live; restart STORM once the service is back.");
    });
}

bool RemoteBackend::connectNow(int timeoutMs, QString *error)
{
    socket_.connectToServer(path_);
    if (!socket_.waitForConnected(timeoutMs)) {
        *error = socket_.errorString();
        return false;
    }
    send("hello");
    return true;
}

QString RemoteBackend::description() const
{
    if (lost_)
        return "Disconnected from stormd";
    QString s = QStringLiteral("stormd at %1").arg(path_);
    if (!hello_.isEmpty()) {
        s += QStringLiteral(" · user %1").arg(hello_["user"].toString());
        if (!hello_["daemonPrivileged"].toBool())
            s += " · service is NOT running as root";
    }
    return s;
}

QString RemoteBackend::cannotExecuteReason() const
{
    if (lost_)
        return "Not connected to stormd.";
    if (!hello_["canMutate"].toBool())
        return QStringLiteral("User %1 is not authorised to change storage. Ask an administrator to add you to "
                              "stormd's admin group.").arg(hello_["user"].toString());
    return {};
}

void RemoteBackend::send(const QString &method, const QJsonObject &params)
{
    const int id = nextId_++;
    pending_.insert(id, method);
    socket_.write(QJsonDocument(QJsonObject{{"v", kProtocolVersion}, {"id", id}, {"method", method}, {"params", params}})
                      .toJson(QJsonDocument::Compact) + '\n');
}

void RemoteBackend::readLines()
{
    buffer_ += socket_.readAll();
    for (int nl; (nl = buffer_.indexOf('\n')) >= 0;) {
        const QJsonObject msg = QJsonDocument::fromJson(buffer_.left(nl)).object();
        buffer_.remove(0, nl + 1);
        handle(msg);
    }
}

void RemoteBackend::handle(const QJsonObject &msg)
{
    if (msg.contains("event")) {
        const QString e = msg["event"].toString();
        if (e == "topology.changed") {
            send("topology.get");
            send("capabilities.get");
        } else if (e == "jobs.changed") {
            send("jobs.list");
        }
        return;
    }
    const QString method = pending_.take(msg["id"].toInt());
    if (msg.contains("error")) {
        const QJsonObject err = msg["error"].toObject();
        if (err["code"].toString() == "starting")
            return;  // a topology.changed event follows the first discovery pass
        emit failed(err["message"].toString());
        return;
    }
    const QJsonObject r = msg["result"].toObject();
    if (method == "hello") {
        hello_ = r;
        emit statusChanged();
        send("topology.get");
        send("capabilities.get");
        send("jobs.list");
    } else if (method == "topology.get") {
        topology_ = Topology::fromJson(r["topology"].toObject());
        emit topologyChanged();
    } else if (method == "capabilities.get") {
        capabilities_ = r["capabilities"].toArray();
        emit topologyChanged();
    } else if (method == "jobs.list") {
        jobs_ = r["jobs"].toArray();
        emit jobsChanged();
    } else if (method == "plan.create") {
        emit planReady(Plan::fromJson(r["plan"].toObject()));
    } else if (method == "plan.execute") {
        emit jobSubmitted(r["job"].toString());
    } else if (method == "audit.list") {
        emit historyReady(r["records"].toArray());
    } else if (method == "zfs.properties") {
        emit propertiesReady(r["dataset"].toString(), r["properties"].toArray());
    }
}

void RemoteBackend::refresh()
{
    send("topology.get");
    send("jobs.list");
}

void RemoteBackend::requestPlan(const QString &op, const QString &target, const QJsonObject &params)
{
    send("plan.create", {{"op", op}, {"target", target}, {"params", params}});
}

void RemoteBackend::execute(const QString &planId, const QString &confirmation, const QJsonObject &secrets)
{
    send("plan.execute", {{"plan", planId}, {"confirm", confirmation}, {"secrets", secrets}});
}

void RemoteBackend::requestProperties(const QString &dataset)
{
    send("zfs.properties", {{"dataset", dataset}});
}

// ---- LocalBackend ----------------------------------------------------------

LocalBackend::LocalBackend(QObject *parent) : Backend(parent)
{
    connect(&engine_, &Engine::topologyChanged, this, [this] {
        topology_ = engine_.topology();
        capabilities_ = engine_.capabilities();
        emit topologyChanged();
    });
    engine_.start();
}

QString LocalBackend::description() const
{
    return "Read-only local view — stormd is not running";
}

QString LocalBackend::cannotExecuteReason() const
{
    return "STORM is running without the stormd service, so plans can be reviewed but not executed. "
           "Start stormd (as root) and reopen STORM.";
}

void LocalBackend::refresh()
{
    engine_.refresh(true);
}

void LocalBackend::requestPlan(const QString &op, const QString &target, const QJsonObject &params)
{
    PlanContext ctx;
    ctx.capabilities = engine_.capabilities();
    useSystemChecks(ctx);
    Plan p = makePlan(engine_.topology(), op, target, params, ctx);
    p.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    p.created = QDateTime::currentDateTimeUtc();
    emit planReady(p);
}

void LocalBackend::execute(const QString &, const QString &, const QJsonObject &)
{
    emit failed(cannotExecuteReason());
}

void LocalBackend::requestProperties(const QString &dataset)
{
    engine_.datasetProperties(dataset, [this, dataset](const Engine::PropertyResult &result) {
        if (!result.error.isEmpty())
            emit failed(result.error);
        else
            emit propertiesReady(dataset, result.properties);
    });
}

void RemoteBackend::cancelJob(const QString &jobId)
{
    if (!jobId.isEmpty())
        send("jobs.cancel", {{"job", jobId}});
}

void RemoteBackend::requestHistory()
{
    if (cannotExecuteReason().isEmpty())  // the journal holds commands and their output: administrators only
        send("audit.list", {{"limit", 300}});
}
