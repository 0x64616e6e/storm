#include "service.h"

#include "core/capabilities.h"
#include "core/protocol.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QFileInfo>
#include <QSocketNotifier>

#include <csignal>
#include <sys/socket.h>
#include <unistd.h>

static int g_signalFd[2];

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    app.setApplicationName("stormd");
    app.setApplicationVersion("0.1.0");

    QCommandLineParser cli;
    cli.setApplicationDescription("STORM privileged storage service");
    cli.addHelpOption();
    cli.addVersionOption();
    cli.addOptions({
        {"socket", "Unix socket to listen on.", "path", storm::defaultSocketPath()},
        {"read-group", "Group allowed to connect and read the topology.", "group", "operator"},
        {"admin-group", "Group allowed to execute plans (default: root only).", "group"},
        {"journal", "Audit journal file.", "path", storm::defaultJournalPath()},
    });
    cli.process(app);

    const bool root = geteuid() == 0;
    if (!root)
        qWarning("stormd: not running as root — discovery is limited and commands will fail with permission errors");

    storm::Engine engine;
    storm::Journal journal(cli.value("journal"));
    storm::JobManager jobs(
        [&engine](std::function<void(const storm::Topology &)> cb) {
            engine.refreshThen([&engine, cb] { cb(engine.topology()); });
        },
        [&engine](const storm::Plan &p, const storm::Topology &t) {
            storm::PlanContext ctx;
            ctx.capabilities = engine.capabilities();
            ctx.dirExists = [](const QString &d) { return QFileInfo(d).isDir(); };
            return storm::validatePlan(p, t, ctx);
        },
        &journal);
    // Whatever a job did, look again, including signatures and health.
    QObject::connect(&jobs, &storm::JobManager::jobFinished, &engine, [&engine] { engine.refresh(true); });

    storm::ServiceOptions opts;
    opts.socketPath = cli.value("socket");
    opts.readGroup = root ? cli.value("read-group") : QString();
    opts.adminGroup = cli.value("admin-group");
    storm::Service service(&engine, &jobs, opts);
    QString error;
    if (!service.listen(&error)) {
        qCritical("stormd: %s", qPrintable(error));
        return 1;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, g_signalFd) == 0) {
        auto *n = new QSocketNotifier(g_signalFd[1], QSocketNotifier::Read, &app);
        QObject::connect(n, &QSocketNotifier::activated, &app, &QCoreApplication::quit);
        for (int sig : {SIGTERM, SIGINT})
            std::signal(sig, [](int) {
                const char c = 1;
                (void)!::write(g_signalFd[0], &c, 1);
            });
    }

    engine.setBackupDir(journal.backupDir());
    engine.start();
    qInfo("stormd: listening on %s, journal %s", qPrintable(opts.socketPath), qPrintable(journal.path()));
    return app.exec();
}
