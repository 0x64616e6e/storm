#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QProcessEnvironment>
#include <QStringList>

namespace storm {

struct RunResult {
    bool started = false;
    bool timedOut = false;
    int exitCode = -1;
    QByteArray out, err;
    bool ok() const { return started && !timedOut && exitCode == 0; }
};

// Absolute path of a system tool, searched in fixed directories only (never
// the caller's PATH). Empty when not installed.
QString resolveTool(const QString &name);
QProcessEnvironment cleanEnvironment();

// Runs argv directly (no shell) and waits for it.
RunResult runCommand(const QStringList &argv, int timeoutMs = 15000);

}  // namespace storm
