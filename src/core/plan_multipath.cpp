// GEOM multipath: one device reached over several paths (two HBAs, two SAS
// expander ports). STORM shows it as one device and lets a path be marked
// failed, brought back, or the active one switched.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

bool isMultipath(const Node &n) { return n.kind == "geom" && n.str("class") == "MULTIPATH"; }

QString stateOf(const Node &mp, const QString &path)
{
    for (const QJsonValue &c : mp.attrs.value("components").toArray())
        if (c.toObject().value("name").toString() == path)
            return c.toObject().value("state").toString();
    return {};
}

QStringList paths(const Topology &t, const Node &mp)
{
    QStringList out;
    for (const QString &b : t.below(mp.id))
        out << t.node(b)->name;
    return out;
}

}  // namespace

void planMultipath(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Multipath device %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!isMultipath(n)) {
        p.blockers << "Not a GEOM multipath device.";
        return;
    }
    const QString missing = missingCapability(t, "geom.multipath");
    if (!missing.isEmpty()) {
        p.blockers << "Not available on this system. " + missing;
        return;
    }
    const QString name = n.name.section('/', 1), path = params.value("path").toString();
    const QStringList all = paths(t, n);
    QStringList described;
    for (const QString &m : all)
        described << QStringLiteral("%1 (%2)").arg(m, stateOf(n, m).isEmpty() ? QStringLiteral("state unknown") : stateOf(n, m));
    p.facts.push_back({"Device", QStringLiteral("/dev/%1, %2, state %3").arg(n.name, humanSize(n.num("size")),
                                    n.str("geom.state").isEmpty() ? QStringLiteral("unknown") : n.str("geom.state"))});
    p.facts.push_back({"Paths", described.join(", ")});

    if (op == "gmultipath.rotate") {
        p.title = QStringLiteral("Switch %1 to its next path").arg(n.name);
        int usable = 0;
        for (const QString &m : all)
            usable += stateOf(n, m) != "FAIL" && stateOf(n, m) != "LOST";
        if (usable < 2)
            p.blockers << "There is no other working path to switch to.";
        if (!p.blockers.isEmpty())
            return;
        p.changes << "Make the next working path the active one; reads and writes continue without interruption";
        p.steps.push_back({"Switch the active path", {"gmultipath", "rotate", name}, true});
        return;
    }
    if (!all.contains(path)) {
        p.blockers << QStringLiteral("Choose one of the device's paths: %1.").arg(all.join(", "));
        return;
    }
    if (op == "gmultipath.fail") {
        p.title = QStringLiteral("Mark the path %1 of %2 as failed").arg(path, n.name);
        if (stateOf(n, path) == "FAIL")
            p.blockers << QStringLiteral("%1 is already marked as failed.").arg(path);
        // Taking away the last path takes away the device and everything on it.
        int others = 0;
        for (const QString &m : all)
            others += m != path && stateOf(n, m) != "FAIL" && stateOf(n, m) != "LOST";
        if (others == 0)
            p.blockers << QStringLiteral("%1 is the only working path. Failing it would cut off %2 and everything built on it.").arg(path, n.name);
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Stop using the path through %1; the device carries on over the other path(s)").arg(path);
        p.changes << "Useful before pulling a cable or replacing a controller. The path stays failed until it is restored";
        p.steps.push_back({"Mark the path as failed", {"gmultipath", "fail", name, path}, true});
    } else if (op == "gmultipath.restore") {
        p.title = QStringLiteral("Restore the path %1 of %2").arg(path, n.name);
        p.danger = Danger::Routine;
        if (!stateOf(n, path).isEmpty() && stateOf(n, path) != "FAIL")
            p.blockers << QStringLiteral("%1 is not marked as failed (state: %2).").arg(path, stateOf(n, path));
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Allow the path through %1 to be used again").arg(path);
        p.steps.push_back({"Restore the path", {"gmultipath", "restore", name, path}, true});
    } else {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
}

void multipathActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (!isMultipath(n))
        return;
    const QStringList all = paths(t, n);
    QStringList failed, working;
    for (const QString &m : all)
        (stateOf(n, m) == "FAIL" ? failed : working) << m;
    out.push_back({"gmultipath.fail", n.id, "Mark a path as failed", working.size() > 1,
                   working.size() > 1 ? QString() : QStringLiteral("Only one working path is left; failing it would cut off the device."),
                   {{"path", "Path", "choice", working.value(working.size() - 1), working}}});
    out.push_back({"gmultipath.restore", n.id, "Restore a failed path", !failed.isEmpty(),
                   failed.isEmpty() ? QStringLiteral("No path is marked as failed.") : QString(),
                   {{"path", "Path", "choice", failed.value(0), failed}}});
    out.push_back({"gmultipath.rotate", n.id, "Switch to the next path", working.size() > 1,
                   working.size() > 1 ? QString() : QStringLiteral("There is no other working path to switch to."), {}});
}

}  // namespace planning
}  // namespace storm
