// ZFS pools as a whole: create, import, export, rename, destroy.
#include "plan_p.h"

namespace storm {
namespace planning {

// Why a name cannot be used for a pool; empty when it can.
static QString poolNameObstacle(const Topology &t, const QString &name)
{
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z][A-Za-z0-9_.:-]{0,254}$"));
    static const QRegularExpression reserved(QStringLiteral("^(mirror|raidz|draid|spare|log|cache|special|dedup)"));
    if (!ok.match(name).hasMatch())
        return "A pool name starts with a letter and may contain letters, digits and _ . : -";
    if (reserved.match(name).hasMatch())
        return QStringLiteral("'%1' cannot be used: names starting with mirror, raidz, draid, spare, log, cache, special or dedup are reserved.").arg(name);
    if (t.contains("pool:" + name))
        return QStringLiteral("A pool called '%1' is already imported.").arg(name);
    return {};
}

// The mounted filesystems that belong to a pool.
static QStringList poolMounts(const Topology &t, const Node &pool)
{
    QStringList out;
    for (const QString &id : t.allAbove(pool.id)) {
        const Node *m = t.node(id);
        if (m->kind == "mount" && m->str("fstype") == "zfs"
            && (m->str("source") == pool.name || m->str("source").startsWith(pool.name + '/')))
            out << id;
    }
    return out;
}

// What stops a pool from being taken away (exported or destroyed) right now.
static QStringList poolBusyReasons(const Topology &t, const Node &pool, const PlanContext *ctx)
{
    QStringList why;
    const QStringList own = poolMounts(t, pool);
    for (const QString &id : own)
        if (t.node(id)->name == "/")
            return {QStringLiteral("%1 holds the root filesystem of the running system.").arg(pool.name)};
    for (const QString &id : t.allAbove(pool.id)) {
        const Node *a = t.node(id);
        if (a->kind == "mount" && !own.contains(id))
            why << QStringLiteral("Unmount %1 first: it is mounted inside a filesystem of this pool.").arg(a->name);
        else if (a->kind == "swap")
            why << QStringLiteral("Turn off swap on %1 first: it is a volume in this pool.").arg(a->name);
    }
    if (ctx && ctx->holders) {
        QStringList holders;
        for (const QString &id : own)
            for (const QString &h : ctx->holders(t.node(id)->name))
                holders << t.node(id)->name + ": " + h;
        if (!holders.isEmpty())
            why << QStringLiteral("Still in use by: %1%2. Close these first.")
                       .arg(holders.mid(0, 10).join("; "), holders.size() > 10 ? QStringLiteral("; and %1 more").arg(holders.size() - 10) : QString());
    }
    return why;
}

static void describePool(const Topology &t, const Node &pool, Plan &p)
{
    int datasets = 0, snapshots = 0;
    for (const QString &id : t.allAbove(pool.id)) {
        datasets += t.node(id)->kind == "dataset";
        snapshots += t.node(id)->kind == "snapshot";
    }
    p.facts.push_back({"Pool", QStringLiteral("%1 — %2, %3 used of %4").arg(pool.name, pool.str("state"), humanSize(pool.num("alloc")), humanSize(pool.num("size")))});
    p.facts.push_back({"Contains", QStringLiteral("%1 dataset(s), %2 snapshot(s), %3 mounted").arg(datasets).arg(snapshots).arg(poolMounts(t, pool).size())});
    describeBacking(t, pool.id, p);
}

void planPoolExport(const Topology &t, const Node &pool, const PlanContext &ctx, Plan &p)
{
    p.title = QStringLiteral("Export pool %1").arg(pool.name);
    p.danger = Danger::Caution;
    if (pool.kind != "pool") {
        p.blockers << "Not a ZFS pool.";
        return;
    }
    describePool(t, pool, p);
    p.blockers << poolBusyReasons(t, pool, &ctx);
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Unmount all filesystems of %1 and detach the pool from this system").arg(pool.name);
    p.changes << "Nothing on the disks is changed; the pool can be imported again here or on another machine";
    p.steps.push_back({"Export the pool", {"zpool", "export", pool.name}, true});
}

void planPoolDestroy(const Topology &t, const Node &pool, const PlanContext &ctx, Plan &p)
{
    p.title = QStringLiteral("Destroy pool %1").arg(pool.name);
    p.danger = Danger::Destructive;
    if (pool.kind != "pool") {
        p.blockers << "Not a ZFS pool.";
        return;
    }
    describePool(t, pool, p);
    p.blockers << poolBusyReasons(t, pool, &ctx);
    for (const QString &id : t.allAbove(pool.id))
        if (t.node(id)->kind == "dataset" || t.node(id)->kind == "snapshot")
            p.affected << t.node(id)->name;
    p.confirmToken = pool.name;
    p.confirmPrompt = QStringLiteral("Type the name of the pool (%1) to confirm:").arg(pool.name);
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Destroy %1 with all %2 datasets and snapshots listed below").arg(pool.name).arg(p.affected.size());
    p.changes << "Its devices become free for other use";
    p.warnings << "There is no undo in STORM. Until the devices are reused, 'zpool import -D' can sometimes bring a destroyed pool back, "
                  "but do not count on it.";
    p.steps.push_back({"Destroy the pool", {"zpool", "destroy", pool.name}, false});
}

void planPoolRename(const Topology &t, const Node &pool, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const QString name = params.value("name").toString();
    p.title = QStringLiteral("Rename pool %1 to %2").arg(pool.name, name.isEmpty() ? QStringLiteral("…") : name);
    p.danger = Danger::Caution;
    if (pool.kind != "pool") {
        p.blockers << "Not a ZFS pool.";
        return;
    }
    describePool(t, pool, p);
    const QString bad = poolNameObstacle(t, name);
    if (!bad.isEmpty())
        p.blockers << bad;
    p.blockers << poolBusyReasons(t, pool, &ctx);  // renaming means exporting first
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Export %1, then import it again under the name %2").arg(pool.name, name);
    p.changes << QStringLiteral("Every dataset is renamed with it (%1/… becomes %2/…), and mount points that follow the pool name change").arg(pool.name, name);
    p.warnings << QStringLiteral("If the import step fails, the pool stays exported under its old name; import %1 again to get it back.").arg(pool.name);
    p.warnings << "Anything that refers to the old name (scripts, /etc/fstab, jail and backup configuration) must be updated by hand.";
    p.steps.push_back({"Export the pool", {"zpool", "export", pool.name}, true});
    p.steps.push_back({"Import it under the new name", {"zpool", "import", pool.str("guid"), name}, false});
}

void planPoolImport(const Topology &t, const Node &n, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const QString newName = params.value("name").toString().trimmed(), altroot = params.value("altroot").toString().trimmed();
    const QString name = newName.isEmpty() ? n.str("pool") : newName;
    p.title = QStringLiteral("Import pool %1").arg(name);
    p.danger = Danger::Caution;
    if (n.kind != "importable") {
        p.blockers << "Not a pool that is available for import.";
        return;
    }
    p.facts.push_back({"Pool", QStringLiteral("%1 (id %2), %3%4").arg(n.str("pool"), n.str("guid"), n.str("state"),
                                                                    n.attrs.value("destroyed").toBool() ? ", marked destroyed" : "")});
    if (!n.str("status").isEmpty())
        p.facts.push_back({"Status", n.str("status")});
    const QString bad = poolNameObstacle(t, name);
    if (!bad.isEmpty())
        p.blockers << (newName.isEmpty() && t.contains("pool:" + name) ? bad + " Give this one a different name to import it." : bad);
    const QString state = n.str("state").section(QLatin1Char(' '), 0, 0);  // "ONLINE (DESTROYED)" for a destroyed pool
    if (state != "ONLINE" && state != "DEGRADED")
        p.blockers << QStringLiteral("The pool is %1 and cannot be imported as it is. %2").arg(state, n.str("action"));
    else if (state == "DEGRADED")
        p.warnings << "The pool is degraded: some of its devices are missing or faulty. It will run without full redundancy.";
    if (!altroot.isEmpty()) {
        static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f]*$"));
        if (!okPath.match(altroot).hasMatch())
            p.blockers << "The alternate root must be an absolute path.";
        else if (ctx.dirExists && !ctx.dirExists(altroot))
            p.blockers << QStringLiteral("%1 is not an existing directory.").arg(altroot);
    }
    // ZFS refuses a pool another system may still be using unless told to go ahead.
    const bool foreign = n.str("status").contains("another system") || n.str("action").contains("'-f'");
    if (foreign && !params.value("force").toBool())
        p.blockers << "The pool was last used by another system and was not exported there. If that system is really no longer using it, "
                      "tick the option to import it anyway.";
    if (!p.blockers.isEmpty())
        return;

    QStringList argv{"zpool", "import"};
    if (n.attrs.value("destroyed").toBool()) {
        argv << "-D";
        p.warnings << "This pool was destroyed earlier. Importing it undoes that, as far as its devices have not been reused.";
    }
    if (foreign) {
        argv << "-f";
        p.warnings << "Importing a pool that another running system still has imported corrupts it. Be certain it is not in use elsewhere.";
    }
    if (params.value("readonly").toBool()) {
        argv << "-o" << "readonly=on";
        p.changes << "Import read-only: nothing on the pool can be changed until it is exported and imported normally";
    }
    if (!params.value("remember").toBool(true)) {
        argv << "-o" << "cachefile=none";
        p.changes << "Do not record the pool in the system's pool cache: after a restart it has to be imported by hand";
    }
    if (!altroot.isEmpty()) {
        argv << "-R" << altroot;
        p.changes << QStringLiteral("Mount its filesystems below %1 instead of at their own mount points, for this import only").arg(altroot);
    }
    argv << n.str("guid");
    if (!newName.isEmpty())
        argv << newName;
    p.changes << QStringLiteral("Attach the pool to this system as %1 and mount its filesystems").arg(name);
    if (altroot.isEmpty())
        p.warnings << "Its filesystems are mounted at the mount points stored in the pool, which can cover directories of this system. "
                      "Use an alternate root if you are not sure where they go.";
    p.steps.push_back({"Import the pool", argv, true});
}

// ---- Create ----------------------------------------------------------------

// Providers a new pool could be built from: whole, idle, and big enough.
// The provider a candidate choice ("ada4 — 931 GiB, ...") names; null if it is not one a pool can use.
const Node *candidateDevice(const Topology &t, const QString &choice)
{
    const QString dev = choice.section(QStringLiteral(" — "), 0, 0);
    for (const char *kind : {"disk", "partition", "geom"})
        if (const Node *n = t.node(QString(kind) + QLatin1Char(':') + dev))
            return hasTable(*n) ? nullptr : n;
    return nullptr;
}

QStringList poolCandidates(const Topology &t)
{
    QStringList out;
    for (const Node &n : t.nodes()) {
        if (!isProvider(n) || n.kind == "label" || hasTable(n) || n.num("size") < (qint64(64) << 20))
            continue;
        if (!inUseReasons(t, n).isEmpty())
            continue;
        const QString content = contentOf(t, n.id);
        out << QStringLiteral("%1 — %2, %3").arg(n.name, humanSize(n.num("size")),
                                                content.isEmpty() ? QStringLiteral("nothing recognised on it") : "contains " + content);
    }
    return out;
}

void planPoolCreate(const Topology &t, const QJsonObject &params, Plan &p)
{
    const QString name = params.value("name").toString().trimmed(), layout = params.value("layout").toString();
    const QString mountpoint = params.value("mountpoint").toString().trimmed();
    p.title = QStringLiteral("Create ZFS pool %1").arg(name.isEmpty() ? QStringLiteral("…") : name);
    p.danger = Danger::Destructive;
    const QString bad = poolNameObstacle(t, name);
    if (!bad.isEmpty())
        p.blockers << bad;

    QVector<const Node *> devices;
    for (const QJsonValue &v : params.value("devices").toArray()) {
        const QString dev = v.toString().section(QStringLiteral(" — "), 0, 0);
        const Node *n = nullptr;
        for (const char *kind : {"disk", "partition", "geom"})
            if (!n)
                n = t.node(QString(kind) + ':' + dev);
        if (!n || hasTable(*n) || n->kind == "label")
            p.blockers << QStringLiteral("%1 is not a device a pool can be created on.").arg(dev.isEmpty() ? QStringLiteral("(nothing)") : dev);
        else if (devices.contains(n))
            p.blockers << QStringLiteral("%1 is listed twice.").arg(n->name);
        else
            devices << n;
    }
    // How the devices are grouped into vdevs.
    static const QHash<QString, QPair<QString, int>> layouts{  // layout -> (zpool keyword, fewest devices)
        {"single device or stripe (no redundancy)", {"", 1}}, {"mirror", {"mirror", 2}}, {"striped mirrors (pairs)", {"mirror", 4}},
        {"raidz1", {"raidz1", 3}}, {"raidz2", {"raidz2", 4}}, {"raidz3", {"raidz3", 5}}};
    if (!layouts.contains(layout)) {
        p.blockers << "Choose a layout.";
        return;
    }
    const QString keyword = layouts.value(layout).first;
    const bool pairs = layout.startsWith("striped mirrors");
    if (devices.size() < layouts.value(layout).second)
        p.blockers << QStringLiteral("%1 needs at least %2 devices; %3 selected.").arg(layout).arg(layouts.value(layout).second).arg(devices.size());
    if (pairs && devices.size() % 2)
        p.blockers << "Striped mirrors need an even number of devices.";
    const QString ashift = params.value("ashift").toString(QStringLiteral("12")).section(' ', 0, 0);
    if (ashift != "automatic" && ashift != "12" && ashift != "13" && ashift != "9")
        p.blockers << "Choose a sector size (ashift).";
    static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f]*$"));
    if (!mountpoint.isEmpty() && mountpoint != "none" && !okPath.match(mountpoint).hasMatch())
        p.blockers << "The mount point must be an absolute path, 'none', or empty for the default.";

    bool force = false;
    qint64 smallest = 0, largest = 0;
    QStringList specs;
    for (const Node *n : devices) {
        const QStringList busy = inUseReasons(t, *n);
        p.blockers << busy;
        const QString content = contentOf(t, n->id);
        force = force || !content.isEmpty();
        smallest = smallest == 0 ? n->num("size") : qMin(smallest, n->num("size"));
        largest = qMax(largest, n->num("size"));
        QString what = QStringLiteral("%1, %2").arg(humanSize(n->num("size")), content.isEmpty() ? QStringLiteral("nothing recognised (not necessarily empty)")
                                                                                                    : "currently " + content);
        for (const QString &d : rootDisks(t, n->id))
            what += QStringLiteral(", on %1 %2 serial %3").arg(t.node(d)->name, t.node(d)->str("descr"), t.node(d)->str("ident"));
        p.facts.push_back({n->name, what});
        p.affected << n->name;
        specs << "/dev/" + n->name;
        // Pin every device: the plan is refused if any of them changes before it runs.
        QStringList pinned = t.allBelow(n->id);
        pinned.prepend(n->id);
        for (const QString &id : pinned)
            p.fingerprints[id] = t.fingerprint(id);
        p.locks << n->id << rootDisks(t, n->id);
    }
    if (keyword.isEmpty())
        p.warnings << "This layout has no redundancy: losing any one device loses the whole pool.";
    if (largest > 0 && smallest * 100 < largest * 95) {
        force = true;
        p.warnings << QStringLiteral("The devices differ in size (%1 to %2). Each group can only use as much of every device as its smallest member has.")
                          .arg(humanSize(smallest), humanSize(largest));
    }
    // Two members of one redundancy group on the same physical disk protect against nothing.
    const int groupSize = keyword.isEmpty() ? 1 : pairs ? 2 : devices.size();
    for (int g = 0; groupSize > 1 && g + groupSize <= devices.size(); g += groupSize) {
        QStringList seen;
        for (int i = g; i < g + groupSize; ++i)
            for (const QString &d : rootDisks(t, devices[i]->id)) {
                if (seen.contains(d))
                    p.warnings << QStringLiteral("More than one member of a %1 group is on the physical disk %2. If that disk fails, the group loses them together.")
                                      .arg(keyword, t.node(d)->name);
                seen << d;
            }
    }
    if (ashift == "automatic")
        p.warnings << "With automatic sector size ZFS trusts what the devices report. Many 4 KiB-sector disks claim 512 bytes, "
                      "which hurts performance and cannot be changed after the pool is created.";
    p.confirmToken = name;
    p.confirmPrompt = QStringLiteral("Type the name of the new pool (%1) to confirm that everything on these %2 device(s) may be destroyed:")
                          .arg(name).arg(devices.size());
    if (!p.blockers.isEmpty())
        return;

    QStringList argv{"zpool", "create"};
    if (force) {
        argv << "-f";
        p.warnings << "zpool is told to go ahead (-f) although it would stop to ask, because devices hold existing data or differ in size.";
    }
    if (ashift != "automatic")
        argv << "-o" << "ashift=" + ashift;
    // A pool that should not come back by itself after a restart is kept out of the system's pool cache.
    if (!params.value("remember").toBool(true)) {
        argv << "-o" << "cachefile=none";
        p.changes << "Do not record the pool in the system's pool cache: after a restart it has to be imported by hand";
    }
    if (!mountpoint.isEmpty())
        argv << "-m" << mountpoint;
    argv << name;
    for (int i = 0; i < specs.size(); ++i) {
        if (!keyword.isEmpty() && i % groupSize == 0)
            argv << keyword;
        argv << specs[i];
    }
    p.changes << QStringLiteral("Create pool %1 as %2 over %3 device(s); everything on them is destroyed").arg(name, layout).arg(devices.size());
    p.changes << QStringLiteral("Mount its root filesystem at %1").arg(mountpoint.isEmpty() ? "/" + name : mountpoint);
    p.steps.push_back({"Create the pool", argv, false});
}

static QVector<ParamSpec> createParams(const Topology &t, const QJsonArray &preselected)
{
    return {{"name", "Pool name", "string", ""},
            {"layout", "Layout", "choice", "mirror",
             {"single device or stripe (no redundancy)", "mirror", "striped mirrors (pairs)", "raidz1", "raidz2", "raidz3"}},
            {"devices", "Devices (everything on them is destroyed)", "multi", preselected, poolCandidates(t)},
            {"ashift", "Sector size (ashift)", "choice", "12 (4 KiB, right for almost all disks)",
             {"12 (4 KiB, right for almost all disks)", "13 (8 KiB)", "9 (512 bytes)", "automatic"}},
            {"mountpoint", "Mount point (empty = /<name>)", "string", ""},
            {"remember", "Import this pool automatically at every start", "bool", true}};
}

void poolActions(const Topology &t, const QString &nodeId, QVector<Action> &out)
{
    if (nodeId == "overview:") {
        const bool any = !poolCandidates(t).isEmpty();
        out.push_back({"zpool.create", "meta:discovery", "Create ZFS pool", any,
                       any ? QString() : QStringLiteral("There is no idle disk or partition of at least 64 MiB to build a pool from."),
                       createParams(t, {})});
        return;
    }
    const Node *n = t.node(nodeId);
    if (!n)
        return;
    if (n->kind == "pool") {
        const QString busy = poolBusyReasons(t, *n, nullptr).value(0);
        out.push_back({"zpool.export", n->id, "Export pool", busy.isEmpty(), busy, {}});
        out.push_back({"zpool.rename", n->id, "Rename pool", busy.isEmpty(), busy, {{"name", "New name", "string", ""}}});
        Action destroy{"zpool.destroy", n->id, "Destroy pool", busy.isEmpty(), busy, {}};
        destroy.advanced = true;
        out.push_back(destroy);
    } else if (n->kind == "importable") {
        out.push_back({"zpool.import", n->id, "Import pool", true, {},
                       {{"name", "Import under a different name (optional)", "string", ""},
                        {"altroot", "Mount below this directory instead (optional)", "string", ""},
                        {"readonly", "Import read-only", "bool", false},
                        {"remember", "Import this pool automatically at every start", "bool", true},
                        {"force", "Import even though another system used it last", "bool", false}}});
    } else if (isProvider(*n) && n->kind != "label" && !hasTable(*n) && inUseReasons(t, *n).isEmpty()
               && n->num("size") >= (qint64(64) << 20)) {
        // Offer the pool builder with this device already ticked.
        QJsonArray mine;
        for (const QString &c : poolCandidates(t))
            if (c.section(QStringLiteral(" — "), 0, 0) == n->name)
                mine.append(c);
        out.push_back({"zpool.create", "meta:discovery", "Create ZFS pool with this device", true, {}, createParams(t, mine)});
    }
}

}  // namespace planning
}  // namespace storm
