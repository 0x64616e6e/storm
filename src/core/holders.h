// What is using a mounted filesystem right now: processes with files open on
// it, memory disks backed by files on it, jails rooted in it, NFS exports.
// This is live state, so it is asked for when a plan is made and again just
// before it runs, rather than kept in the topology.
#pragma once

#include "plan.h"

namespace storm {

// Each returns human-readable descriptions of the holders found in the given
// tool output, for the filesystem mounted at `mountPoint`.
QStringList parseFstat(const QString &text, const QString &mountPoint);        // fstat -f <mountPoint>
QStringList parseMdconfig(const QString &text, const QString &mountPoint);     // mdconfig -l -v
QStringList parseJls(const QString &text, const QString &mountPoint);          // jls -n jid name path
QStringList parseExports(const QString &text, const QString &mountPoint);      // /etc/exports

// Asks the running system. Without root only the caller's own processes are visible.
QStringList mountHolders(const QString &mountPoint);

// Fills in the checks a plan makes against the live system: directories and holders.
void useSystemChecks(PlanContext &ctx);

}  // namespace storm
