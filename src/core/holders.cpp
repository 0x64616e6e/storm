#include "holders.h"

#include "runner.h"

#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>

#include <unistd.h>

namespace storm {

static bool inside(const QString &path, const QString &mountPoint)
{
    return path == mountPoint || mountPoint == "/" || path.startsWith(mountPoint + '/');
}

QStringList parseFstat(const QString &text, const QString &mountPoint)
{
    // USER     CMD          PID   FD MOUNT      INUM MODE         SZ|DV R/W
    // dann     firefox    26886   wd /home/dann     34 drwxr-xr-x      36  r
    static const QRegularExpression row(QStringLiteral("^(\\S+)\\s+(.+?)\\s+(\\d+)\\s+(\\S+)\\s+(/\\S*)\\s+\\d+\\s"));
    struct Use {
        QString user, cmd;
        int files = 0;
        bool cwd = false, writing = false;
    };
    QMap<int, Use> byPid;
    for (const QString &line : text.split('\n')) {
        const auto m = row.match(line);
        if (!m.hasMatch() || m.captured(5) != mountPoint)
            continue;
        Use &u = byPid[m.captured(3).toInt()];
        u.user = m.captured(1);
        u.cmd = m.captured(2);
        const QString fd = m.captured(4);
        if (fd == "wd" || fd == "root" || fd == "jail")
            u.cwd = true;
        else
            ++u.files;
        u.writing = u.writing || line.trimmed().endsWith('w');
    }
    QStringList out;
    for (auto i = byPid.begin(); i != byPid.end(); ++i) {
        QStringList how;
        if (i->cwd) how << "working directory";
        if (i->files) how << QStringLiteral("%1 open file%2%3").arg(i->files).arg(i->files == 1 ? "" : "s", i->writing ? ", writing" : "");
        out << QStringLiteral("%1 (process %2, user %3): %4").arg(i->cmd).arg(i.key()).arg(i->user, how.join(", "));
    }
    return out;
}

QStringList parseMdconfig(const QString &text, const QString &mountPoint)
{
    // md0	vnode	   64M	/data/disk.img
    QStringList out;
    for (const QString &line : text.split('\n', Qt::SkipEmptyParts)) {
        const QStringList f = line.split('\t');
        if (f.size() >= 4 && f[1].trimmed() == "vnode" && inside(f[3].trimmed(), mountPoint))
            out << QStringLiteral("memory disk %1, backed by the file %2").arg(f[0].trimmed(), f[3].trimmed());
    }
    return out;
}

QStringList parseJls(const QString &text, const QString &mountPoint)
{
    // jid=3 name=web path=/jails/web
    static const QRegularExpression row(QStringLiteral("^jid=(\\d+) name=(\\S*) path=(.*)$"));
    QStringList out;
    for (const QString &line : text.split('\n', Qt::SkipEmptyParts)) {
        const auto m = row.match(line.trimmed());
        if (m.hasMatch() && inside(m.captured(3), mountPoint))
            out << QStringLiteral("jail %1 (id %2), rooted at %3").arg(m.captured(2), m.captured(1), m.captured(3));
    }
    return out;
}

QStringList parseExports(const QString &text, const QString &mountPoint)
{
    QStringList out;
    for (const QString &line : text.split('\n', Qt::SkipEmptyParts)) {
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith('#') || !trimmed.startsWith('/'))
            continue;
        // An exports line starts with one or more paths, then options and hosts.
        for (const QString &field : trimmed.split(QRegularExpression(QStringLiteral("\\s+")))) {
            if (!field.startsWith('/'))
                break;
            if (inside(field, mountPoint))
                out << QStringLiteral("NFS export of %1 in /etc/exports").arg(field);
        }
    }
    return out;
}

QStringList mountHolders(const QString &mountPoint)
{
    QStringList out;
    const RunResult fstat = runCommand({"fstat", "-f", mountPoint}, 15000);
    if (fstat.started)
        out << parseFstat(QString::fromUtf8(fstat.out), mountPoint);
    const RunResult md = runCommand({"mdconfig", "-l", "-v"}, 5000);
    if (md.ok())
        out << parseMdconfig(QString::fromUtf8(md.out), mountPoint);
    const RunResult jails = runCommand({"jls", "-n", "jid", "name", "path"}, 5000);
    if (jails.ok())
        out << parseJls(QString::fromUtf8(jails.out), mountPoint);
    QFile exports("/etc/exports");
    if (exports.open(QIODevice::ReadOnly))
        out << parseExports(QString::fromUtf8(exports.readAll()), mountPoint);
    return out;
}

void useSystemChecks(PlanContext &ctx)
{
    ctx.dirExists = [](const QString &path) { return QFileInfo(path).isDir(); };
    ctx.holders = [](const QString &mountPoint) { return mountHolders(mountPoint); };
    ctx.holdersComplete = geteuid() == 0;
    // ZFS can say what a destroy would free without doing it. The specification is one the
    // planner built from names in the topology; it is still passed as a single argument.
    ctx.snapshotReclaim = [](const QString &spec) -> qint64 {
        const RunResult r = runCommand({"zfs", "destroy", "-n", "-v", "-p", spec}, 20000);
        if (!r.ok())
            return -1;
        for (const QString &line : QString::fromUtf8(r.out).split('\n'))
            if (line.startsWith("reclaim\t"))
                return line.section('\t', 1, 1).toLongLong();
        return -1;
    };
}

}  // namespace storm
