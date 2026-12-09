#include "runner.h"

#include <QFileInfo>
#include <QProcess>

namespace storm {

static const QStringList kToolDirs{"/sbin", "/bin", "/usr/sbin", "/usr/bin",
                                   "/usr/local/sbin", "/usr/local/bin"};

QString resolveTool(const QString &name)
{
    if (name.startsWith('/'))
        return QFileInfo(name).isExecutable() ? name : QString();
    if (name.isEmpty() || name.contains('/'))
        return {};
    for (const QString &d : kToolDirs) {
        const QFileInfo fi(d + '/' + name);
        if (fi.isFile() && fi.isExecutable())
            return fi.absoluteFilePath();
    }
    return {};
}

QProcessEnvironment cleanEnvironment()
{
    QProcessEnvironment env;
    env.insert("PATH", kToolDirs.join(':'));
    env.insert("LC_ALL", "C");
    return env;
}

RunResult runCommand(const QStringList &argv, int timeoutMs)
{
    RunResult r;
    const QString prog = argv.isEmpty() ? QString() : resolveTool(argv.first());
    if (prog.isEmpty()) {
        r.err = "tool not found: " + argv.value(0).toUtf8();
        return r;
    }
    QProcess p;
    p.setProcessEnvironment(cleanEnvironment());
    p.setStandardInputFile(QProcess::nullDevice());
    p.start(prog, argv.mid(1));
    if (!p.waitForStarted(5000)) {
        r.err = p.errorString().toUtf8();
        return r;
    }
    r.started = true;
    if (!p.waitForFinished(timeoutMs)) {
        r.timedOut = true;
        p.kill();
        p.waitForFinished(2000);
    }
    r.out = p.readAllStandardOutput();
    r.err = p.readAllStandardError();
    if (!r.timedOut && p.exitStatus() == QProcess::NormalExit)
        r.exitCode = p.exitCode();
    return r;
}

}  // namespace storm
