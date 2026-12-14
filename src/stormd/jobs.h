#pragma once

#include "core/plan.h"

#include <QElapsedTimer>
#include <QObject>
#include <QProcess>
#include <functional>

namespace storm {

// Append-only audit journal, one JSON object per line.
class Journal {
public:
    explicit Journal(const QString &path) : path_(path) {}
    bool write(QJsonObject record, QString *error = nullptr);
    // The most recent finished jobs, oldest first.
    QJsonArray history(int limit) const;
    const QString &path() const { return path_; }
    QString backupDir() const;  // saved partition tables and fstab copies live beside the journal

private:
    QString path_;
};

struct StepRecord {
    QString description;
    QStringList argv;
    bool ran = false;
    int exitCode = -1;
    QString out, err, error;
    QString stdinBackup;       // backup file fed to the command on stdin
    QVector<int> okExits;      // non-zero exit statuses that still count as success
    QString stdinSecret;       // name of the secret written to the command's stdin
    QString capture, savedTo;  // stdout saved as a backup file
    QJsonObject edit;          // file edit done by stormd instead of a command
    QDateTime started, finished;
};

struct Job {
    QString id, state;  // queued, validating, running, succeeded, failed, refused, cancelled
    Plan plan;
    QString user;
    uint uid = 0;
    QDateTime queued, started, finished;
    QVector<StepRecord> steps;
    QString error;
    bool cancelRequested = false;
    // Secrets supplied for this run, by name. Held in memory only until the job ends:
    // never serialised, never journalled, and scrubbed from captured output.
    QHash<QString, QByteArray> secrets;

    bool active() const { return state == "validating" || state == "running"; }
    bool done() const { return !active() && state != "queued"; }
    QJsonObject toJson() const;
};

// Runs reviewed plans. Jobs whose lock sets overlap never run concurrently,
// and every job is revalidated against fresh discovery data before its first
// command starts.
class JobManager : public QObject {
    Q_OBJECT
public:
    using FreshTopology = std::function<void(std::function<void(const Topology &)>)>;
    using Validator = std::function<QString(const Plan &, const Topology &)>;

    JobManager(FreshTopology fresh, Validator validate, Journal *journal, QObject *parent = nullptr);

    // Returns the job id, or an empty string and *error.
    QString submit(const Plan &plan, const QString &user, uint uid, QString *error, const QHash<QString, QString> &secrets = {});
    bool cancel(const QString &jobId, QString *error);
    void setFstabPath(const QString &path) { fstabPath_ = path; }  // for tests
    QJsonArray toJson() const;
    QJsonArray history(int limit) const { return journal_->history(limit); }
    const Job *job(const QString &id) const;

signals:
    void changed();
    void jobFinished(const QString &id);

private:
    QElapsedTimer progressClock_;
    Job *find(const QString &id);
    void pump();
    void begin(const QString &id);
    void runStep(const QString &id, int index);
    void finish(Job &job, const QString &state, const QString &error = {});
    QString saveBackup(const Job &job, const StepRecord &step, QString *error) const;
    bool applyFstabEdit(const Job &job, StepRecord &step, QString *error) const;

    FreshTopology fresh_;
    Validator validate_;
    Journal *journal_;
    QString fstabPath_ = QStringLiteral("/etc/fstab");
    QVector<Job> jobs_;
    QHash<QString, QProcess *> procs_;
};

}  // namespace storm
