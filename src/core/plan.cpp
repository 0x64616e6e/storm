#include "plan_p.h"



namespace storm {

// ---- JSON ------------------------------------------------------------------

static QJsonArray toArray(const QStringList &l) { return QJsonArray::fromStringList(l); }
static QStringList toList(const QJsonValue &v)
{
    QStringList l;
    for (const QJsonValue &i : v.toArray())
        l << i.toString();
    return l;
}

static QJsonArray exits(const QVector<int> &v)
{
    QJsonArray a;
    for (int i : v)
        a.append(i);
    return a;
}
static QVector<int> exits(const QJsonValue &v)
{
    QVector<int> out;
    for (const QJsonValue &i : v.toArray())
        out << i.toInt();
    return out;
}

QJsonObject Plan::toJson() const
{
    QJsonArray fs, ss;
    for (const Fact &f : facts)
        fs.append(QJsonArray{f.label, f.value});
    for (const Step &s : steps)
        ss.append(QJsonObject{{"description", s.description}, {"argv", toArray(s.argv)}, {"cancelSafe", s.cancelSafe}, {"capture", s.capture}, {"edit", s.edit}, {"stdinBackup", s.stdinBackup}, {"okExits", exits(s.okExits)}, {"stdinSecret", s.stdinSecret}});
    QJsonArray sec;
    for (const SecretPrompt &s : secrets)
        sec.append(QJsonObject{{"name", s.name}, {"prompt", s.prompt}, {"confirm", s.confirm}});
    QJsonObject fp;
    for (auto i = fingerprints.begin(); i != fingerprints.end(); ++i)
        fp[i.key()] = i.value();
    return {{"id", id}, {"op", op}, {"target", target}, {"title", title}, {"params", params},
            {"danger", static_cast<int>(danger)}, {"facts", fs}, {"changes", toArray(changes)},
            {"affected", toArray(affected)}, {"warnings", toArray(warnings)},
            {"blockers", toArray(blockers)}, {"steps", ss}, {"confirmPrompt", confirmPrompt},
            {"confirmToken", confirmToken}, {"preview", preview}, {"secrets", sec}, {"fingerprints", fp}, {"locks", toArray(locks)},
            {"generation", static_cast<qint64>(generation)}, {"requestedBy", requestedBy},
            {"created", created.toString(Qt::ISODate)}};
}

Plan Plan::fromJson(const QJsonObject &o)
{
    Plan p;
    p.id = o["id"].toString();
    p.op = o["op"].toString();
    p.target = o["target"].toString();
    p.title = o["title"].toString();
    p.params = o["params"].toObject();
    p.danger = static_cast<Danger>(o["danger"].toInt());
    for (const QJsonValue &f : o["facts"].toArray())
        p.facts.push_back({f.toArray().at(0).toString(), f.toArray().at(1).toString()});
    p.changes = toList(o["changes"]);
    p.affected = toList(o["affected"]);
    p.warnings = toList(o["warnings"]);
    p.blockers = toList(o["blockers"]);
    for (const QJsonValue &s : o["steps"].toArray())
        p.steps.push_back({s["description"].toString(), toList(s["argv"]), s["cancelSafe"].toBool(true), s["capture"].toString(), s["edit"].toObject(), s["stdinBackup"].toString(), exits(s["okExits"]), s["stdinSecret"].toString()});
    p.confirmPrompt = o["confirmPrompt"].toString();
    p.confirmToken = o["confirmToken"].toString();
    p.preview = o["preview"].toString();
    for (const QJsonValue &s : o["secrets"].toArray())
        p.secrets.push_back({s["name"].toString(), s["prompt"].toString(), s["confirm"].toBool()});
    const QJsonObject fp = o["fingerprints"].toObject();
    for (auto i = fp.begin(); i != fp.end(); ++i)
        p.fingerprints[i.key()] = i.value().toString();
    p.locks = toList(o["locks"]);
    p.generation = static_cast<quint64>(o["generation"].toDouble());
    p.requestedBy = o["requestedBy"].toString();
    p.created = QDateTime::fromString(o["created"].toString(), Qt::ISODate);
    return p;
}

using namespace planning;

// ---- Actions ---------------------------------------------------------------

QVector<Action> actionsFor(const Topology &t, const QString &nodeId)
{
    QVector<Action> out;
    // Actions that belong to the system rather than to one object are offered on the overview.
    if (nodeId == "overview:") {
        out.push_back({"cam.rescan", "meta:discovery", "Look for new storage devices", true, {}, {}});
        poolActions(t, nodeId, out);
        raidActions(t, nodeId, out);
        return out;
    }
    const Node *n = t.node(nodeId);
    if (!n)
        return out;

    auto fstabRemoveAction = [&](const QString &entryId) {
        const Node *e = t.node(entryId);
        const QString why = fstabRemoveObstacle(*e);
        QVector<ParamSpec> change;
        if (e->str("fstype") != "swap")
            change.push_back({"mountpoint", "Mount point (existing directory)", "string", e->str("mountpoint")});
        change.push_back({"options", "Mount options", "string", e->str("options")});
        out.push_back({"fstab.change", entryId, QStringLiteral("Change the /etc/fstab entry for %1").arg(e->name), true, {}, change});
        out.push_back({"fstab.remove", entryId, QStringLiteral("Remove %1 from /etc/fstab").arg(e->name), why.isEmpty(), why, {}});
    };
    auto unmountAction = [&](const QString &mountId) {
        const Node *m = t.node(mountId);
        const QString why = unmountObstacle(t, *m);
        out.push_back({"unmount", mountId, "Unmount " + m->name, why.isEmpty(), why, {}});
        bool hasChildren = false;
        for (const QString &a : t.above(mountId))
            hasChildren = hasChildren || t.node(a)->kind == "mount";
        if (hasChildren && m->name != "/")
            out.push_back({"unmount.tree", mountId, QStringLiteral("Unmount %1 and everything below it").arg(m->name), true, {}, {}});
        // Forcing is for when something will not let go; it is kept apart from the everyday actions.
        Action force{"unmount.force", mountId, "Force unmount " + m->name, why.isEmpty(), why, {}};
        force.advanced = true;
        out.push_back(force);
    };

    if (isProvider(*n)) {
        const QStringList mounted = mountsOf(t, nodeId);
        if (mounted.isEmpty()) {
            const QString why = providerMountObstacle(t, *n);
            out.push_back({"mount", nodeId, "Mount now", why.isEmpty(), why,
                           {{"mountpoint", "Mount point (existing directory)", "string", ""},
                            {"readonly", "Mount read-only", "bool", false}}});
        }
        for (const QString &m : mounted)
            unmountAction(m);
        if (n->attrs.value("table").isObject()) {
            const QString why = tableObstacle(t, *n);
            out.push_back({"gpart.destroy", nodeId, "Destroy partition table", why.isEmpty(), why, {}});
            out.push_back({"gpart.backup", nodeId, "Save partition table", true, {}, {}});
            if (n->attrs.value("table").toObject().value("state").toString() == "CORRUPT")
                out.push_back({"gpart.recover", nodeId, "Repair partition table", true, {}, {}});
        } else if (n->kind == "disk" || n->kind == "geom" || n->str("type") == "freebsd") {
            const QString why = tableCreateObstacle(t, *n);
            out.push_back({"gpart.create", nodeId, "Create partition table", why.isEmpty(), why,
                           {{"scheme", "Scheme", "choice", "GPT", {"GPT", "MBR", "BSD"}}}});
        }
        const QStringList saved = backupsFor(t, *n);
        if (!saved.isEmpty()) {
            const QString why = inUseReasonFor(t, *n);
            out.push_back({"gpart.restore", nodeId, "Restore saved partition table", why.isEmpty(), why,
                           {{"backup", "Saved table (newest first)", "choice", saved.first(), saved}}});
        }
        partitionActions(t, *n, out);
        formatActions(t, *n, out);
        maintenanceActions(t, *n, out);
        trimActions(t, *n, out);
        deviceActions(t, *n, out);
        bootActions(t, *n, out);
        glabelActions(t, *n, out);
        geliActions(t, *n, out);
        multipathActions(t, *n, out);
        const QStringList entries = fstabOf(t, nodeId);
        const QString content = contentOf(t, nodeId);
        if (entries.isEmpty() && (!content.isEmpty() || !n->attrs.value("table").isObject())) {
            const QString why = fstabAddObstacle(t, *n);
            if (content == "swap")
                out.push_back({"fstab.add", nodeId, "Use as swap at boot (add to /etc/fstab)", why.isEmpty(), why, {}});
            else
                out.push_back({"fstab.add", nodeId, "Mount at boot (add to /etc/fstab)", why.isEmpty(), why,
                               {{"mountpoint", "Mount point (existing directory)", "string", ""},
                                {"options", "Mount options", "string", "rw"}}});
        }
        for (const QString &e : entries)
            fstabRemoveAction(e);
    } else if (n->kind == "fstab") {
        fstabRemoveAction(nodeId);
    } else if (n->kind == "dataset") {
        for (const QString &e : fstabOf(t, nodeId))
            fstabRemoveAction(e);
        if (n->str("mounted") == "yes") {
            for (const QString &m : mountsOf(t, nodeId))
                unmountAction(m);
        } else if (n->str("type") == "filesystem") {
            const QString why = datasetMountObstacle(*n);
            out.push_back({"mount", nodeId, "Mount now", why.isEmpty(), why, {}});
        }
        out.push_back({"zfs.snapshot", nodeId, "Create snapshot", true, {},
                       {{"name", "Snapshot name", "string", "@timestamp"},
                        {"recursive", "Include all descendant datasets", "bool", false}}});
        datasetActions(t, *n, out);
        propertyActions(*n, out);
    } else if (n->kind == "mount") {
        unmountAction(nodeId);
    } else if (n->kind == "pool") {
        const QString why = scrubObstacle(*n);
        out.push_back({"zpool.scrub", nodeId, "Start scrub", why.isEmpty(), why, {}});
        poolMaintenanceActions(t, *n, out);
    }
    poolActions(t, nodeId, out);
    vdevActions(t, nodeId, out);
    raidActions(t, nodeId, out);
    if (n->kind == "snapshot")
        snapshotActions(t, *n, out);
    return out;
}

// ---- Planning --------------------------------------------------------------

Plan makePlan(const Topology &t, const QString &op, const QString &target,
              const QJsonObject &params, const PlanContext &ctx)
{
    Plan p;
    p.op = op;
    p.target = target;
    p.params = params;
    const Node *n = t.node(target);
    if (!n) {
        p.title = op;
        p.blockers << QStringLiteral("%1 no longer exists.").arg(target);
        return p;
    }
    const Format *format = formatFor(op);
    if (format) planFormat(t, *n, *format, params, ctx, p);
    else if (op == "mount") planMount(t, *n, params, ctx, p);
    else if (op == "unmount" || op == "unmount.tree" || op == "unmount.force") planUnmount(t, *n, op, ctx, p);
    else if (op == "zfs.snapshot") planSnapshot(t, *n, params, p);
    else if (op == "zpool.scrub") planScrub(*n, p);
    else if (op == "zfs.create" || op == "zfs.create.volume") planDatasetCreate(t, *n, op, params, p);
    else if (op == "zfs.rollback" || op == "zfs.clone" || op == "zfs.hold" || op == "zfs.release" || op == "zfs.snapshot.destroy")
        planSnapshot(t, *n, op, params, ctx, p);
    else if (op == "zfs.rename") planDatasetRename(t, *n, params, ctx, p);
    else if (op == "zfs.set" || op == "zfs.inherit") planDatasetProperty(t, *n, op, params, ctx, p);
    else if (op == "zfs.promote") planDatasetPromote(t, *n, p);
    else if (op == "zfs.loadkey" || op == "zfs.unloadkey" || op == "zfs.changekey") planDatasetKey(t, *n, op, params, ctx, p);
    else if (op == "zfs.destroy") planDatasetDestroy(t, *n, ctx, p);
    else if (op.startsWith("glabel.")) planGlabel(t, *n, op, params, p);
    else if (op.startsWith("geli.")) planGeli(t, *n, op, params, p);
    else if (op.startsWith("gmultipath.")) planMultipath(t, *n, op, params, p);
    else if (op == "graid.create") planRaidCreate(t, params, p);
    else if (op == "graid.destroy" || op.startsWith("gmirror.")) planRaid(t, *n, op, params, p);
    else if (op.startsWith("vdev.")) planVdev(t, *n, op, params, p);
    else if (op.startsWith("zpool.scrub.") || op.startsWith("zpool.trim") || op == "zpool.set" || op == "zpool.upgrade")
        planPoolMaintenance(t, *n, op, params, p);
    else if (op == "zpool.export") planPoolExport(t, *n, ctx, p);
    else if (op == "zpool.destroy") planPoolDestroy(t, *n, ctx, p);
    else if (op == "zpool.rename") planPoolRename(t, *n, params, ctx, p);
    else if (op == "zpool.import") planPoolImport(t, *n, params, ctx, p);
    else if (op == "zpool.create") planPoolCreate(t, params, p);
    else if (op == "gpart.destroy") planDestroyTable(t, *n, p);
    else if (op == "gpart.create") planCreateTable(t, *n, params, p);
    else if (op == "gpart.backup") planBackupTable(*n, p);
    else if (op == "gpart.restore") planRestoreTable(t, *n, params, p);
    else if (op == "gpart.recover") planRecoverTable(*n, p);
    else if (op == "gpart.add") planAddPartition(t, *n, params, p);
    else if (op == "gpart.delete") planDeletePartition(t, *n, p);
    else if (op == "gpart.resize") planResizePartition(t, *n, params, p);
    else if (op == "gpart.modify") planModifyPartition(t, *n, params, p);
    else if (op == "fs.check") planFsCheck(t, *n, params, p);
    else if (op == "fs.label") planFsLabel(t, *n, params, p);
    else if (op == "ufs.grow") planUfsGrow(t, *n, p);
    else if (op == "gpart.bootcode") planBootcode(t, *n, params, p);
    else if (op == "efi.loader") planEfiLoader(t, *n, params, p);
    else if (op == "zpool.bootcode") planPoolBootcode(t, *n, p);
    else if (op == "gpart.attribute") planPartitionAttribute(t, *n, params, p);
    else if (op == "cam.rescan") planCamRescan(p);
    else if (op == "cam.reprobe") planCamReprobe(*n, p);
    else if (op == "disk.standby") planDiskStandby(t, *n, p);
    else if (op == "disk.start") planDiskStart(*n, p);
    else if (op == "disk.eject") planDiskEject(t, *n, p);
    else if (op == "trim.device") planTrimDevice(t, *n, p);
    else if (op == "trim.free") planTrimFree(t, *n, params, p);
    else if (op == "ufs.trimfree") planUfsTrimFree(t, *n, p);
    else if (op == "ufs.tune") planUfsTune(t, *n, params, p);
    else if (op == "ext.resize") planExtResize(t, *n, params, p);
    else if (op == "swap.on") planSwapOn(t, *n, params, p);
    else if (op == "swap.off") planSwapOff(t, *n, p);
    else if (op == "fstab.add") planFstabAdd(t, *n, params, ctx, p);
    else if (op == "fstab.remove") planFstabRemove(*n, p);
    else if (op == "fstab.change") planFstabChange(t, *n, params, ctx, p);
    else {
        p.title = op;
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }

    // Everything the target is built on is pinned and locked.
    QStringList pinned = t.allBelow(target);
    pinned.prepend(target);
    for (const QString &id : pinned) {
        p.fingerprints[id] = t.fingerprint(id);
        const QString k = t.node(id)->kind;
        if (id == target || k == "disk" || k == "pool")
            p.locks << id;
    }
    return p;
}

QString validatePlan(const Plan &reviewed, const Topology &fresh, const PlanContext &ctx)
{
    const Plan now = makePlan(fresh, reviewed.op, reviewed.target, reviewed.params, ctx);
    if (!now.blockers.isEmpty())
        return "No longer possible: " + now.blockers.join(' ');
    for (auto i = reviewed.fingerprints.begin(); i != reviewed.fingerprints.end(); ++i)
        if (now.fingerprints.value(i.key()) != i.value())
            return QStringLiteral("%1 changed after the plan was reviewed. Review a new plan.").arg(i.key());
    if (now.fingerprints.size() != reviewed.fingerprints.size())
        return "The storage stack under the target changed after the plan was reviewed.";
    if (now.preview != reviewed.preview)
        return "The exact change to be written is different from the one that was reviewed.";
    if (now.confirmToken != reviewed.confirmToken)
        return "The device identity changed after the plan was reviewed.";
    if (now.affected != reviewed.affected)
        return "The set of affected objects changed after the plan was reviewed.";
    if (now.steps.size() != reviewed.steps.size())
        return "The required commands changed after the plan was reviewed.";
    for (int i = 0; i < now.steps.size(); ++i)
        if (now.steps[i].argv != reviewed.steps[i].argv || now.steps[i].edit != reviewed.steps[i].edit
            || now.steps[i].stdinBackup != reviewed.steps[i].stdinBackup || now.steps[i].stdinSecret != reviewed.steps[i].stdinSecret)
            return "The required commands changed after the plan was reviewed.";
    return {};
}

}  // namespace storm
