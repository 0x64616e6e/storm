#include "mainwindow.h"

#include "core/protocol.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QTabWidget>
#include <QTimer>

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("storm");
    app.setApplicationVersion("0.1.0");

    QCommandLineParser cli;
    cli.setApplicationDescription("STORM — FreeBSD storage manager");
    cli.addHelpOption();
    cli.addVersionOption();
    const QString envSocket = qEnvironmentVariable("STORM_SOCKET", storm::defaultSocketPath());
    cli.addOptions({
        {"socket", "stormd socket to connect to.", "path", envSocket},
        {"local", "Do not connect to stormd; show a read-only local view."},
        // Development aids: render one view to an image and exit.
        {"select", "Node id to select at startup.", "id"},
        {"tab", "Detail tab to show at startup (0-4).", "n"},
        {"panel", "Bottom panel tab to show at startup (0-3).", "n"},
        {"screenshot", "Save the window to this image file and exit.", "file"},
    });
    cli.process(app);

    Backend *backend = nullptr;
    if (!cli.isSet("local")) {
        auto *remote = new RemoteBackend(cli.value("socket"), &app);
        QString error;
        if (remote->connectNow(1500, &error))
            backend = remote;
        else
            delete remote;
    }
    if (!backend)
        backend = new LocalBackend(&app);

    MainWindow w(backend);
    w.show();

    if (cli.isSet("select") || cli.isSet("screenshot")) {
        auto *once = new QObject(&app);
        QObject::connect(backend, &Backend::topologyChanged, once, [&, once] {
            once->deleteLater();
            QTimer::singleShot(200, &w, [&] {
                if (cli.isSet("select"))
                    w.select(cli.value("select"));
                if (cli.isSet("tab"))
                    if (auto *tabs = w.findChild<QTabWidget *>("details"))
                        tabs->setCurrentIndex(cli.value("tab").toInt());
                if (cli.isSet("panel"))
                    if (auto *panel = w.findChild<QTabWidget *>("panel"))
                        panel->setCurrentIndex(cli.value("panel").toInt());
                if (cli.isSet("screenshot"))
                    QTimer::singleShot(600, &w, [&] {
                        w.grab().save(cli.value("screenshot"));
                        app.quit();
                    });
            });
        });
    }
    return app.exec();
}
