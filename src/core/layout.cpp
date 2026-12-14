#include "layout.h"

#include <QJsonArray>
#include <QSet>

namespace storm {

Layout partitionLayout(const Topology &t, const QString &providerId)
{
    Layout l;
    const Node *n = t.node(providerId);
    if (!n || !n->attrs.value("table").isObject())
        return l;
    const QJsonObject table = n->attrs.value("table").toObject();
    l.valid = true;
    l.scheme = table.value("scheme").toString();
    l.sectorSize = qMax<qint64>(n->num("sectorsize"), 1);
    l.first = static_cast<qint64>(table.value("first").toDouble());
    l.last = static_cast<qint64>(table.value("last").toDouble());

    QVector<Region> parts;
    for (const QString &id : t.above(providerId)) {
        const Node *p = t.node(id);
        if (p->kind != "partition")
            continue;
        Region r;
        r.start = p->num("start");
        r.end = p->num("end");
        r.bytes = (r.end - r.start + 1) * l.sectorSize;
        r.nodeId = id;
        r.aligned = (r.start * l.sectorSize) % 4096 == 0;
        parts << r;
    }
    std::sort(parts.begin(), parts.end(), [](const Region &a, const Region &b) { return a.start < b.start; });

    const qint64 minFree = (1024 * 1024) / l.sectorSize;
    qint64 cursor = l.first;
    auto gap = [&](qint64 until) {  // free space in [cursor, until)
        if (until - cursor >= minFree) {
            Region f;
            f.free = true;
            f.start = cursor;
            f.end = until - 1;
            f.bytes = (until - cursor) * l.sectorSize;
            l.regions << f;
        }
    };
    for (const Region &r : parts) {
        gap(r.start);
        l.regions << r;
        cursor = qMax(cursor, r.end + 1);
    }
    gap(l.last + 1);
    return l;
}

QVector<Warning> topologyWarnings(const Topology &t)
{
    QVector<Warning> w;
    for (const Node &n : t.nodes()) {
        if (n.kind == "meta") {
            for (const char *k : {"errors", "geom"})
                if (!n.str(k).isEmpty())
                    w.push_back({n.id, "warning", "Discovery problem: " + n.str(k)});
        } else if (n.kind == "disk") {
            const QJsonObject h = n.attrs.value("health").toObject();
            const QString s = h.value("status").toString();
            if (s == "failing" || s == "warning")
                w.push_back({n.id, s == "failing" ? "critical" : "warning",
                             QStringLiteral("%1: %2").arg(n.name, h.value("reason").toString("health problem reported"))});
        } else if (n.kind == "pool") {
            if (n.str("state") != "ONLINE")
                w.push_back({n.id, "critical", QStringLiteral("Pool %1 is %2").arg(n.name, n.str("state"))});
            if (!n.str("status").isEmpty())
                w.push_back({n.id, "warning", QStringLiteral("Pool %1: %2").arg(n.name, n.str("status"))});
            const int cap = n.attrs.value("capacity").toInt();
            if (cap >= 80)
                w.push_back({n.id, cap >= 90 ? "critical" : "warning",
                             QStringLiteral("Pool %1 is %2% full").arg(n.name).arg(cap)});
            QSet<QString> dataTypes;
            for (const QString &v : t.below(n.id)) {
                const Node *vd = t.node(v);
                if (vd->kind != "vdev")
                    continue;
                const QString cls = vd->str("class"), type = vd->str("type");
                const bool single = type == "disk" || type == "file";
                if (cls == "normal")
                    dataTypes << (type.startsWith("raidz") ? type : single ? QStringLiteral("single") : type);
                if (single && (cls == "normal" || cls == "special" || cls == "dedup"))
                    w.push_back({v, "warning",
                                 QStringLiteral("Pool %1: %2 vdev %3 has no redundancy; losing it loses the pool")
                                     .arg(n.name, cls == "normal" ? QStringLiteral("data") : cls, vd->str("label"))});
                else if (single && cls == "logs")
                    w.push_back({v, "info", QStringLiteral("Pool %1: log device %2 is not mirrored").arg(n.name, vd->str("label"))});
            }
            if (dataTypes.size() > 1)
                w.push_back({n.id, "warning", QStringLiteral("Pool %1 mixes data vdev types (%2)")
                                                  .arg(n.name, QStringList(dataTypes.values()).join(", "))});
        } else if (n.kind == "geom" && n.attrs.contains("components")) {
            // A GEOM mirror, stripe or concat: its own state, and any member still being rebuilt.
            const QString state = n.str("geom.state");
            if (n.str("class") == "MULTIPATH") {
                // Several routes to one device: losing one costs resilience, losing all costs the device.
                if (state == "BROKEN")
                    w.push_back({n.id, "critical", QStringLiteral("%1 has no working path left").arg(n.name)});
                else if (state == "DEGRADED")
                    w.push_back({n.id, "warning", QStringLiteral("%1 has lost a path; it keeps working on the remaining one(s)").arg(n.name)});
                for (const QJsonValue &c : n.attrs.value("components").toArray())
                    if (c.toObject().value("state").toString() == "FAIL")
                        w.push_back({n.id, "warning", QStringLiteral("%1: the path through %2 has failed").arg(n.name, c.toObject().value("name").toString())});
            } else if (state == "DEGRADED")
                w.push_back({n.id, "critical", QStringLiteral("%1 is degraded: a member is missing or out of date, so it has less redundancy than it should").arg(n.name)});
            else if (!state.isEmpty() && state != "COMPLETE" && state != "UP")
                w.push_back({n.id, "warning", QStringLiteral("%1 is in state %2").arg(n.name, state)});
            for (const QJsonValue &c : n.attrs.value("components").toArray()) {
                const QJsonObject member = c.toObject();
                if (!member.value("synchronized").toString().isEmpty())
                    w.push_back({n.id, "info", QStringLiteral("%1: %2 is being rebuilt, %3 done").arg(n.name, member.value("name").toString(), member.value("synchronized").toString())});
            }
        } else if (n.kind == "fstab") {
            if (n.attrs.value("missing").toBool()) {
                const QStringList opts = n.str("options").split(QLatin1Char(','));
                const bool tolerant = opts.contains("noauto") || opts.contains("failok");
                w.push_back({n.id, tolerant ? "info" : "warning",
                             QStringLiteral("/etc/fstab line %1 (%2) refers to %3, which does not exist now.%4")
                                 .arg(n.num("line")).arg(n.name, n.str("device"),
                                      tolerant ? QString() : QStringLiteral(" If it is still missing at boot, startup stops in single-user mode."))});
            }
        } else if (n.kind == "vdev") {
            if (n.num("read_errors") + n.num("write_errors") + n.num("checksum_errors") > 0)
                w.push_back({n.id, "warning", QStringLiteral("vdev %1: %2 read, %3 write, %4 checksum errors")
                             .arg(n.str("label"), n.str("read_errors"), n.str("write_errors"), n.str("checksum_errors"))});
            const QString st = n.str("state");
            if (!st.isEmpty() && st != "ONLINE" && st != "AVAIL")
                w.push_back({n.id, "critical", QStringLiteral("vdev %1 is %2").arg(n.str("label"), st)});
        }
        if (n.attrs.value("table").isObject()) {
            const QString state = n.attrs.value("table").toObject().value("state").toString();
            if (!state.isEmpty() && state != "OK")
                w.push_back({n.id, "critical", QStringLiteral("Partition table on %1 is %2").arg(n.name, state)});
            const Layout layout = partitionLayout(t, n.id);
            for (const Region &r : layout.regions)
                if (!r.free && !r.aligned)
                    w.push_back({r.nodeId, "info", QStringLiteral("%1 does not start on a 4 KiB boundary (sector %2)")
                                                       .arg(t.node(r.nodeId)->name).arg(r.start)});
            // Entries that overlap or run past the end of the device. The kernel normally refuses
            // such a table, so seeing one means something is badly wrong.
            const qint64 deviceSectors = n.num("size") / layout.sectorSize;
            qint64 previousEnd = -1;
            QString previous;
            for (const Region &r : layout.regions) {
                if (r.free)
                    continue;
                const QString name = t.node(r.nodeId)->name;
                if (r.start <= previousEnd)
                    w.push_back({r.nodeId, "critical", QStringLiteral("%1 overlaps %2 (sectors %3 to %4)")
                                                           .arg(name, previous).arg(r.start).arg(qMin(r.end, previousEnd))});
                if (deviceSectors > 0 && r.end >= deviceSectors)
                    w.push_back({r.nodeId, "critical", QStringLiteral("%1 extends past the end of %2 (ends at sector %3, device has %4)")
                                                           .arg(name, n.name).arg(r.end).arg(deviceSectors)});
                if (r.end > previousEnd) {
                    previousEnd = r.end;
                    previous = name;
                }
            }
        }
    }
    return w;
}

}  // namespace storm
