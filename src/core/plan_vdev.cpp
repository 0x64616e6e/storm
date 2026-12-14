// Changes to the devices a pool is made of: take one offline and bring it
// back, clear error counters, replace a device, widen or narrow a mirror, add
// devices to a pool, and remove auxiliary ones. Devices are named to zpool by
// their vdev guid, which keeps working when the device itself has vanished.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

struct Vdev {
    const Node *node = nullptr, *pool = nullptr, *parent = nullptr;  // parent is null for a top-level vdev
    QVector<const Node *> siblings;                                  // other members of the same group
    bool leaf = false;
    QString poolName, cls;
};

Vdev describe(const Topology &t, const Node &n)
{
    Vdev v;
    if (n.kind != "vdev")
        return v;
    v.node = &n;
    v.poolName = n.name.section('/', 0, 0);
    v.pool = t.node("pool:" + v.poolName);
    v.cls = n.str("class");
    v.leaf = true;
    for (const QString &b : t.below(n.id))
        if (t.node(b)->kind == "vdev")
            v.leaf = false;
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "vdev")
            v.parent = t.node(a);
    if (v.parent)
        for (const QString &s : t.below(v.parent->id))
            if (t.node(s)->kind == "vdev" && s != n.id)
                v.siblings << t.node(s);
    return v;
}

bool healthy(const Node &vdev) { return vdev.str("state") == "ONLINE"; }

// How many members a group can lose and keep the data: 0 for a lone device.
int tolerance(const Vdev &v)
{
    if (!v.parent)
        return 0;
    const QString type = v.parent->str("type");
    if (type == "mirror" || type == "replacing" || type == "spare")
        return v.siblings.size();  // all but one
    if (type.startsWith("raidz"))
        return qMax(1, type.mid(5).toInt());
    return 0;
}

// Why this device cannot be taken away without losing the pool's data; empty when it can.
QString removalObstacle(const Vdev &v)
{
    if (v.cls == "cache" || v.cls == "spares" || v.cls == "spare" || v.cls == "l2cache")
        return {};  // holds nothing the pool depends on
    int alreadyDown = 0;
    for (const Node *s : v.siblings)
        alreadyDown += !healthy(*s);
    if (alreadyDown + 1 > tolerance(v))
        return v.parent ? QStringList{QStringLiteral("%1 can only lose %2 of its devices and %3 already not healthy; without %4 the pool's data would be unavailable.")
                                          .arg(v.parent->str("label")).arg(tolerance(v)).arg(alreadyDown == 0 ? "none are" : QString::number(alreadyDown) + (alreadyDown == 1 ? " is" : " are"),
                                               v.node->str("label"))}.first()
                        : QStringLiteral("%1 is the only copy of its part of the pool: there is no redundancy to fall back on.").arg(v.node->str("label"));
    return {};
}

// Why a top-level device that holds pool data cannot be removed; empty when it can.
// The rules are those of zpool-remove(8).
QString dataRemovalObstacle(const Topology &t, const Vdev &v)
{
    const QString type = v.node->str("type");
    if (type != "disk" && type != "file" && type != "mirror")
        return QStringLiteral("ZFS can remove single devices and mirrors from a pool, not a %1 group.").arg(type);
    qint64 othersFree = 0;
    int others = 0;
    for (const QString &id : t.below(v.pool->id)) {
        const Node *o = t.node(id);
        if (o->kind != "vdev")
            continue;
        const QString otype = o->str("type"), ocls = o->str("class");
        if (otype.startsWith("raidz") || otype.startsWith("draid"))
            return QStringLiteral("Pool %1 has a %2 group. ZFS cannot remove data devices from a pool that contains raidz or draid.")
                .arg(v.poolName, o->str("label"));
        if (ocls != "normal" && ocls != "special" && ocls != "dedup")
            continue;
        if (o->str("configured_ashift") != v.node->str("configured_ashift"))
            return QStringLiteral("%1 uses a different sector size (ashift %2) from %3 (ashift %4). ZFS only removes data devices when all of them match.")
                .arg(o->str("label"), o->str("configured_ashift"), v.node->str("label"), v.node->str("configured_ashift"));
        if (o->id == v.node->id || ocls != v.cls)
            continue;
        ++others;
        othersFree += o->num("total_space") - o->num("alloc_space");
    }
    if (others == 0)
        return v.cls == "normal" ? QStringLiteral("%1 is the pool's only data device; there is nowhere to move its data.").arg(v.node->str("label"))
                                 : QStringLiteral("%1 is the pool's only %2 device. Removing it is possible in ZFS but moves its contents onto the ordinary "
                                                  "data devices; STORM does not do that.").arg(v.node->str("label"), v.cls);
    if (!healthy(*v.node))
        return QStringLiteral("%1 is not healthy (%2). Its data has to be readable to be moved; replace it instead.").arg(v.node->str("label"), v.node->str("state"));
    if (!v.node->attrs.contains("alloc_space"))
        return QStringLiteral("How much data is on %1 is not known.").arg(v.node->str("label"));
    if (v.node->num("alloc_space") > othersFree)
        return QStringLiteral("%1 holds %2, and the other devices have only %3 free.")
            .arg(v.node->str("label"), humanSize(v.node->num("alloc_space")), humanSize(othersFree));
    return {};
}

// Devices a pool could take: idle, whole, and at least as large as `atLeast`.
QStringList candidatesOfSize(const Topology &t, qint64 atLeast)
{
    QStringList out;
    for (const QString &c : poolCandidates(t)) {
        const Node *n = candidateDevice(t, c);
        if (n && n->num("size") >= atLeast)
            out << c;
    }
    return out;
}

qint64 backingSize(const Topology &t, const Node &leaf)
{
    for (const QString &b : t.below(leaf.id))
        if (t.node(b)->kind != "vdev")
            return t.node(b)->num("size");
    return 0;
}

// Adds a new device to the plan: what is on it, that it is idle, and its typed serial.
// Returns false (with blockers set) when the device cannot be used.
bool takeNewDevice(const Topology &t, const QString &choice, qint64 atLeast, Plan &p, QStringList *argv)
{
    const Node *dev = candidateDevice(t, choice);
    if (!dev) {
        p.blockers << "Choose the device to use.";
        return false;
    }
    guardDestructive(t, *dev, p);  // everything on the new device is overwritten
    if (dev->num("size") < atLeast)
        p.blockers << QStringLiteral("%1 (%2) is smaller than the device it would stand in for (%3).")
                          .arg(dev->name, humanSize(dev->num("size")), humanSize(atLeast));
    QStringList pinned = t.allBelow(dev->id);
    pinned.prepend(dev->id);
    for (const QString &id : pinned)
        p.fingerprints[id] = t.fingerprint(id);
    p.locks << dev->id << rootDisks(t, dev->id);
    p.affected << dev->name;
    if (!contentOf(t, dev->id).isEmpty())
        *argv << "-f";  // zpool would stop to ask about the data this plan already covers
    return p.blockers.isEmpty();
}

}  // namespace

void planVdev(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p)
{
    p.danger = Danger::Caution;

    // ---- On a pool ----
    if (op == "vdev.add" || (op == "vdev.clear" && n.kind == "pool")) {
        if (n.kind != "pool") {
            p.title = "Add devices to a pool";
            p.blockers << "Not a ZFS pool.";
            return;
        }
        p.locks << n.id;
        if (op == "vdev.clear") {
            p.title = QStringLiteral("Clear the error counters of pool %1").arg(n.name);
            p.danger = Danger::Routine;
            p.changes << "Reset the read, write and checksum error counts of every device in the pool to zero";
            p.warnings << "This does not repair anything. If errors keep appearing, a device or its cabling is failing.";
            p.steps.push_back({"Clear the error counters", {"zpool", "clear", n.name}, true});
            return;
        }
        const QString role = params.value("role").toString(), layout = params.value("layout").toString();
        p.title = QStringLiteral("Add devices to pool %1").arg(n.name);
        p.danger = Danger::Destructive;
        static const QHash<QString, QString> roles{{"more storage (data)", ""}, {"log (separate intent log)", "log"},
                                                   {"cache (L2ARC)", "cache"}, {"special (metadata)", "special"}, {"spare (hot spare)", "spare"}};
        static const QHash<QString, QPair<QString, int>> layouts{{"single", {"", 1}}, {"mirror", {"mirror", 2}},
                                                                 {"raidz1", {"raidz1", 3}}, {"raidz2", {"raidz2", 4}}, {"raidz3", {"raidz3", 5}}};
        if (!roles.contains(role) || !layouts.contains(layout)) {
            p.blockers << "Choose what the devices are for and how they are grouped.";
            return;
        }
        const QString keyword = roles.value(role), group = layouts.value(layout).first;
        if ((keyword == "cache" || keyword == "spare") && !group.isEmpty())
            p.blockers << QStringLiteral("%1 devices are always added singly; choose the single layout.").arg(keyword);
        if (keyword == "log" && group.startsWith("raidz"))
            p.blockers << "A log can be a single device or a mirror, not raidz.";
        QStringList argv{"zpool", "add"};
        QStringList devs;
        const QJsonArray chosen = params.value("devices").toArray();
        if (chosen.size() < layouts.value(layout).second)
            p.blockers << QStringLiteral("%1 needs at least %2 device(s); %3 selected.").arg(layout).arg(layouts.value(layout).second).arg(chosen.size());
        bool force = false;
        for (const QJsonValue &c : chosen) {
            QStringList flag;
            Plan sub;  // collect per-device facts and blockers without duplicating the pool's
            if (!takeNewDevice(t, c.toString(), 0, sub, &flag)) {
                p.blockers << sub.blockers;
                continue;
            }
            const Node *dev = candidateDevice(t, c.toString());
            if (devs.contains("/dev/" + dev->name)) {
                p.blockers << QStringLiteral("%1 is listed twice.").arg(dev->name);
                continue;
            }
            devs << "/dev/" + dev->name;
            force = force || !flag.isEmpty();
            for (const Fact &f : sub.facts)
                p.facts.push_back({dev->name + " · " + f.label, f.value});
            for (auto i = sub.fingerprints.begin(); i != sub.fingerprints.end(); ++i)
                p.fingerprints[i.key()] = i.value();
            p.locks << sub.locks;
            p.affected << dev->name;
        }
        // Data vdevs must match the redundancy the pool already has; a lone disk added to a
        // raidz or mirror pool cannot be taken out again and puts the whole pool at its mercy.
        if (keyword.isEmpty()) {
            QStringList existing;
            for (const QString &v : t.below(n.id)) {
                const Node *top = t.node(v);
                if (top->kind == "vdev" && top->str("class") == "normal") {
                    const QString type = top->str("type");
                    existing << (type == "disk" || type == "file" ? QStringLiteral("single") : type);
                }
            }
            existing.removeDuplicates();
            if (!existing.isEmpty() && !existing.contains(layout))
                p.blockers << QStringLiteral("Pool %1 stores its data on %2 vdevs. Adding a %3 vdev would give part of the pool different "
                                             "protection, so ZFS refuses it and so does STORM. Choose the %2 layout.")
                                  .arg(n.name, existing.join(" and "), layout);
            p.warnings << "Storage added to a pool generally cannot be removed again. Check the devices and the layout before going on.";
        }
        if (keyword == "special" && group.isEmpty())
            p.warnings << "A special vdev holds the pool's metadata. Without redundancy, losing this one device loses the whole pool.";
        if (keyword == "log" && group.isEmpty())
            p.warnings << "An unmirrored log device can lose the last few seconds of synchronous writes if it fails during a crash.";
        p.confirmToken = n.name;
        p.confirmPrompt = QStringLiteral("Type the name of the pool (%1) to confirm that everything on the added device(s) may be destroyed:").arg(n.name);
        if (!p.blockers.isEmpty())
            return;
        if (force)
            argv << "-f";
        argv << n.name;
        if (!keyword.isEmpty())
            argv << keyword;
        if (!group.isEmpty())
            argv << group;
        argv << devs;
        p.changes << QStringLiteral("Add %1 device(s) to %2 as %3%4; everything on them is destroyed")
                         .arg(devs.size()).arg(n.name, role, group.isEmpty() ? QString() : " in one " + group + " group");
        p.steps.push_back({"Add the devices", argv, false});
        return;
    }

    // ---- On one device of a pool ----
    const Vdev v = describe(t, n);
    p.title = QStringLiteral("Change a pool device");
    if (!v.node || !v.pool) {
        p.blockers << "Not a device of an imported ZFS pool.";
        return;
    }
    const QString label = n.str("label"), pool = v.poolName, guid = n.str("guid");
    p.locks << v.pool->id;
    p.facts.push_back({"Pool", QStringLiteral("%1 — %2").arg(pool, v.pool->str("state"))});
    p.facts.push_back({"Device", QStringLiteral("%1 (%2, %3)%4").arg(label, n.str("type"), n.str("state"),
                                                                    v.parent ? QStringLiteral(", member of %1").arg(v.parent->str("label")) : QString())});
    p.fingerprints[v.pool->id] = t.fingerprint(v.pool->id);

    if (op == "vdev.clear") {
        p.title = QStringLiteral("Clear the error counters of %1").arg(label);
        p.danger = Danger::Routine;
        p.changes << QStringLiteral("Reset the read, write and checksum error counts of %1 to zero").arg(label);
        p.warnings << "This does not repair anything. If errors keep appearing, the device or its cabling is failing.";
        p.steps.push_back({"Clear the error counters", {"zpool", "clear", pool, guid}, true});
    } else if (op == "vdev.offline") {
        p.title = QStringLiteral("Take %1 offline in pool %2").arg(label, pool);
        if (!v.leaf)
            p.blockers << "Only an individual device can be taken offline, not a whole group.";
        else if (n.str("state") == "OFFLINE")
            p.blockers << QStringLiteral("%1 is already offline.").arg(label);
        else if (const QString why = removalObstacle(v); !why.isEmpty())
            p.blockers << why;
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Stop using %1; the pool keeps running on its other devices, with less redundancy").arg(label);
        p.changes << "It stays offline across restarts until it is brought online again, and is then resilvered";
        p.steps.push_back({"Take the device offline", {"zpool", "offline", pool, guid}, true});
    } else if (op == "vdev.online") {
        p.title = QStringLiteral("Bring %1 online in pool %2").arg(label, pool);
        p.danger = Danger::Routine;
        if (!v.leaf)
            p.blockers << "Only an individual device can be brought online.";
        else if (healthy(n))
            p.blockers << QStringLiteral("%1 is already online.").arg(label);
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Start using %1 again; ZFS copies over whatever it missed (a resilver)").arg(label);
        p.steps.push_back({"Bring the device online", {"zpool", "online", pool, guid}, true});
    } else if (op == "vdev.detach") {
        p.title = QStringLiteral("Detach %1 from pool %2").arg(label, pool);
        const QString parentType = v.parent ? v.parent->str("type") : QString();
        if (!v.leaf || (parentType != "mirror" && parentType != "replacing" && parentType != "spare"))
            p.blockers << "Only a member of a mirror can be detached. Devices in raidz or lone devices have to be replaced instead.";
        else if (const QString why = removalObstacle(v); !why.isEmpty())
            p.blockers << why;
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Remove %1 from %2 for good; it stops being part of the pool").arg(label, v.parent->str("label"));
        if (v.siblings.size() == 1)
            p.warnings << QStringLiteral("%1 is left with a single device: that part of the pool has no redundancy any more.").arg(v.parent->str("label"));
        p.warnings << "The detached device cannot simply be put back; attaching it again copies everything onto it from scratch.";
        p.steps.push_back({"Detach the device", {"zpool", "detach", pool, guid}, false});
    } else if (op == "vdev.remove") {
        p.title = QStringLiteral("Remove %1 from pool %2").arg(label, pool);
        const bool aux = v.cls == "cache" || v.cls == "l2cache" || v.cls == "logs" || v.cls == "log" || v.cls == "spares" || v.cls == "spare";
        if (v.parent) {
            p.blockers << QStringLiteral("%1 is part of %2; remove that group as a whole, or detach this device from it.").arg(label, v.parent->str("label"));
            return;
        }
        if (aux) {
            p.changes << QStringLiteral("Take the %1 device %2 out of the pool; no pool data is lost").arg(v.cls, label);
            p.steps.push_back({"Remove the device", {"zpool", "remove", pool, guid}, false});
            return;
        }
        // A device that holds pool data: ZFS first copies what is on it to the rest of the pool.
        const QString why = dataRemovalObstacle(t, v);
        if (!why.isEmpty()) {
            p.blockers << why;
            return;
        }
        p.danger = Danger::Destructive;
        p.confirmToken = pool;
        p.facts.push_back({"Data on it now", humanSize(n.num("alloc_space"))});
        p.changes << QStringLiteral("Copy the %1 stored on %2 onto the other devices of pool %3, then take it out of the pool")
                         .arg(humanSize(n.num("alloc_space")), label, pool);
        p.changes << QStringLiteral("The pool becomes smaller by %1").arg(humanSize(n.num("total_space")));
        p.changes << "The copying runs in the background and can take hours; the pool stays usable, and its status shows the progress";
        p.warnings << "The pool keeps a permanent table that redirects reads of the moved data. It costs a little memory for as long as the pool exists.";
        p.warnings << QStringLiteral("Afterwards %1 is no longer part of the pool, and what is on it is not usable on its own.").arg(label);
        p.steps.push_back({"Start removing the device", {"zpool", "remove", pool, guid}, false});
    } else if (op == "vdev.replace" || op == "vdev.attach") {
        const bool replace = op == "vdev.replace";
        p.title = replace ? QStringLiteral("Replace %1 in pool %2").arg(label, pool) : QStringLiteral("Attach a mirror device to %1 in pool %2").arg(label, pool);
        p.danger = Danger::Destructive;
        const QString parentType = v.parent ? v.parent->str("type") : QString();
        if (!v.leaf)
            p.blockers << "Choose an individual device, not a group.";
        else if (!replace && parentType.startsWith("raidz"))
            p.blockers << "A raidz group cannot be widened here; attaching makes or widens a mirror.";
        else if (!replace && (v.cls == "cache" || v.cls == "l2cache" || v.cls == "spares" || v.cls == "spare"))
            p.blockers << "Cache and spare devices are not mirrored.";
        if (!p.blockers.isEmpty())
            return;
        QStringList flag;
        if (!takeNewDevice(t, params.value("device").toString(), backingSize(t, n), p, &flag))
            return;
        const Node *dev = candidateDevice(t, params.value("device").toString());
        QStringList argv{"zpool", replace ? "replace" : "attach"};
        argv << flag << pool << guid << "/dev/" + dev->name;
        if (replace) {
            p.changes << QStringLiteral("Copy everything %1 holds onto %2 (a resilver), then drop %1 from the pool").arg(label, dev->name);
            p.changes << QStringLiteral("Everything on %1 now is destroyed").arg(dev->name);
            p.warnings << "Until the resilver finishes, the pool has the redundancy it has now, or less if the old device is already failing.";
        } else {
            p.changes << QStringLiteral("Make %1 a mirror of %2 by copying everything onto it (a resilver)").arg(dev->name, label);
            p.changes << QStringLiteral("Everything on %1 now is destroyed").arg(dev->name);
        }
        p.changes << "The pool stays usable while the copy runs; its progress shows on the pool's Health tab";
        p.steps.push_back({replace ? "Start the replacement" : "Attach the device", argv, false});
    } else {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
}

void vdevActions(const Topology &t, const QString &nodeId, QVector<Action> &out)
{
    const Node *n = t.node(nodeId);
    if (!n)
        return;
    if (n->kind == "pool") {
        const QStringList candidates = poolCandidates(t);
        out.push_back({"vdev.add", n->id, "Add devices to pool", !candidates.isEmpty(),
                       candidates.isEmpty() ? QStringLiteral("There is no idle disk or partition of at least 64 MiB to add.") : QString(),
                       {{"role", "Use them as", "choice", "more storage (data)",
                         {"more storage (data)", "log (separate intent log)", "cache (L2ARC)", "special (metadata)", "spare (hot spare)"}},
                        {"layout", "Grouped as", "choice", "mirror", {"single", "mirror", "raidz1", "raidz2", "raidz3"}},
                        {"devices", "Devices (everything on them is destroyed)", "multi", QJsonArray(), candidates}}});
        out.push_back({"vdev.clear", n->id, "Clear error counters", true, {}, {}});
        return;
    }
    const Vdev v = describe(t, *n);
    if (!v.node || !v.pool)
        return;
    const bool errors = n->num("read_errors") + n->num("write_errors") + n->num("checksum_errors") > 0;
    out.push_back({"vdev.clear", n->id, "Clear error counters", errors, errors ? QString() : QStringLiteral("%1 has no errors recorded.").arg(n->str("label")), {}});
    if (!v.leaf) {
        // A whole mirror at the top of the pool can be taken out; raidz groups cannot.
        if (!v.parent && n->str("type") == "mirror") {
            const bool log = v.cls == "logs" || v.cls == "log";
            const QString why = log ? QString() : dataRemovalObstacle(t, v);
            Action remove{"vdev.remove", n->id, log ? "Remove from pool" : "Remove from pool (moves its data to the other devices)", why.isEmpty(), why, {}};
            remove.advanced = !log;
            out.push_back(remove);
        }
        return;
    }
    const bool aux = v.cls == "cache" || v.cls == "l2cache" || v.cls == "spares" || v.cls == "spare";
    const QString parentType = v.parent ? v.parent->str("type") : QString();
    if (healthy(*n)) {
        const QString why = removalObstacle(v);
        out.push_back({"vdev.offline", n->id, "Take offline", why.isEmpty(), why, {}});
    } else {
        out.push_back({"vdev.online", n->id, "Bring online", true, {}, {}});
    }
    const QStringList fits = candidatesOfSize(t, backingSize(t, *n));
    const QString none = fits.isEmpty() ? QStringLiteral("There is no idle device at least as large as %1.").arg(n->str("label")) : QString();
    const QVector<ParamSpec> pick{{"device", "New device (everything on it is destroyed)", "choice", fits.value(0), fits}};
    out.push_back({"vdev.replace", n->id, "Replace with another device", none.isEmpty(), none, pick});
    if (!aux && !parentType.startsWith("raidz"))
        out.push_back({"vdev.attach", n->id, v.parent ? "Add another mirror device" : "Mirror this device", none.isEmpty(), none, pick});
    if (parentType == "mirror" || parentType == "replacing" || parentType == "spare") {
        const QString why = removalObstacle(v);
        Action detach{"vdev.detach", n->id, "Detach from mirror", why.isEmpty(), why, {}};
        detach.advanced = true;
        out.push_back(detach);
    }
    if (!v.parent && (aux || v.cls == "logs" || v.cls == "log")) {
        out.push_back({"vdev.remove", n->id, "Remove from pool", true, {}, {}});
    } else if (!v.parent) {
        const QString why = dataRemovalObstacle(t, v);
        Action remove{"vdev.remove", n->id, "Remove from pool (moves its data to the other devices)", why.isEmpty(), why, {}};
        remove.advanced = true;
        out.push_back(remove);
    }
}

}  // namespace planning
}  // namespace storm
