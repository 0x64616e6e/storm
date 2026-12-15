#pragma once

#include "core/engine.h"
#include "jobs.h"

#include <QLocalServer>
#include <QLocalSocket>
#include <optional>

namespace storm {

struct ServiceOptions {
    QString socketPath;
    QString readGroup;   // group allowed to connect (besides root); empty: owner only
    QString adminGroup;  // group allowed to execute plans (besides root); empty: nobody else
    int planLifetimeSecs = 600;
};

// The privileged side of the protocol. Authorization is decided here from the
// kernel-reported peer credentials, never from anything the client says.
class Service : public QObject {
    Q_OBJECT
public:
    Service(Engine *engine, JobManager *jobs, const ServiceOptions &opts, QObject *parent = nullptr);
    ~Service() override;
    bool listen(QString *error);

private:
    struct Client {
        uint uid = 0;
        QString user;
        bool canMutate = false;
        bool propertiesPending = false;
        QByteArray buffer;
    };
    void accept();
    void read(QLocalSocket *s);
    std::optional<QJsonObject> handle(QLocalSocket *s, Client &c, const QJsonValue &requestId,
                                      const QString &method, const QJsonObject &params, QJsonObject *error);
    void broadcast(const QString &event, const QJsonObject &data);
    bool mayMutate(uint uid) const;

    Engine *engine_;
    JobManager *jobs_;
    ServiceOptions opts_;
    QLocalServer server_;
    QHash<QLocalSocket *, Client> clients_;
    QHash<QString, Plan> plans_;
    long adminGid_ = -1;
};

}  // namespace storm
