#include "jobs.h"

#include "core/fstab.h"
#include "core/runner.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUuid>

namespace storm {

static const int kMaxCapture = 256 * 1024;
static const int kMaxJobs = 200;

static QString stamp(const QDateTime &t) { return t.isValid() ? t.toString(Qt::ISODateWithMs) : QString(); }

QString Journal::backupDir() const
{
    return QFileInfo(path_).absolutePath() + "/backups";
}

bool Journal::write(QJsonObject record, QString *error)
{
    record.insert("ts", stamp(QDateTime::currentDateTimeUtc()));
    QDir().mkpath(QFileInfo(path_).absolutePath());
    QFile f(path_);
    const bool existed = f.exists();
    if (!f.open(QIODevice::WriteOnly | QIODevice::Append)) {
        if (error)
            *error = QStringLiteral("cannot write audit journal %1: %2").arg(path_, f.errorString());
        return false;
    }
    if (!existed)
        f.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    const QByteArray line = QJsonDocument(record).toJson(QJsonDocument::Compact) + '\n';
    if (f.write(line) != line.size() || !f.flush()) {
        if (error)
            *error = QStringLiteral("cannot write audit journal %1: %2").arg(path_, f.errorString());
        return false;
    }
    return true;
}

QJsonArray Journal::history(int limit) const
{
    QJsonArray out;
    QFile f(path_);
    if (!f.open(QIODevice::ReadOnly))
        return out;
    // Only the tail matters; a journal can grow large.
    const qint64 window = 8 * 1024 * 1024;
    if (f.size() > window) {
        f.seek(f.size() - window);
        f.readLine();  // skip the partial first line
    }
    QVector<QJsonObject> finished;
    while (!f.atEnd()) {
        const QJsonObject rec = QJsonDocument::fromJson(f.readLine()).object();
        if (rec.value("event").toString() == "job.finished")
            finished << rec;
    }
    for (int i = qMax(0, finished.size() - limit); i < finished.size(); ++i)
        out.append(finished[i]);
    return out;
}

QJsonObject Job::toJson() const
{
    QJsonArray ss;
    for (const StepRecord &s : steps)
        ss.append(QJsonObject{{"description", s.description}, {"argv", QJsonArray::fromStringList(s.argv)},
                              {"ran", s.ran}, {"exitCode", s.exitCode}, {"stdout", s.out}, {"stderr", s.err},
                              {"error", s.error}, {"savedTo", s.savedTo}, {"edit", s.edit}, {"started", stamp(s.started)}, {"finished", stamp(s.finished)}});
    return {{"id", id}, {"state", state}, {"op", plan.op}, {"target", plan.target}, {"title", plan.title},
            {"params", plan.params}, {"user", user}, {"uid", static_cast<qint64>(uid)}, {"error", error},
            {"queued", stamp(queued)}, {"started", stamp(started)}, {"finished", stamp(finished)}, {"steps", ss}};
}

JobManager::JobManager(FreshTopology fresh, Validator validate, Journal *journal, QObject *parent)
    : QObject(parent), fresh_(std::move(fresh)), validate_(std::move(validate)), journal_(journal)
{
}

Job *JobManager::find(const QString &id)
{
    for (Job &j : jobs_)
        if (j.id == id)
            return &j;
    return nullptr;
}

const Job *JobManager::job(const QString &id) const
{
    return const_cast<JobManager *>(this)->find(id);
}

QJsonArray JobManager::toJson() const
{
    QJsonArray a;
    for (const Job &j : jobs_)
        a.append(j.toJson());
    return a;
}

QString JobManager::submit(const Plan &plan, const QString &user, uint uid, QString *error, const QHash<QString, QString> &secrets)
{
    if (!plan.executable()) {
        *error = "the plan is not executable";
        return {};
    }
    Job j;
    j.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    j.state = "queued";
    j.plan = plan;
    j.user = user;
    j.uid = uid;
    j.queued = QDateTime::currentDateTimeUtc();
    for (const Step &s : plan.steps) {
        StepRecord r;
        r.description = s.description;
        r.argv = s.argv;
        r.capture = s.capture;
        r.edit = s.edit;
        r.stdinBackup = s.stdinBackup;
        r.okExits = s.okExits;
        r.stdinSecret = s.stdinSecret;
        j.steps << r;
    }
    // Everything the plan says it needs must have been supplied; nothing else is kept.
    for (const SecretPrompt &s : plan.secrets) {
        const QString value = secrets.value(s.name);
        if (value.isEmpty() || value.contains('\n')) {
            *error = QStringLiteral("the %1 this plan needs was not supplied").arg(s.name);
            return {};
        }
        j.secrets.insert(s.name, value.toUtf8());
    }
    // No audit trail, no execution.
    QJsonObject rec = j.toJson();
    rec.insert("event", "job.submitted");
    rec.insert("planId", plan.id);
    if (!journal_->write(rec, error))
        return {};

    for (int i = 0; i < jobs_.size() && jobs_.size() >= kMaxJobs; ++i)
        if (jobs_[i].done())
            jobs_.remove(i--);
    jobs_ << j;
    emit changed();
    pump();
    return j.id;
}

void JobManager::pump()
{
    QStringList held;
    for (const Job &j : jobs_)
        if (j.active())
            held << j.plan.locks;
    QStringList startable;
    for (const Job &j : jobs_) {
        if (j.state != "queued")
            continue;
        bool conflict = false;
        for (const QString &l : j.plan.locks)
            conflict = conflict || held.contains(l);
        held << j.plan.locks;  // also keeps later conflicting jobs behind this one
        if (!conflict)
            startable << j.id;
    }
    for (const QString &id : startable)
        begin(id);
}

void JobManager::begin(const QString &id)
{
    Job *j = find(id);
    j->state = "validating";
    j->started = QDateTime::currentDateTimeUtc();
    emit changed();
    fresh_([this, id](const Topology &t) {
        Job *job = find(id);
        if (!job || job->state != "validating")
            return;
        if (job->cancelRequested) {
            finish(*job, "cancelled");
            return;
        }
        const QString why = validate_(job->plan, t);
        if (!why.isEmpty()) {
            finish(*job, "refused", why);
            return;
        }
        job->state = "running";
        emit changed();
        runStep(id, 0);
    });
}

void JobManager::runStep(const QString &id, int index)
{
    Job *j = find(id);
    if (index >= j->steps.size()) {
        finish(*j, "succeeded");
        return;
    }
    StepRecord &rec = j->steps[index];
    rec.started = QDateTime::currentDateTimeUtc();
    if (!rec.edit.isEmpty()) {
        QString why;
        const bool ok = applyFstabEdit(*j, rec, &why);
        rec.ran = true;
        rec.exitCode = ok ? 0 : 1;
        rec.finished = QDateTime::currentDateTimeUtc();
        if (!ok) {
            rec.error = why;
            finish(*j, "failed", QStringLiteral("%1: %2. /etc/fstab was not changed.").arg(rec.description, why));
        } else if (j->cancelRequested) {
            finish(*j, "cancelled", "Cancelled after: " + rec.description);
        } else {
            runStep(id, index + 1);
        }
        return;
    }
    const QString prog = rec.argv.isEmpty() ? QString() : resolveTool(rec.argv.first());
    if (prog.isEmpty()) {
        rec.error = QStringLiteral("tool not found: %1").arg(rec.argv.value(0));
        rec.finished = rec.started;
        finish(*j, "failed", rec.error);
        return;
    }
    // Input comes from /dev/null, or from one of our own backup files named
    // by the plan. The name is a bare file name; it cannot point elsewhere.
    QString input = QProcess::nullDevice();
    if (!rec.stdinBackup.isEmpty()) {
        input = journal_->backupDir() + '/' + rec.stdinBackup;
        if (rec.stdinBackup.contains('/') || rec.stdinBackup.startsWith('.') || !QFileInfo(input).isFile()) {
            rec.error = QStringLiteral("saved file %1 is not available").arg(rec.stdinBackup);
            rec.finished = rec.started;
            finish(*j, "failed", QStringLiteral("%1: %2. Nothing has been changed by this step.").arg(rec.description, rec.error));
            return;
        }
    }
    // Some tools write or read a saved file themselves (binary data that cannot go through
    // a pipe as text). They get a path of ours in place of a marker.
    QString outFile;
    if (rec.argv.contains(kSaveMarker) || rec.argv.contains(kSavedMarker)) {
        QString why;
        if (rec.argv.contains(kSaveMarker)) {
            static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9._-]"));
            QString label = rec.capture;
            label.replace(unsafe, "_");
            const QString dir = journal_->backupDir();
            outFile = QStringLiteral("%1/%2-%3-%4").arg(dir, QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss"), j->id.left(8), label);
            if (rec.capture.isEmpty() || label.startsWith('.'))
                why = "the step does not say what to call the saved file";
            else if (!QDir().mkpath(dir) || QFileInfo::exists(outFile))
                why = QStringLiteral("cannot create %1").arg(outFile);
        }
        if (why.isEmpty() && rec.argv.contains(kSavedMarker) && rec.stdinBackup.isEmpty())
            why = "the step does not say which saved file to use";
        if (!why.isEmpty()) {
            rec.error = why;
            rec.finished = rec.started;
            finish(*j, "failed", QStringLiteral("%1: %2. Nothing has been changed by this step.").arg(rec.description, why));
            return;
        }
        for (QString &a : rec.argv) {
            if (a == kSaveMarker)
                a = outFile;
            else if (a == kSavedMarker)
                a = input;
        }
        if (rec.argv.contains(input))
            input = QProcess::nullDevice();  // the command opens the file itself
    }
    auto *p = new QProcess(this);
    procs_.insert(id, p);
    p->setProcessEnvironment(cleanEnvironment());
    const QByteArray secret = rec.stdinSecret.isEmpty() ? QByteArray() : j->secrets.value(rec.stdinSecret);
    if (!rec.stdinSecret.isEmpty() && secret.isEmpty()) {
        rec.error = QStringLiteral("the %1 for this step is not available").arg(rec.stdinSecret);
        rec.finished = rec.started;
        procs_.remove(id);
        p->deleteLater();
        finish(*j, "failed", QStringLiteral("%1: %2.").arg(rec.description, rec.error));
        return;
    }
    if (secret.isEmpty())
        p->setStandardInputFile(input);
    // A tool that echoes what it was given must not put a secret into the job record.
    auto scrubbed = [this, id](QString text) {
        if (const Job *job = find(id))
            for (const QByteArray &value : job->secrets)
                text.replace(QString::fromUtf8(value), QStringLiteral("[secret]"));
        return text;
    };
    // Output of a long step reaches clients while it runs, at most once a second.
    auto progress = [this] {
        if (!progressClock_.isValid() || progressClock_.elapsed() >= 1000) {
            progressClock_.start();
            emit changed();
        }
    };
    connect(p, &QProcess::readyReadStandardOutput, this, [this, id, index, p, scrubbed, progress] {
        if (Job *job = find(id))
            job->steps[index].out = scrubbed(job->steps[index].out + QString::fromUtf8(p->readAllStandardOutput())).left(kMaxCapture);
        progress();
    });
    connect(p, &QProcess::readyReadStandardError, this, [this, id, index, p, scrubbed, progress] {
        if (Job *job = find(id))
            job->steps[index].err = scrubbed(job->steps[index].err + QString::fromUtf8(p->readAllStandardError())).left(kMaxCapture);
        progress();
    });
    auto done = [this, id, index, p, outFile](const QString &startError) {
        if (!procs_.contains(id))
            return;  // already handled (errorOccurred and finished can both fire)
        procs_.remove(id);
        p->deleteLater();
        Job *job = find(id);
        StepRecord &r = job->steps[index];
        r.finished = QDateTime::currentDateTimeUtc();
        if (!startError.isEmpty()) {
            r.error = startError;
            finish(*job, "failed", startError);
            return;
        }
        r.ran = true;
        const bool crashed = p->exitStatus() != QProcess::NormalExit;
        r.exitCode = crashed ? -1 : p->exitCode();
        const bool bad = crashed || (r.exitCode != 0 && !r.okExits.contains(r.exitCode));
        if (bad && !outFile.isEmpty())
            QFile::remove(outFile);  // whatever a failed command left behind is not a usable copy
        if (job->cancelRequested && bad) {
            finish(*job, "cancelled", "Cancelled while running: " + r.description);
        } else if (bad) {
            r.error = crashed ? QStringLiteral("terminated by a signal") : QStringLiteral("exit status %1").arg(r.exitCode);
            finish(*job, "failed", QStringLiteral("%1: %2").arg(r.description, r.err.trimmed().isEmpty() ? r.error : r.err.trimmed()));
        } else if (job->cancelRequested) {
            finish(*job, "cancelled", "Cancelled after: " + r.description);
        } else {
            // A backup step only counts if its output is safely on disk.
            if (!outFile.isEmpty()) {  // the command wrote the file itself: it must be there, and private
                QFile saved(outFile);
                if (saved.size() <= 0 || !saved.setPermissions(QFile::ReadOwner | QFile::WriteOwner)) {
                    saved.remove();
                    r.error = "the command did not write the file it was asked to save";
                    finish(*job, "failed", QStringLiteral("%1: %2. Nothing has been changed.").arg(r.description, r.error));
                    return;
                }
                r.savedTo = outFile;
            } else if (!r.capture.isEmpty()) {
                QString why;
                r.savedTo = saveBackup(*job, r, &why);
                if (r.savedTo.isEmpty()) {
                    r.error = why;
                    finish(*job, "failed", QStringLiteral("%1: %2. Nothing has been changed.").arg(r.description, why));
                    return;
                }
            }
            runStep(id, index + 1);
        }
    };
    connect(p, &QProcess::finished, this, [done] { done({}); });
    connect(p, &QProcess::errorOccurred, this, [done, p](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            done(p->errorString());
    });
    p->start(prog, rec.argv.mid(1));
    emit changed();  // a step has started: clients show which one
    if (!secret.isEmpty()) {  // on standard input, one line, never on the command line
        p->write(secret + '\n');
        p->closeWriteChannel();
    }
}

QString JobManager::saveBackup(const Job &job, const StepRecord &step, QString *error) const
{
    if (step.out.isEmpty() || step.out.size() >= kMaxCapture) {
        *error = step.out.isEmpty() ? "the command produced no output to save" : "the output is too large to save";
        return {};
    }
    QString label = step.capture;
    static const QRegularExpression unsafe(QStringLiteral("[^A-Za-z0-9._-]"));
    label.replace(unsafe, "_");
    const QString dir = journal_->backupDir();
    const QString path = QStringLiteral("%1/%2-%3-%4.txt").arg(dir,
        QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss"), job.id.left(8), label);
    QDir().mkpath(dir);
    QFile f(path);
    const QByteArray data = step.out.toUtf8();
    if (!f.open(QIODevice::WriteOnly | QIODevice::NewOnly) || !f.setPermissions(QFile::ReadOwner | QFile::WriteOwner)
        || f.write(data) != data.size() || !f.flush()) {
        *error = QStringLiteral("cannot save backup %1: %2").arg(path, f.errorString());
        f.remove();
        return {};
    }
    return path;
}

// Applies one reviewed change to /etc/fstab: re-reads the file, changes only
// the one line, saves a copy of the old contents, then replaces the file
// atomically. Any surprise leaves the file as it was.
bool JobManager::applyFstabEdit(const Job &job, StepRecord &step, QString *error) const
{
    QFile in(fstabPath_);
    if (!in.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("cannot read %1: %2").arg(fstabPath_, in.errorString());
        return false;
    }
    const QByteArray original = in.readAll();
    const QFile::Permissions perms = in.permissions();
    in.close();
    const QString text = QString::fromUtf8(original);
    if (text.toUtf8() != original) {
        *error = "the file contains bytes STORM cannot preserve exactly; edit it by hand";
        return false;
    }
    Fstab f = Fstab::parse(text);
    const QString action = step.edit.value("action").toString(), line = step.edit.value("line").toString();
    if (action == "add") {
        const Fstab::Line parsed = Fstab::parse(line + '\n').lines().value(0);
        if (!parsed.isEntry || Fstab::format(parsed.entry) != line) {
            *error = "the new entry is not a well-formed fstab line";
            return false;
        }
        if (!f.add(parsed.entry, error))
            return false;
    } else if (action == "remove") {
        if (!f.removeLine(line, error))
            return false;
    } else if (action == "replace") {
        const QString newLine = step.edit.value("newLine").toString();
        const Fstab::Line parsed = Fstab::parse(newLine + '\n').lines().value(0);
        if (!parsed.isEntry || Fstab::format(parsed.entry) != newLine) {
            *error = "the new entry is not a well-formed fstab line";
            return false;
        }
        if (!f.replaceLine(line, parsed.entry, error))
            return false;
    } else {
        *error = QStringLiteral("unknown edit '%1'").arg(action);
        return false;
    }
    if (!original.isEmpty()) {
        StepRecord copy;
        copy.capture = "fstab";
        copy.out = text;
        step.savedTo = saveBackup(job, copy, error);
        if (step.savedTo.isEmpty())
            return false;
    }
    QSaveFile out(fstabPath_);
    const QByteArray updated = f.text().toUtf8();
    if (!out.open(QIODevice::WriteOnly) || out.write(updated) != updated.size() || !out.setPermissions(perms) || !out.commit()) {
        *error = QStringLiteral("cannot write %1: %2").arg(fstabPath_, out.errorString());
        return false;
    }
    step.out = action == "replace" ? QStringLiteral("- %1\n+ %2\n").arg(line, step.edit.value("newLine").toString())
                                   : QStringLiteral("%1 %2\n").arg(action == "add" ? "+" : "-", line);
    return true;
}

void JobManager::finish(Job &job, const QString &state, const QString &error)
{
    job.state = state;
    job.error = error;
    job.finished = QDateTime::currentDateTimeUtc();
    // The job is over: forget what it was told in confidence.
    for (QByteArray &value : job.secrets)
        value.fill('\0');
    job.secrets.clear();
    QJsonObject rec = job.toJson();
    rec.insert("event", "job.finished");
    QString jerr;
    if (!journal_->write(rec, &jerr))
        job.error += (job.error.isEmpty() ? "" : " — ") + jerr;
    const QString id = job.id;
    emit changed();
    emit jobFinished(id);
    pump();
}

bool JobManager::cancel(const QString &jobId, QString *error)
{
    Job *j = find(jobId);
    if (!j || j->done()) {
        *error = "no such running job";
        return false;
    }
    if (j->state == "queued") {
        finish(*j, "cancelled");
        return true;
    }
    if (QProcess *p = procs_.value(jobId)) {
        int index = 0;
        while (index < j->steps.size() - 1 && j->steps[index].finished.isValid())
            ++index;
        if (!j->plan.steps.value(index).cancelSafe) {
            *error = QStringLiteral("'%1' cannot be interrupted safely; the job will stop after it.").arg(j->steps[index].description);
            j->cancelRequested = true;
            return false;
        }
        j->cancelRequested = true;
        p->terminate();
        return true;
    }
    j->cancelRequested = true;
    return true;
}

}  // namespace storm
