#include "service.h"

#include "core/holders.h"
#include "core/protocol.h"

#include <QFileInfo>
#include <QJsonDocument>
#include <QPointer>
#include <QUuid>

#include <sys/types.h>
#include <sys/socket.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>

namespace storm {

Service::Service(Engine *engine, JobManager *jobs, const ServiceOptions &opts, QObject *parent)
    : QObject(parent), engine_(engine), jobs_(jobs), opts_(opts)
{
    connect(&server_, &QLocalServer::newConnection, this, &Service::accept);
    connect(engine_, &Engine::topologyChanged, this, [this] {
        broadcast("topology.changed", {{"generation", static_cast<qint64>(engine_->generation())}});
    });
    connect(jobs_, &JobManager::changed, this, [this] { broadcast("jobs.changed", {}); });
}

Service::~Service()
{
    for (QLocalSocket *s : clients_.keys())
        disconnect(s, nullptr, this, nullptr);
}

bool Service::listen(QString *error)
{
    if (!opts_.adminGroup.isEmpty()) {
        const struct group *g = getgrnam(opts_.adminGroup.toLocal8Bit().constData());
        if (!g) {
            *error = QStringLiteral("unknown admin group '%1'").arg(opts_.adminGroup);
            return false;
        }
        adminGid_ = static_cast<long>(g->gr_gid);
    }
    long readGid = -1;
    if (!opts_.readGroup.isEmpty()) {
        const struct group *g = getgrnam(opts_.readGroup.toLocal8Bit().constData());
        if (!g) {
            *error = QStringLiteral("unknown read group '%1'").arg(opts_.readGroup);
            return false;
        }
        readGid = static_cast<long>(g->gr_gid);
    }
    // A leftover socket from a dead daemon is removed; a live one is not stolen.
    QLocalSocket probe;
    probe.connectToServer(opts_.socketPath);
    if (probe.waitForConnected(500)) {
        *error = QStringLiteral("another stormd is already listening on %1").arg(opts_.socketPath);
        return false;
    }
    QLocalServer::removeServer(opts_.socketPath);
    server_.setSocketOptions(QLocalServer::UserAccessOption);
    if (!server_.listen(opts_.socketPath)) {
        *error = QStringLiteral("cannot listen on %1: %2").arg(opts_.socketPath, server_.errorString());
        return false;
    }
    if (readGid >= 0) {
        const QByteArray path = opts_.socketPath.toLocal8Bit();
        if (chown(path.constData(), static_cast<uid_t>(-1), static_cast<gid_t>(readGid)) != 0
            || chmod(path.constData(), 0660) != 0) {
            *error = QStringLiteral("cannot give group '%1' access to %2").arg(opts_.readGroup, opts_.socketPath);
            return false;
        }
    }
    return true;
}

bool Service::mayMutate(uint uid) const
{
    if (uid == 0 || uid == geteuid())
        return true;
    if (adminGid_ < 0)
        return false;
    const struct passwd *pw = getpwuid(uid);
    if (!pw)
        return false;
    gid_t groups[NGROUPS_MAX + 1];
    int n = NGROUPS_MAX + 1;
    getgrouplist(pw->pw_name, pw->pw_gid, groups, &n);
    for (int i = 0; i < n; ++i)
        if (static_cast<long>(groups[i]) == adminGid_)
            return true;
    return false;
}

void Service::accept()
{
    while (QLocalSocket *s = server_.nextPendingConnection()) {
        uid_t uid = 0;
        gid_t gid = 0;
        if (getpeereid(static_cast<int>(s->socketDescriptor()), &uid, &gid) != 0) {
            s->abort();
            s->deleteLater();
            continue;
        }
        Client c;
        c.uid = uid;
        const struct passwd *pw = getpwuid(uid);
        c.user = pw ? QString::fromLocal8Bit(pw->pw_name) : QString::number(uid);
        c.canMutate = mayMutate(uid);
        clients_.insert(s, c);
        connect(s, &QLocalSocket::readyRead, this, [this, s] { read(s); });
        connect(s, &QLocalSocket::disconnected, this, [this, s] {
            clients_.remove(s);
            s->deleteLater();
        });
    }
}

void Service::read(QLocalSocket *s)
{
    auto it = clients_.find(s);
    if (it == clients_.end())
        return;
    it->buffer += s->readAll();
    for (;;) {
        const int nl = it->buffer.indexOf('\n');
        if (nl < 0) {
            if (it->buffer.size() > kMaxRequestBytes)
                s->abort();
            return;
        }
        if (nl > kMaxRequestBytes) {
            s->abort();
            return;
        }
        const QByteArray line = it->buffer.left(nl);
        it->buffer.remove(0, nl + 1);
        QJsonParseError parseError;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
        const QJsonObject req = doc.object();
        QJsonObject reply{{"v", kProtocolVersion}, {"id", req.value("id")}};
        QJsonObject error;
        if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
            error = {{"code", "protocol"}, {"message", "request is not a valid JSON object"}};
        } else if (req.value("v").toInt() != kProtocolVersion) {
            error = {{"code", "protocol"}, {"message", QStringLiteral("unsupported protocol version; this stormd speaks v%1").arg(kProtocolVersion)}};
        } else {
            const std::optional<QJsonObject> result = handle(s, *it, req.value("id"), req.value("method").toString(),
                                                              req.value("params").toObject(), &error);
            if (!result) {
                it = clients_.find(s);
                if (it == clients_.end())
                    return;
                continue;
            }
            if (error.isEmpty())
                reply.insert("result", *result);
        }
        if (!error.isEmpty())
            reply.insert("error", error);
        s->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
        it = clients_.find(s);  // handle() may have run nested events
        if (it == clients_.end())
            return;
    }
}

void Service::broadcast(const QString &event, const QJsonObject &data)
{
    const QByteArray line = QJsonDocument(QJsonObject{{"v", kProtocolVersion}, {"event", event}, {"data", data}})
                                .toJson(QJsonDocument::Compact) + '\n';
    for (auto it = clients_.begin(); it != clients_.end(); ++it)
        it.key()->write(line);
}

std::optional<QJsonObject> Service::handle(QLocalSocket *s, Client &c, const QJsonValue &requestId,
                                           const QString &method, const QJsonObject &params, QJsonObject *error)
{
    auto fail = [&](const char *code, const QString &message) {
        *error = QJsonObject{{"code", code}, {"message", message}};
        return QJsonObject();
    };
    if (method == "hello")
        return QJsonObject{{"protocol", kProtocolVersion}, {"user", c.user}, {"canMutate", c.canMutate},
                {"daemonPrivileged", geteuid() == 0}, {"ready", engine_->ready()},
                {"generation", static_cast<qint64>(engine_->generation())}};
    if (!engine_->ready())
        return fail("starting", "stormd is still running its first discovery pass");
    if (method == "topology.get")
        return QJsonObject{{"generation", static_cast<qint64>(engine_->generation())}, {"topology", engine_->topology().toJson()}};
    if (method == "capabilities.get")
        return QJsonObject{{"capabilities", engine_->capabilities()}};
    if (method == "jobs.list")
        return QJsonObject{{"jobs", jobs_->toJson()}};
    if (method == "zfs.properties") {
        if (c.propertiesPending)
            return fail("busy", "a ZFS property query is already in progress on this connection");
        c.propertiesPending = true;
        const QString dataset = params.value("dataset").toString();
        QPointer<Service> self(this);
        QPointer<QLocalSocket> socket(s);
        engine_->datasetProperties(dataset, [self, socket, requestId, dataset](const Engine::PropertyResult &result) {
            if (!self || !socket)
                return;
            auto it = self->clients_.find(socket.data());
            if (it == self->clients_.end())
                return;
            it->propertiesPending = false;
            QJsonObject reply{{"v", kProtocolVersion}, {"id", requestId}};
            if (result.error.isEmpty()) {
                reply.insert("result", QJsonObject{{"dataset", dataset}, {"properties", result.properties}});
            } else {
                reply.insert("error", QJsonObject{{"code", "failed"}, {"message", result.error}});
            }
            socket->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
        });
        return std::nullopt;
    }
    if (method == "plan.create") {
        PlanContext ctx;
        ctx.capabilities = engine_->capabilities();
        useSystemChecks(ctx);
        Plan p = makePlan(engine_->topology(), params.value("op").toString(), params.value("target").toString(),
                          params.value("params").toObject(), ctx);
        p.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
        p.generation = engine_->generation();
        p.requestedBy = c.user;
        p.created = QDateTime::currentDateTimeUtc();
        if (!c.canMutate)
            p.warnings << QStringLiteral("User %1 is not authorised to execute plans on this system.").arg(c.user);
        const QDateTime cutoff = p.created.addSecs(-opts_.planLifetimeSecs);
        for (auto it = plans_.begin(); it != plans_.end();)
            it = it->created < cutoff ? plans_.erase(it) : std::next(it);
        plans_.insert(p.id, p);
        return QJsonObject{{"plan", p.toJson()}};
    }
    if (method == "audit.list") {
        // The journal records every command and its output; it is for administrators.
        if (!c.canMutate)
            return fail("forbidden", QStringLiteral("user %1 is not authorised to read the audit journal").arg(c.user));
        return QJsonObject{{"records", jobs_->history(qBound(1, params.value("limit").toInt(200), 1000))}};
    }
    if (method == "plan.execute" || method == "jobs.cancel") {
        if (!c.canMutate)
            return fail("forbidden", QStringLiteral("user %1 is not authorised to change storage on this system").arg(c.user));
        if (method == "jobs.cancel") {
            QString err;
            if (!jobs_->cancel(params.value("job").toString(), &err))
                return fail("failed", err);
            return QJsonObject{{"cancelled", true}};
        }
        // Only a plan this daemon produced can run; the client sends an id, not commands.
        const Plan p = plans_.take(params.value("plan").toString());
        if (p.id.isEmpty() || p.created.secsTo(QDateTime::currentDateTimeUtc()) > opts_.planLifetimeSecs)
            return fail("expired", "this plan has expired or was already used; review a new one");
        if (!p.executable())
            return fail("blocked", p.blockers.join(' '));
        if (!p.confirmToken.isEmpty() && params.value("confirm").toString() != p.confirmToken)
            return fail("confirmation", "the confirmation text does not match");
        QString err;
        // Secrets travel with the request to run, are handed to the job, and are kept nowhere else.
        QHash<QString, QString> secrets;
        const QJsonObject given = params.value("secrets").toObject();
        for (auto i = given.begin(); i != given.end(); ++i)
            secrets.insert(i.key(), i.value().toString());
        const QString job = jobs_->submit(p, c.user, c.uid, &err, secrets);
        if (job.isEmpty())
            return fail("failed", err);
        return QJsonObject{{"job", job}};
    }
    return fail("unknown-method", QStringLiteral("unknown method '%1'").arg(method));
}

}  // namespace storm
