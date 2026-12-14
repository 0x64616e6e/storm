// GEOM labels made with glabel(8): a name stored in the last sector of a
// provider, which then also appears as /dev/label/<name>. Labels that come
// from a partition table (gpt/...) or a filesystem (ufs/..., msdosfs/...) are
// changed where they live, not here.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

const char *kPrefix = "label/";

QString nameObstacle(const Topology &t, const QString &name)
{
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.-]{0,14}$"));
    if (!ok.match(name).hasMatch())
        return "A label is at most 15 characters: letters, digits and _ . -";
    if (t.contains("label:" + QString(kPrefix) + name))
        return QStringLiteral("The label '%1' is already in use; /dev/label/%1 would be ambiguous.").arg(name);
    return {};
}

// The glabel label on a provider, if it has one.
const Node *manualLabelOf(const Topology &t, const Node &n)
{
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "label" && t.node(a)->name.startsWith(kPrefix))
            return t.node(a);
    return nullptr;
}

QString labelObstacle(const Topology &t, const Node &n)
{
    if (const Node *have = manualLabelOf(t, n))
        return QStringLiteral("%1 already has the label %2; rename or remove that one.").arg(n.name, have->name.mid(int(qstrlen(kPrefix))));
    if (hasTable(n))
        return QStringLiteral("%1 holds a partition table, and a GPT keeps its backup copy in the last sector, exactly where a label is stored. "
                              "Label its partitions instead.").arg(n.name);
    // What is using the device right now is the more direct answer than what happens to be stored on it.
    const QString busy = inUseReasons(t, n).value(0);
    if (!busy.isEmpty())
        return busy;
    const QString content = contentOf(t, n.id);
    if (!content.isEmpty())
        return QStringLiteral("%1 already contains %2, which may be using its last sector. Label a device first, then create the "
                              "filesystem on /dev/label/<name>.").arg(n.name, content);
    return inUseReasons(t, n).value(0);
}

// What keeps a label from being taken away: something refers to the device by that name.
QStringList labelBusyReasons(const Topology &t, const Node &label)
{
    QStringList why = inUseReasons(t, label);
    for (const QString &a : t.above(label.id))
        if (t.node(a)->kind == "fstab")
            why << QStringLiteral("/etc/fstab refers to /dev/%1 (%2). Remove or change that entry first.").arg(label.name, t.node(a)->name);
    return why;
}

const Node *underlying(const Topology &t, const Node &label)
{
    for (const QString &b : t.below(label.id))
        return t.node(b);
    return nullptr;
}

}  // namespace

void planGlabel(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p)
{
    const QString name = params.value("name").toString().trimmed();
    p.danger = Danger::Caution;
    if (op == "glabel.label") {
        p.title = QStringLiteral("Label %1 as %2").arg(n.name, name.isEmpty() ? QStringLiteral("…") : name);
        if (!isProvider(n) || n.kind == "label") {
            p.blockers << "Choose a disk, a partition or another GEOM provider.";
            return;
        }
        const QString why = labelObstacle(t, n);
        if (!why.isEmpty())
            p.blockers << why;
        const QString bad = nameObstacle(t, name);
        if (!bad.isEmpty())
            p.blockers << bad;
        describeBacking(t, n.id, p);
        if (n.kind == "partition" && n.str("scheme") == "GPT")
            p.warnings << "A GPT partition already has room for a label in the partition table, which costs no space and is not "
                          "at risk of being overwritten. 'Change type or label' sets that one.";
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Write the label \"%1\" into the last sector of %2").arg(name, n.name);
        p.changes << QStringLiteral("The device then also appears as /dev/label/%1, one sector smaller than %2").arg(name, n.name);
        p.warnings << QStringLiteral("From now on, use /dev/label/%1 and not /dev/%2 for a filesystem or anything else. Whatever is "
                                     "written through the raw name can overwrite the label's sector.").arg(name, n.name);
        p.steps.push_back({"Write the label", {"glabel", "label", name, n.name}, false});
        return;
    }

    // The remaining operations act on an existing glabel label.
    const QString old = n.name.mid(int(qstrlen(kPrefix)));
    p.title = op == "glabel.rename" ? QStringLiteral("Rename the label %1 to %2").arg(old, name.isEmpty() ? QStringLiteral("…") : name)
                                    : QStringLiteral("Remove the label %1").arg(old);
    const Node *dev = n.kind == "label" && n.name.startsWith(kPrefix) ? underlying(t, n) : nullptr;
    if (!dev) {
        p.blockers << "Not a label made with glabel. Partition labels are changed on the partition, filesystem labels on the filesystem.";
        return;
    }
    p.facts.push_back({"Label", QStringLiteral("/dev/%1 on %2").arg(n.name, dev->name)});
    describeBacking(t, n.id, p);
    p.blockers << labelBusyReasons(t, n);
    if (op == "glabel.rename") {
        const QString bad = name == old ? QStringLiteral("That is already the label.") : nameObstacle(t, name);
        if (!bad.isEmpty())
            p.blockers << bad;
    } else if (op != "glabel.remove") {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("/dev/%1 disappears").arg(n.name);
    p.steps.push_back({"Detach the label", {"glabel", "stop", old}, true});
    p.steps.push_back({"Erase the label from the last sector", {"glabel", "clear", dev->name}, false});
    if (op == "glabel.rename") {
        p.changes << QStringLiteral("The device appears as /dev/label/%1 instead").arg(name);
        p.steps.push_back({"Write the new label", {"glabel", "label", name, dev->name}, false});
        p.warnings << "If a later step fails, the device is left without a label; label it again to recover. The data on it is not touched either way.";
    } else {
        p.changes << QStringLiteral("%1 stays as it is; only the one sector holding the label is cleared").arg(dev->name);
    }
    p.warnings << "Anything that names the device by this label (scripts, pool configuration on other systems) has to be updated by hand.";
}

void glabelActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (n.kind == "label" && n.name.startsWith(kPrefix)) {
        const QString why = labelBusyReasons(t, n).value(0);
        out.push_back({"glabel.rename", n.id, "Rename label", why.isEmpty(), why, {{"name", "New label", "string", ""}}});
        out.push_back({"glabel.remove", n.id, "Remove label", why.isEmpty(), why, {}});
    } else if (isProvider(n) && n.kind != "label") {
        const QString why = labelObstacle(t, n);
        Action a{"glabel.label", n.id, "Give it a GEOM label (glabel)", why.isEmpty(), why, {{"name", "Label", "string", ""}}};
        a.advanced = true;  // the GPT and filesystem labels are the everyday ones
        out.push_back(a);
    }
}

}  // namespace planning
}  // namespace storm
