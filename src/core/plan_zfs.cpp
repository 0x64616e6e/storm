// ZFS plans.
#include "plan_p.h"

namespace storm {
namespace planning {

void planSnapshot(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString name = params.value("name").toString();
    const bool recursive = params.value("recursive").toBool();
    p.title = QStringLiteral("Snapshot %1@%2%3").arg(n.name, name, recursive ? " (recursive)" : "");
    if (n.kind != "dataset") {
        p.blockers << "Snapshots can only be taken of ZFS datasets.";
        return;
    }
    static const QRegularExpression okName(QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.:-]{0,127}$"));
    if (!okName.match(name).hasMatch()) {
        p.blockers << "Snapshot names may contain letters, digits and _ . : - and must start with a letter or digit.";
        return;
    }
    const QStringList sets = recursive ? descendants(t, n.id) : QStringList{n.id};
    for (const QString &d : sets) {
        const QString snap = t.node(d)->name + '@' + name;
        if (t.contains("snapshot:" + snap))
            p.blockers << QStringLiteral("%1 already exists.").arg(snap);
        p.affected << snap;
    }
    p.facts.push_back({"Dataset", n.name});
    p.facts.push_back({"Snapshots created", QString::number(p.affected.size())});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Create %1 snapshot(s); no existing data is modified").arg(p.affected.size());
    QStringList argv{"zfs", "snapshot"};
    if (recursive)
        argv << "-r";
    argv << n.name + '@' + name;
    p.steps.push_back({"Create the snapshot atomically", argv, true});
}

void planScrub(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Scrub pool %1").arg(n.name);
    if (n.kind != "pool") {
        p.blockers << "Only ZFS pools can be scrubbed.";
        return;
    }
    const QString why = scrubObstacle(n);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    p.facts.push_back({"Pool", QStringLiteral("%1 — %2, %3 allocated").arg(n.name, n.str("state"), humanSize(n.num("alloc")))});
    p.changes << "Read and verify every allocated block; repair from redundancy where possible";
    p.changes << "The scrub runs in the background and can be paused or stopped";
    p.warnings << "Pool I/O is slower while the scrub runs.";
    p.steps.push_back({"Start the scrub", {"zpool", "scrub", n.name}, true});
}

}  // namespace planning
}  // namespace storm
