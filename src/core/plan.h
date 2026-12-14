// Operation planning: every mutation is first described as a Plan that can be
// reviewed, and is re-derived against fresh discovery data before it runs.
#pragma once

#include "topology.h"

#include <QDateTime>
#include <QJsonArray>
#include <QMap>
#include <functional>

namespace storm {

enum class Danger { Routine, Caution, Destructive };

// Markers a step's argv may contain where the command itself writes or reads one of
// stormd's saved files. stormd replaces them with a path inside its own backup
// directory: a new file named after the step's `capture`, or the existing file
// named by `stdinBackup`. A plan can never name a path of its own this way.
inline const QString kSaveMarker = QStringLiteral("@STORM_SAVE_TO@");
inline const QString kSavedMarker = QStringLiteral("@STORM_SAVED_FILE@");

struct Step {
    QString description;
    QStringList argv;       // executed directly, never through a shell
    bool cancelSafe = true; // false: must not be interrupted once started
    QString capture;        // non-empty: stormd saves this step's stdout to a backup file with this label
    // Non-empty: not a command. stormd edits /etc/fstab itself, after saving a copy:
    // {"action": "add" | "remove", "line": "<fstab line>"}
    QJsonObject edit;
    // Non-empty: name of a file in stormd's backup directory fed to the command on stdin.
    QString stdinBackup;
    // Exit statuses besides 0 that mean the step did its job (e2fsck returns 1 after repairing).
    QVector<int> okExits;
    // Non-empty: the name of a secret (see Plan::secrets) written to the command's standard input.
    // The secret itself is never part of a plan, a job record or the journal.
    QString stdinSecret;
};

// Something secret a plan needs, asked for only when it is executed.
struct SecretPrompt {
    QString name, prompt;
    bool confirm = false;  // a new secret: ask twice
};

struct Fact {
    QString label, value;
};

struct Plan {
    QString id, op, target, title;
    QJsonObject params;
    Danger danger = Danger::Routine;
    QVector<Fact> facts;
    QStringList changes;    // what will be different afterwards
    QStringList affected;   // exact objects touched
    QStringList warnings;
    QStringList blockers;   // non-empty: the plan cannot be executed
    QVector<Step> steps;
    QString confirmPrompt, confirmToken;  // token must be typed for destructive plans
    QString preview;                      // exact text changes to configuration files, diff style
    QVector<SecretPrompt> secrets;        // what to ask for at execution; the answers are not stored here
    QMap<QString, QString> fingerprints;  // node id -> Topology::fingerprint at planning time
    QStringList locks;                    // node ids held exclusively while running
    quint64 generation = 0;
    QString requestedBy;
    QDateTime created;

    bool executable() const { return blockers.isEmpty() && !steps.isEmpty(); }
    QJsonObject toJson() const;
    static Plan fromJson(const QJsonObject &o);
};

struct ParamSpec {
    QString name, label, type;  // type: "string" | "bool" | "choice" | "multi" (several of the choices; value is an array)
    QJsonValue def;
    QStringList choices;        // for "choice"
};

// A context-sensitive action offered on a node. When disabled, `reason`
// explains what has to change first.
struct Action {
    QString op, target, title;
    bool enabled = true;
    QString reason;
    QVector<ParamSpec> params;
    bool advanced = false;  // shown apart from the everyday actions
};

struct PlanContext {
    std::function<bool(const QString &)> dirExists;  // null: not checked
    QJsonArray capabilities;
    // What is using the filesystem mounted at a path right now; null: not checked.
    std::function<QStringList(const QString &)> holders;
    bool holdersComplete = true;  // false when only the caller's own processes are visible
    // Bytes that destroying the given snapshot specification would free (zfs destroy -n); null or -1: unknown.
    std::function<qint64(const QString &)> snapshotReclaim;
};

QVector<Action> actionsFor(const Topology &t, const QString &nodeId);

// What STORM knows about a ZFS dataset property, for building an editor.
struct PropertyInfo {
    QString name;
    bool known = false;     // STORM can validate its value
    bool editable = false;  // it can be set at all
    QStringList choices;    // the values it takes, when it is one of a fixed set
    QString hint;
    QString defaultValue;   // what it is when never set, in `zfs get -p` form; empty when it has no fixed default
};
PropertyInfo datasetPropertyInfo(const QString &name);
QStringList commonDatasetProperties();

Plan makePlan(const Topology &t, const QString &op, const QString &target,
              const QJsonObject &params, const PlanContext &ctx);

// Re-derives the plan against fresh discovery data. Returns an empty string
// when the reviewed plan is still exactly what would be executed.
QString validatePlan(const Plan &reviewed, const Topology &fresh, const PlanContext &ctx);

}  // namespace storm
