// Looking after an imported pool: pausing and stopping a scrub, TRIM,
// pool properties, and enabling new feature flags.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

struct Scan {
    bool running = false, paused = false, scrub = false;
    QString what;  // "scrub", "resilver", ...
};

// Field names as zpool status -j prints them (scan_status_nvlist in zpool_main.c).
Scan scanOf(const Node &pool)
{
    const QJsonObject s = pool.attrs.value("scan").toObject();
    Scan scan;
    scan.what = s.value("function").toString().toLower();
    scan.scrub = scan.what == "scrub";
    scan.running = s.value("state").toString() == "SCANNING";
    const QString pausedAt = s.value("scrub_pause").toVariant().toString();
    scan.paused = scan.running && !pausedAt.isEmpty() && pausedAt != "0" && pausedAt != "-";
    return scan;
}

bool usable(const Node &pool, Plan &p)
{
    if (pool.kind != "pool") {
        p.blockers << "Not a ZFS pool.";
        return false;
    }
    p.facts.push_back({"Pool", QStringLiteral("%1 — %2").arg(pool.name, pool.str("state"))});
    if (!pool.str("scanSummary").isEmpty())
        p.facts.push_back({"Scrub / resilver", pool.str("scanSummary")});
    return true;
}

// The properties STORM lets you change, the values each accepts, and what the value means.
struct Property {
    const char *name, *values, *meaning;  // values: "a|b|c", or "" for free text
};
const Property *propertyFor(const QString &name)
{
    static const Property table[] = {
        {"autotrim", "on|off", "discard freed blocks on the pool's devices as they are freed"},
        {"autoexpand", "on|off", "grow the pool by itself when its devices become larger"},
        {"autoreplace", "on|off", "start using a new device found in the same physical slot as a failed one"},
        {"failmode", "wait|continue|panic", "what the system does when the pool can no longer be written"},
        {"listsnapshots", "on|off", "include snapshots in plain 'zfs list' output"},
        {"comment", "", "a short note stored with the pool"},
        {"bootfs", "", "the dataset the boot loader starts the system from"},
    };
    for (const Property &p : table)
        if (name == p.name)
            return &p;
    return nullptr;
}

}  // namespace

void planPoolMaintenance(const Topology &t, const Node &pool, const QString &op, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Pool %1").arg(pool.name);
    if (!usable(pool, p))
        return;
    const Scan scan = scanOf(pool);
    p.locks << pool.id;

    if (op == "zpool.scrub.pause") {
        p.title = QStringLiteral("Pause the scrub of pool %1").arg(pool.name);
        if (!scan.running || !scan.scrub || scan.paused)
            p.blockers << (scan.paused ? QStringLiteral("The scrub is already paused.") : QStringLiteral("No scrub is running on this pool."));
        if (!p.blockers.isEmpty())
            return;
        p.changes << "Stop checking for now and remember how far it got; resuming continues from there";
        p.changes << "The pause survives a restart or an export of the pool";
        p.steps.push_back({"Pause the scrub", {"zpool", "scrub", "-p", pool.name}, true});
    } else if (op == "zpool.scrub.resume") {
        p.title = QStringLiteral("Resume the scrub of pool %1").arg(pool.name);
        if (!scan.paused)
            p.blockers << "There is no paused scrub on this pool.";
        if (!p.blockers.isEmpty())
            return;
        p.changes << "Continue the scrub from where it was paused";
        p.warnings << "Pool I/O is slower while the scrub runs.";
        p.steps.push_back({"Resume the scrub", {"zpool", "scrub", pool.name}, true});
    } else if (op == "zpool.scrub.stop") {
        p.title = QStringLiteral("Stop the scrub of pool %1").arg(pool.name);
        p.danger = Danger::Caution;
        if (!scan.running || !scan.scrub)
            p.blockers << (scan.running ? QStringLiteral("The pool is running a %1, not a scrub. A resilver cannot be stopped this way.").arg(scan.what)
                                        : QStringLiteral("No scrub is running on this pool."));
        if (!p.blockers.isEmpty())
            return;
        p.changes << "Abandon the scrub. Its progress is discarded: the next scrub starts from the beginning";
        p.changes << "To keep the progress, pause it instead";
        p.steps.push_back({"Stop the scrub", {"zpool", "scrub", "-s", pool.name}, true});
    } else if (op == "zpool.trim" || op == "zpool.trim.cancel") {
        const bool start = op == "zpool.trim";
        p.title = start ? QStringLiteral("TRIM the free space of pool %1").arg(pool.name) : QStringLiteral("Cancel the TRIM of pool %1").arg(pool.name);
        if (start) {
            p.danger = Danger::Caution;
            QStringList unsupported, unknown;
            for (const QString &d : rootDisks(t, pool.id)) {
                const QString s = t.node(d)->str("trim");
                if (s == "no") unsupported << t.node(d)->name;
                else if (s != "yes") unknown << t.node(d)->name;
            }
            if (!unsupported.isEmpty() && unsupported.size() == rootDisks(t, pool.id).size())
                p.blockers << QStringLiteral("None of the pool's devices supports TRIM (%1).").arg(unsupported.join(", "));
            else if (!unsupported.isEmpty())
                p.warnings << QStringLiteral("%1 do not support TRIM and are skipped.").arg(unsupported.join(", "));
            if (!unknown.isEmpty())
                p.warnings << QStringLiteral("STORM cannot tell whether %1 support TRIM; ZFS skips devices that do not.").arg(unknown.join(", "));
            if (pool.str("state") != "ONLINE" && pool.str("state") != "DEGRADED")
                p.blockers << QStringLiteral("Pool is %1.").arg(pool.str("state"));
            if (!p.blockers.isEmpty())
                return;
            p.changes << "Tell the pool's devices which blocks the pool is not using, so that they can reclaim them";
            p.changes << "Files, snapshots and everything else in the pool are not touched; it runs in the background";
            p.warnings << "Space freed by ZFS is discarded for good at the device level. Pool checkpoints and recently freed blocks are "
                          "handled by ZFS itself; data still in the pool is not affected.";
            p.steps.push_back({"Start the TRIM", {"zpool", "trim", pool.name}, true});
        } else {
            p.changes << "Stop the TRIM that is running; what has been discarded so far stays discarded";
            p.warnings << "If no TRIM is running, zpool says so and the job is reported as failed; nothing is changed.";
            p.steps.push_back({"Cancel the TRIM", {"zpool", "trim", "-c", pool.name}, true});
        }
    } else if (op == "zpool.set") {
        const QString name = params.value("property").toString(), value = params.value("value").toString().trimmed();
        const Property *prop = propertyFor(name);
        p.title = QStringLiteral("Set %1 on pool %2").arg(name.isEmpty() ? QStringLiteral("a property") : name, pool.name);
        p.danger = Danger::Caution;
        if (!prop) {
            p.blockers << "Choose a property.";
            return;
        }
        const QString current = pool.str(name) == "-" ? QString() : pool.str(name);
        const QStringList allowed = QString(prop->values).split('|', Qt::SkipEmptyParts);
        if (!allowed.isEmpty() && !allowed.contains(value))
            p.blockers << QStringLiteral("%1 can be: %2.").arg(name, allowed.join(", "));
        else if (name == "comment" && (value.size() > 32 || value.contains(QRegularExpression(QStringLiteral("[^\\x20-\\x7e]")))))
            p.blockers << "A pool comment is at most 32 plain characters.";
        else if (name == "bootfs" && !value.isEmpty()) {
            const Node *ds = t.node("dataset:" + value);
            if (!ds || ds->str("type") != "filesystem" || (value != pool.name && !value.startsWith(pool.name + '/')))
                p.blockers << QStringLiteral("bootfs must be a filesystem in pool %1, or empty to unset it.").arg(pool.name);
        }
        if (p.blockers.isEmpty() && value == current)
            p.blockers << QStringLiteral("%1 is already %2.").arg(name, value.isEmpty() ? QStringLiteral("not set") : "'" + value + "'");
        p.facts.push_back({"Now", QStringLiteral("%1 = %2").arg(name, current.isEmpty() ? QStringLiteral("(not set)") : current)});
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Set %1 to %2: %3").arg(name, value.isEmpty() ? QStringLiteral("nothing (unset)") : "'" + value + "'", prop->meaning);
        if (name == "bootfs")
            p.warnings << "The boot loader starts whatever bootfs names. If that dataset does not hold a bootable system, the machine does not start.";
        if (name == "failmode" && value != "wait")
            p.warnings << (value == "panic" ? "With failmode=panic the whole system crashes on purpose if this pool becomes unwritable."
                                            : "With failmode=continue, writes to a failed pool return errors instead of waiting; programs may lose data they believe was saved.");
        if (name == "autotrim" && value == "on")
            p.warnings << "Blocks ZFS frees are discarded at the device level soon afterwards. This is normal for SSDs and costs a little write performance.";
        p.steps.push_back({"Change the property", {"zpool", "set", name + "=" + value, pool.name}, true});
    } else if (op == "zpool.upgrade") {
        p.title = QStringLiteral("Enable all supported features on pool %1").arg(pool.name);
        p.danger = Danger::Caution;
        p.confirmToken = pool.name;
        p.confirmPrompt = QStringLiteral("This cannot be undone. Type the name of the pool (%1) to confirm:").arg(pool.name);
        p.changes << "Enable every pool feature this version of ZFS supports";
        p.changes << "No data is rewritten or lost";
        p.warnings << "Older versions of ZFS, and other operating systems with older ZFS, may no longer be able to import the pool. There is no way back.";
        const QString bootfs = pool.str("bootfs");
        if (!bootfs.isEmpty() && bootfs != "-")
            p.warnings << "This pool is booted from. A boot loader older than the pool's features cannot start it: update the boot code "
                          "on its disks (and the EFI loader, on UEFI machines) before restarting.";
        p.steps.push_back({"Enable the features", {"zpool", "upgrade", pool.name}, false});
    } else {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
}

void poolMaintenanceActions(const Topology &t, const Node &pool, QVector<Action> &out)
{
    if (pool.kind != "pool")
        return;
    const Scan scan = scanOf(pool);
    if (scan.running && scan.scrub) {
        if (scan.paused)
            out.push_back({"zpool.scrub.resume", pool.id, "Resume scrub", true, {}, {}});
        else
            out.push_back({"zpool.scrub.pause", pool.id, "Pause scrub", true, {}, {}});
        out.push_back({"zpool.scrub.stop", pool.id, "Stop scrub", true, {}, {}});
    }
    out.push_back({"zpool.trim", pool.id, "TRIM free space", true, {}, {}});
    out.push_back({"zpool.trim.cancel", pool.id, "Cancel a running TRIM", true, {}, {}});
    out.push_back({"zpool.set", pool.id, "Change a pool property", true, {},
                   {{"property", "Property", "choice", "autotrim",
                     {"autotrim", "autoexpand", "autoreplace", "failmode", "listsnapshots", "comment", "bootfs"}},
                    {"value", "New value (on/off for the auto… and listsnapshots properties; wait, continue or panic for failmode; "
                              "text for comment; a dataset or nothing for bootfs)", "string", ""}}});
    {
        const QString why = poolBootcodeObstacle(t, pool);
        Action boot{"zpool.bootcode", pool.id, "Install BIOS boot code on all its disks", why.isEmpty(), why, {}};
        boot.advanced = true;
        out.push_back(boot);
    }
    // ZFS says in the pool's status when features are available but not enabled.
    const bool upgradable = pool.str("status").contains("features are not enabled") || pool.str("status").contains("zpool upgrade");
    Action upgrade{"zpool.upgrade", pool.id, "Enable all supported features (upgrade)", upgradable,
                   upgradable ? QString() : QStringLiteral("ZFS does not report any feature that is supported but not enabled on this pool."), {}};
    upgrade.advanced = true;
    out.push_back(upgrade);
}

}  // namespace planning
}  // namespace storm
