#include "build.h"

#include "ext.h"
#include "format.h"
#include "fstab.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QXmlStreamReader>

namespace storm {

// ---- GEOM confxml ----------------------------------------------------------

static QMap<QString, QString> readConfig(QXmlStreamReader &x)
{
    QMap<QString, QString> m;
    while (x.readNextStartElement()) {
        const QString k = x.name().toString();
        // A key can repeat (a partition can carry several <attrib> elements); keep them all.
        const QString v = x.readElementText(QXmlStreamReader::IncludeChildElements).trimmed();
        m.insert(k, m.contains(k) && !m.value(k).isEmpty() ? m.value(k) + ',' + v : v);
    }
    return m;
}

static GeomProvider readProvider(QXmlStreamReader &x)
{
    GeomProvider p;
    p.id = x.attributes().value("id").toString();
    while (x.readNextStartElement()) {
        const auto n = x.name();
        if (n == u"name") p.name = x.readElementText();
        else if (n == u"alias") p.aliases << x.readElementText();
        else if (n == u"mode") p.mode = x.readElementText();
        else if (n == u"mediasize") p.mediasize = x.readElementText().toLongLong();
        else if (n == u"sectorsize") p.sectorsize = x.readElementText().toLongLong();
        else if (n == u"stripesize") p.stripesize = x.readElementText().toLongLong();
        else if (n == u"stripeoffset") p.stripeoffset = x.readElementText().toLongLong();
        else if (n == u"config") p.config = readConfig(x);
        else x.skipCurrentElement();
    }
    return p;
}

static GeomGeom readGeom(QXmlStreamReader &x)
{
    GeomGeom g;
    while (x.readNextStartElement()) {
        const auto n = x.name();
        if (n == u"name") g.name = x.readElementText();
        else if (n == u"config") g.config = readConfig(x);
        else if (n == u"provider") g.providers << readProvider(x);
        else if (n == u"consumer") {
            GeomConsumer c;
            while (x.readNextStartElement()) {
                if (x.name() == u"provider") {
                    c.providerRef = x.attributes().value("ref").toString();
                    x.skipCurrentElement();
                } else if (x.name() == u"config") {
                    c.config = readConfig(x);
                } else if (x.name() == u"mode") {
                    c.mode = x.readElementText();
                } else {
                    x.skipCurrentElement();
                }
            }
            g.consumers << c;
        } else {
            x.skipCurrentElement();
        }
    }
    return g;
}

QVector<GeomClass> parseGeomXml(const QString &xml, QString *error)
{
    QVector<GeomClass> classes;
    QXmlStreamReader x(xml);
    if (x.readNextStartElement() && x.name() == u"mesh") {
        while (x.readNextStartElement()) {
            if (x.name() != u"class") {
                x.skipCurrentElement();
                continue;
            }
            GeomClass c;
            while (x.readNextStartElement()) {
                if (x.name() == u"name") c.name = x.readElementText();
                else if (x.name() == u"geom") c.geoms << readGeom(x);
                else x.skipCurrentElement();
            }
            classes << c;
        }
    } else if (!x.hasError()) {
        x.raiseError("not a GEOM mesh document");
    }
    if (x.hasError() && error)
        *error = QStringLiteral("GEOM XML: %1 (line %2)").arg(x.errorString()).arg(x.lineNumber());
    return classes;
}

// ---- zpool import ----------------------------------------------------------

QVector<QJsonObject> parseZpoolImport(const QString &text)
{
    //    pool: tank
    //      id: 15451357997522795478
    //   state: ONLINE
    //  status: The pool was last accessed by another system.
    //  action: The pool can be imported using its name or numeric identifier and
    //         the '-f' flag.
    //  config:
    //
    //         tank        ONLINE
    //           ada1      ONLINE
    static const QRegularExpression field(QStringLiteral("^\\s*(pool|id|state|status|action|see|comment|config):\\s*(.*)$"));
    QVector<QJsonObject> pools;
    QString key;
    auto append = [&](const QString &k, const QString &more) {
        if (pools.isEmpty() || more.isEmpty())
            return;
        QJsonObject &o = pools.last();
        const QString name = k == "id" ? QStringLiteral("guid") : k;
        if (k == "config")
            o[name] = o[name].toString() + more + '\n';
        else
            o[name] = (o[name].toString() + ' ' + more.trimmed()).trimmed();
    };
    for (const QString &line : text.split('\n')) {
        const auto m = field.match(line);
        if (m.hasMatch() && key != "config") {
            key = m.captured(1);
            if (key == "pool")
                pools.push_back(QJsonObject());
            append(key, m.captured(2));
        } else if (m.hasMatch() && m.captured(1) == "pool") {
            key = "pool";  // the next pool's block ends the previous config
            pools.push_back(QJsonObject());
            append(key, m.captured(2));
        } else if (!key.isEmpty()) {
            append(key, key == "config" ? line : line.trimmed());
        }
    }
    QVector<QJsonObject> valid;
    for (const QJsonObject &o : pools)
        if (!o.value("pool").toString().isEmpty() && !o.value("guid").toString().isEmpty())
            valid << o;
    return valid;
}

// ---- CAM -------------------------------------------------------------------

static QString simTransport(QString sim)
{
    while (!sim.isEmpty() && sim.back().isDigit())
        sim.chop(1);
    static const QHash<QString, QString> map{
        {"ahcich", "SATA"}, {"ata", "ATA"}, {"siisch", "SATA"}, {"mvsch", "SATA"},
        {"umass-sim", "USB"}, {"mps", "SAS"}, {"mpr", "SAS"}, {"mpt", "SAS"},
        {"mpi3mr", "SAS"}, {"mrsas", "SAS"}, {"isci", "SAS"}, {"pms", "SAS"},
        {"nvme", "NVMe"}, {"iscsi", "iSCSI"}, {"vtscsi", "VirtIO SCSI"},
        {"sdhci_slot", "SD/MMC"}, {"mmcsim", "SD/MMC"}, {"storvsc", "Hyper-V"},
        {"pvscsi", "VMware PVSCSI"}};
    return map.value(sim, QStringLiteral("SCSI (%1)").arg(sim));
}

static void parseCam(const QString &text, QHash<QString, QString> *transports,
                     QHash<QString, QString> *nvmeControllers)
{
    static const QRegularExpression bus(R"(^scbus\d+ on (\S+) bus \d+)");
    static const QRegularExpression dev(R"(\(([^)]+)\)\s*$)");
    static const QRegularExpression nvme(R"(^nvme\d+$)");
    QString sim;
    for (const QString &line : text.split('\n')) {
        auto m = bus.match(line);
        if (m.hasMatch()) {
            sim = m.captured(1);
            continue;
        }
        m = dev.match(line);
        if (!m.hasMatch() || sim.isEmpty() || !line.startsWith('<'))
            continue;
        for (const QString &name : m.captured(1).split(',')) {
            if (name.startsWith("pass"))
                continue;
            if (transports)
                transports->insert(name, simTransport(sim));
            if (nvmeControllers && nvme.match(sim).hasMatch())
                nvmeControllers->insert(name, sim);
        }
    }
}

QHash<QString, QString> parseCamDevlist(const QString &text)
{
    QHash<QString, QString> out;
    parseCam(text, &out, nullptr);
    return out;
}

QHash<QString, QString> parseCamNvmeControllers(const QString &text)
{
    QHash<QString, QString> out;
    parseCam(text, nullptr, &out);
    return out;
}

QString guessTransport(const QString &name, const QString &descr)
{
    auto is = [&](const char *p) { return name.startsWith(QLatin1String(p)); };
    if (is("nda") || is("nvd")) return "NVMe";
    if (is("ada")) return "SATA";
    if (is("mmcsd")) return "SD/MMC";
    if (is("vtbd")) return "VirtIO";
    if (is("md")) return "Memory disk";
    if (is("cd")) return "Optical";
    if (is("da"))
        return descr.startsWith("USB ") ? QStringLiteral("USB") : QStringLiteral("SCSI/SAS/USB");
    return {};
}

// ---- Health ----------------------------------------------------------------

QJsonObject unknownHealth(const QString &reason)
{
    return {{"status", "unknown"}, {"reason", reason}};
}

QJsonObject parseSmartctlJson(const QByteArray &json)
{
    const QJsonObject o = QJsonDocument::fromJson(json).object();
    if (o.isEmpty())
        return unknownHealth("smartctl produced no usable output");
    QJsonObject h{{"source", "smartctl"}};
    QStringList problems;
    if (o.contains("temperature"))
        h["temperatureC"] = o["temperature"].toObject()["current"].toInt();
    if (o.contains("power_on_time"))
        h["powerOnHours"] = o["power_on_time"].toObject()["hours"].toInt();
    const QJsonObject nv = o["nvme_smart_health_information_log"].toObject();
    if (!nv.isEmpty()) {
        h["percentUsed"] = nv["percentage_used"].toInt();
        h["availableSparePercent"] = nv["available_spare"].toInt();
        h["mediaErrors"] = nv["media_errors"].toInt();
        if (nv["critical_warning"].toInt() != 0)
            problems << QStringLiteral("NVMe critical warning 0x%1").arg(nv["critical_warning"].toInt(), 2, 16, QLatin1Char('0'));
        if (nv["percentage_used"].toInt() >= 90)
            problems << QStringLiteral("%1% of rated endurance used").arg(nv["percentage_used"].toInt());
        if (nv["media_errors"].toInt() > 0)
            problems << QStringLiteral("%1 media errors").arg(nv["media_errors"].toInt());
    }
    for (const QJsonValue &v : o["ata_smart_attributes"].toObject()["table"].toArray()) {
        const QJsonObject a = v.toObject();
        const int id = a["id"].toInt();
        const qint64 raw = static_cast<qint64>(a["raw"].toObject()["value"].toDouble());
        const char *key = id == 5 ? "reallocatedSectors" : id == 197 ? "pendingSectors"
                        : id == 198 ? "uncorrectableSectors" : nullptr;
        if (!key)
            continue;
        h[key] = raw;
        if (raw > 0)
            problems << QStringLiteral("%1: %2").arg(a["name"].toString()).arg(raw);
    }
    if (!o.contains("smart_status")) {
        QString why = "Device did not report a SMART status";
        for (const QJsonValue &m : o["smartctl"].toObject()["messages"].toArray())
            why = m.toObject()["string"].toString(why);
        h["status"] = "unknown";
        h["reason"] = why;
        return h;
    }
    if (!o["smart_status"].toObject()["passed"].toBool()) {
        h["status"] = "failing";
        problems.prepend("Device reports SMART failure");
    } else {
        h["status"] = problems.isEmpty() ? "ok" : "warning";
    }
    if (!problems.isEmpty())
        h["reason"] = problems.join("; ");
    return h;
}

QJsonObject parseNvmeHealthLog(const QString &text)
{
    QHash<QString, QString> kv;
    for (const QString &line : text.split('\n')) {
        const int c = line.indexOf(':');
        if (c > 0 && !line.startsWith(' '))  // indented lines are sub-bits of the warning state
            kv.insert(line.left(c).trimmed().toLower(), line.mid(c + 1).trimmed());
    }
    if (!kv.contains("critical warning state"))
        return unknownHealth("Unrecognised nvmecontrol health log format");
    QJsonObject h{{"source", "nvmecontrol"}};
    QStringList problems;
    bool ok = false;
    const int crit = kv.value("critical warning state").toInt(&ok, 0);
    if (!ok || crit != 0)
        problems << QStringLiteral("NVMe critical warning %1").arg(kv.value("critical warning state"));
    static const QRegularExpression celsius(R"((-?\d+(?:\.\d+)?) C)");
    const auto m = celsius.match(kv.value("temperature"));
    if (m.hasMatch())
        h["temperatureC"] = qRound(m.captured(1).toDouble());
    if (kv.contains("percentage used")) {
        const int used = kv.value("percentage used").toInt();
        h["percentUsed"] = used;
        if (used >= 90)
            problems << QStringLiteral("%1% of rated endurance used").arg(used);
    }
    if (kv.contains("available spare"))
        h["availableSparePercent"] = kv.value("available spare").toInt();
    if (kv.contains("media errors")) {
        const qint64 e = kv.value("media errors").toLongLong();
        h["mediaErrors"] = e;
        if (e > 0)
            problems << QStringLiteral("%1 media errors").arg(e);
    }
    h["status"] = problems.isEmpty() ? "ok" : "warning";
    if (!problems.isEmpty())
        h["reason"] = problems.join("; ");
    return h;
}

// ---- Topology construction -------------------------------------------------

namespace {

QString jstr(const QJsonValue &v)
{
    return v.isString() ? v.toString() : v.toVariant().toString();
}

struct Builder {
    const RawInputs &in;
    Topology t;
    QHash<QString, QString> byName;  // provider name or alias -> node id

    QString provider(QString dev) const
    {
        if (dev.startsWith("/dev/"))
            dev.remove(0, 5);
        return byName.value(dev);
    }

    void mark(const QString &id, const QString &content, const QString &source)
    {
        const Node *n = t.node(id);
        if (!n || !n->str("content").isEmpty())
            return;
        const bool label = n->kind == "label";
        t.setAttr(id, "content", content);
        t.setAttr(id, "contentSource", source);
        if (label)
            for (const QString &b : t.below(id))
                mark(b, content, source);
    }

    void geom()
    {
        QString err;
        const QVector<GeomClass> classes = parseGeomXml(in.geomXml, &err);
        if (!err.isEmpty())
            t.setAttr(t.add("meta", "errors"), "geom", err);
        const QHash<QString, QString> cam = parseCamDevlist(in.camDevlist);

        // Pass 1: every provider becomes a node.
        QHash<QString, QString> byRef;
        for (const GeomClass &c : classes) {
            for (const GeomGeom &g : c.geoms) {
                for (const GeomProvider &p : g.providers) {
                    QString kind = "geom";
                    if (c.name == "PART") kind = "partition";
                    else if (c.name == "LABEL") kind = "label";
                    else if (g.consumers.isEmpty() && c.name != "ZFS::ZVOL") kind = "disk";
                    QJsonObject a{{"class", c.name}, {"size", p.mediasize},
                                  {"sectorsize", p.sectorsize}, {"mode", p.mode}};
                    if (p.stripesize) a["stripesize"] = p.stripesize;
                    if (p.stripeoffset) a["stripeoffset"] = p.stripeoffset;
                    if (!p.aliases.isEmpty()) a["aliases"] = p.aliases.join(", ");
                    for (auto i = p.config.begin(); i != p.config.end(); ++i)
                        if (!i.value().isEmpty())
                            a[i.key()] = i.value();
                    if (kind == "partition") {
                        a["scheme"] = g.config.value("scheme");
                        a["start"] = p.config.value("start").toLongLong();
                        a["end"] = p.config.value("end").toLongLong();
                        a["index"] = p.config.value("index").toInt();
                    } else if (kind == "geom") {
                        for (auto i = g.config.begin(); i != g.config.end(); ++i)
                            if (!i.value().isEmpty())
                                a["geom." + i.key().toLower()] = i.value();
                    } else if (kind == "disk") {
                        const QString tr = cam.value(p.name);
                        a["transport"] = tr.isEmpty() ? guessTransport(p.name, p.config.value("descr")) : tr;
                        a["transportSource"] = tr.isEmpty() ? "device name (unverified)" : "CAM";
                        a["health"] = in.health.value(
                            p.name, unknownHealth("No health data has been collected for this device"));
                        // Whether the device can be told to discard blocks.
                        const QString method = in.deleteMethod.value(p.name);
                        static const QStringList none{"NONE", "DISABLE", "DISABLED", "ZERO"};
                        if (p.name.startsWith("nda") || p.name.startsWith("nvd")) {
                            a["trim"] = "yes";
                            a["trimMethod"] = "NVMe deallocate (assumed for NVMe devices)";
                        } else if (!method.isEmpty()) {
                            a["trim"] = none.contains(method) ? "no" : "yes";
                            a["trimMethod"] = method;
                        } else {
                            a["trim"] = "unknown";
                        }
                    }
                    const QString id = t.add(kind, p.name, a);
                    byRef.insert(p.id, id);
                    byName.insert(p.name, id);
                    for (const QString &al : p.aliases)
                        byName.insert(al, id);
                }
            }
        }
        // Pass 2: consumers wire the stack together.
        QStringList swapped;
        for (const GeomClass &c : classes) {
            for (const GeomGeom &g : c.geoms) {
                for (const GeomConsumer &con : g.consumers) {
                    const QString lower = byRef.value(con.providerRef);
                    if (lower.isEmpty())
                        continue;
                    if (c.name == "PART") {
                        t.setAttr(lower, "table", QJsonObject{
                            {"scheme", g.config.value("scheme")},
                            {"first", g.config.value("first").toLongLong()},
                            {"last", g.config.value("last").toLongLong()},
                            {"entries", g.config.value("entries").toInt()},
                            {"state", g.config.value("state")}});
                    } else if (c.name == "SWAP") {
                        const QString s = t.add("swap", t.node(lower)->name);
                        t.link(lower, s, "swap");
                        swapped << lower;  // marked once all edges exist
                    }
                    for (const GeomProvider &p : g.providers)
                        t.link(lower, byRef.value(p.id),
                               c.name == "PART" ? "partition" : c.name.toLower());
                    // Software RAID classes report each member's state, and how far a rebuild has got.
                    if (c.name == "MIRROR" || c.name == "STRIPE" || c.name == "CONCAT" || c.name == "RAID3" || c.name == "MULTIPATH")
                        for (const GeomProvider &p : g.providers) {
                            const QString id = byRef.value(p.id);
                            QJsonArray members = t.node(id)->attrs.value("components").toArray();
                            members.append(QJsonObject{{"name", t.node(lower)->name}, {"state", con.config.value("State")},
                                                       {"synchronized", con.config.value("Synchronized")}});
                            t.setAttr(id, "components", members);
                            // A multipath member is one route to a device, not a device of its own.
                            if (c.name == "MULTIPATH") {
                                t.setAttr(lower, "multipath", p.name);
                                t.setAttr(lower, "pathState", con.config.value("State"));
                            }
                        }
                }
            }
        }
        for (const QString &id : swapped)
            mark(id, "swap", "active swap");
    }

    void mounts()
    {
        for (const RawMount &m : in.mounts) {
            const QString id = t.add("mount", m.path, QJsonObject{
                {"fstype", m.fstype}, {"source", m.source}, {"options", m.options.join(",")},
                {"total", m.total}, {"used", m.used}, {"avail", m.avail}});
            if (m.fstype == "zfs") {
                t.link("dataset:" + m.source, id, "mount");
            } else if (m.source.startsWith("/dev/")) {
                const QString p = provider(m.source);
                t.link(p, id, "mount");
                // FUSE mounts report "fusefs.<helper>"; record what is actually on the device.
                const QString fs = !m.fstype.startsWith("fusefs") ? m.fstype
                                 : m.fstype.contains("ntfs") ? QStringLiteral("ntfs")
                                 : m.fstype.contains("exfat") ? QStringLiteral("exfat") : m.fstype;
                mark(p, fs, "mounted");
            }
        }
        for (const RawMount &m : in.mounts) {
            if (m.path == "/")
                continue;
            QString best;
            for (const RawMount &o : in.mounts) {
                const bool parent = o.path == "/" || m.path.startsWith(o.path + '/');
                if (parent && o.path != m.path && o.path.size() > best.size())
                    best = o.path;
            }
            if (!best.isEmpty())
                t.link("mount:" + best, "mount:" + m.path, "submount");
        }
    }

    void fstab()
    {
        QSet<QString> listed;
        int lineNo = 0;
        const Fstab table = Fstab::parse(in.fstab);  // must outlive the loop
        for (const Fstab::Line &l : table.lines()) {
            ++lineNo;
            if (!l.isEntry)
                continue;
            const FstabEntry &e = l.entry;
            QString lower;
            bool missing = false;
            if (e.fstype == "zfs") {
                lower = "dataset:" + e.device;
            } else if (e.device.startsWith("/dev/")) {
                lower = provider(e.device);
                missing = lower.isEmpty();
            }
            const QString id = t.add("fstab", e.isSwap() ? "swap on " + e.device : e.mountpoint, QJsonObject{
                {"device", e.device}, {"mountpoint", e.mountpoint}, {"fstype", e.fstype},
                {"options", e.options}, {"dump", e.dump}, {"pass", e.pass},
                {"line", lineNo}, {"raw", l.raw}, {"missing", missing}});
            t.link(lower, id, "fstab");
            if (!e.isSwap())
                listed << e.mountpoint;
        }
        for (const Node &n : QVector<Node>(t.nodes())) {
            if (n.kind != "mount")
                continue;
            t.setAttr(n.id, "persistent", listed.contains(n.name) ? "yes — listed in /etc/fstab"
                                          : n.str("fstype") == "zfs" ? "yes — ZFS mountpoint property"
                                          : n.str("source").startsWith("/dev/") ? "no — only until unmounted or the next reboot"
                                          : "not listed in /etc/fstab");
        }
    }

    // Partition tables saved by stormd. They are not wired to a device: a
    // device name is not an identity, so the plan that restores one checks fit.
    void backups()
    {
        static const QRegularExpression name(QStringLiteral("^(\\d{8})-(\\d{6})-[0-9a-f]{8}-gpart-backup-(.+)\\.txt$"));
        for (const auto &b : in.backups) {
            const auto m = name.match(b.first);
            if (!m.hasMatch())
                continue;
            const QDateTime taken = QDateTime::fromString(m.captured(1) + m.captured(2), "yyyyMMddHHmmss");
            t.add("backup", b.first, QJsonObject{
                {"device", m.captured(3)}, {"taken", taken.toString("yyyy-MM-dd HH:mm:ss") + " UTC"},
                {"scheme", b.second.section('\n', 0, 0).section(' ', 0, 0)}, {"contents", b.second}});
        }
    }

    // GELI metadata saved by stormd. Like saved partition tables, they are tied to a device name only.
    void geliBackups()
    {
        static const QRegularExpression name(QStringLiteral("^(\\d{8})-(\\d{6})-[0-9a-f]{8}-geli-backup-(.+)\\.eli$"));
        for (const QString &file : in.geliBackups) {
            const auto m = name.match(file);
            if (!m.hasMatch())
                continue;
            const QDateTime taken = QDateTime::fromString(m.captured(1) + m.captured(2), "yyyyMMddHHmmss");
            t.add("elibackup", file, QJsonObject{{"device", m.captured(3)}, {"taken", taken.toString("yyyy-MM-dd HH:mm:ss") + " UTC"}});
        }
    }

    void vdevs(const QString &pool, const QJsonObject &children, const QString &parent, const QString &cls)
    {
        for (const QJsonValue &cv : children) {
            const QJsonObject v = cv.toObject();
            QJsonObject a{{"label", jstr(v["name"])}, {"type", jstr(v["vdev_type"])},
                          {"class", cls.isEmpty() ? jstr(v["class"]) : cls},
                          {"state", jstr(v["state"])}, {"guid", jstr(v["guid"])}};
            for (const char *k : {"read_errors", "write_errors", "checksum_errors", "slow_ios",
                                  "configured_ashift", "physical_ashift", "path", "alloc_space", "total_space"})
                if (v.contains(k))
                    a[k] = jstr(v[k]);
            const QString id = t.add("vdev", pool + '/' + jstr(v["guid"]), a);
            t.link(id, parent, parent.startsWith("pool:") ? "pool" : "vdev");
            const QJsonObject sub = v["vdevs"].toObject();
            if (!sub.isEmpty()) {
                vdevs(pool, sub, id, cls);
            } else if (v.contains("path")) {
                const QString p = provider(jstr(v["path"]));
                t.link(p, id, "vdev");
                mark(p, "zfs-member", "pool " + pool);
            }
        }
    }

    void zfs()
    {
        const QJsonObject status = QJsonDocument::fromJson(in.zpoolStatusJson).object()["pools"].toObject();
        for (const QString &line : in.zpoolList.split('\n', Qt::SkipEmptyParts)) {
            const QStringList f = line.split('\t');
            if (f.size() < 11)
                continue;
            const QString name = f[0];
            const QJsonObject st = status[name].toObject();
            QJsonObject a{{"size", f[1].toLongLong()}, {"alloc", f[2].toLongLong()},
                          {"free", f[3].toLongLong()}, {"fragmentation", f[4]},
                          {"capacity", f[5].toInt()}, {"dedupratio", f[6]}, {"state", f[7]},
                          {"guid", f[8]}, {"autotrim", f[9]}, {"bootfs", f[10]}};
            if (st.contains("status")) a["status"] = jstr(st["status"]).simplified();
            if (st.contains("action")) a["action"] = jstr(st["action"]).simplified();
            // Further properties, present when the collector asked for them.
            static const char *extra[] = {"autoexpand", "autoreplace", "failmode", "listsnapshots", "comment"};
            for (int i = 0; i < 5 && 11 + i < f.size(); ++i)
                a[extra[i]] = f[11 + i];
            if (st.contains("scan_stats")) {
                a["scan"] = st["scan_stats"];
                // One readable line about the scrub or resilver; field names are those of zpool status -j.
                const QJsonObject sc = st["scan_stats"].toObject();
                auto number = [&](const char *k) { return jstr(sc[k]).toLongLong(); };
                const QString what = jstr(sc["function"]).toLower(), state = jstr(sc["state"]);
                if (state == "SCANNING") {
                    const qint64 total = number("to_examine"), done = number("issued");
                    const bool paused = number("scrub_pause") != 0;
                    // How long the rest will take, the way zpool status works it out: what this pass
                    // has got through, over the time it has been running (not counting pauses).
                    QString left;
                    const qint64 elapsed = in.now - number("pass_start") - number("scrub_spent_paused");
                    const qint64 passDone = number("issued_bytes_per_scan"), remaining = total - number("skipped") - done;
                    if (!paused && in.now > 0 && elapsed >= 30 && passDone > 0 && remaining > 0) {
                        const qint64 secs = qint64(double(remaining) / (double(passDone) / double(elapsed)));
                        a["scanSecondsLeft"] = secs;
                        left = secs >= 172800 ? QStringLiteral(", about %1 days left").arg(secs / 86400)
                             : secs >= 7200 ? QStringLiteral(", about %1 hours left").arg((secs + 1800) / 3600)
                             : secs >= 120 ? QStringLiteral(", about %1 minutes left").arg((secs + 30) / 60)
                                           : QStringLiteral(", less than 2 minutes left");
                    }
                    a["scanSummary"] = QStringLiteral("%1 %2, %3% done (%4 of %5 checked)")
                                           .arg(what, paused ? "paused" : "in progress")
                                           .arg(total > 0 ? done * 100.0 / total : 0.0, 0, 'f', 1)
                                           .arg(humanSize(done), humanSize(total)) + left;
                } else if (state == "FINISHED") {
                    a["scanSummary"] = QStringLiteral("last %1 finished %2, %3 error(s)")
                                           .arg(what, QDateTime::fromSecsSinceEpoch(number("end_time")).toString("yyyy-MM-dd HH:mm")).arg(number("errors"));
                } else if (state == "CANCELED") {
                    a["scanSummary"] = QStringLiteral("last %1 was stopped before it finished").arg(what);
                }
            }
            if (st.contains("error_count")) a["errors"] = jstr(st["error_count"]);
            const QString id = t.add("pool", name, a);
            const QJsonObject root = st["vdevs"].toObject()[name].toObject();
            vdevs(name, root["vdevs"].toObject(), id, {});
            // Auxiliary classes are reported beside the main tree.
            for (const char *k : {"logs", "l2cache", "spares", "special", "dedup"})
                vdevs(name, st[k].toObject(), id, k);
        }
        // Pools found on attached devices that are not imported, including destroyed ones.
        for (int destroyed = 0; destroyed < 2; ++destroyed)
            for (QJsonObject o : parseZpoolImport(destroyed ? in.zpoolImportDestroyed : in.zpoolImport)) {
                o["destroyed"] = destroyed == 1;
                t.add("importable", o.value("guid").toString(), o);
            }
        struct Row { QString id, name, origin; bool snap; };
        QVector<Row> rows;
        for (const QString &line : in.zfsList.split('\n', Qt::SkipEmptyParts)) {
            const QStringList f = line.split('\t');
            if (f.size() < 14)
                continue;
            const bool snap = f[1] == "snapshot";
            QJsonObject a{{"type", f[1]}, {"used", f[2].toLongLong()},
                          {"refer", f[4].toLongLong()}, {"guid", f[13]}};
            if (!snap) {
                a["avail"] = f[3].toLongLong();
                a["mountpoint"] = f[5];
                a["mounted"] = f[6];
                a["compression"] = f[8];
                a["compressratio"] = f[9];
                a["encryption"] = f[10];
                a["canmount"] = f[11];
                a["readonly"] = f[12];
                if (f[7] != "-") a["origin"] = f[7];
            }
            if (f.size() >= 16) {  // creation time and number of holds, when the collector asked for them
                a["creation"] = f[14].toLongLong();
                if (snap)
                    a["holds"] = f[15].toInt();
            }
            if (f.size() >= 19 && f[18] != "-")  // written since the previous snapshot (for a dataset: since its latest)
                a["written"] = f[18].toLongLong();
            if (f.size() >= 18 && !snap) {  // encryption state: whether the key is loaded, and whose key it is
                a["keystatus"] = f[16];
                a["encryptionroot"] = f[17];
            }
            rows.push_back({t.add(snap ? "snapshot" : "dataset", f[0], a), f[0], f[7], snap});
        }
        // Where a snapshot's contents can be looked at: the hidden .zfs directory of its mounted filesystem.
        for (const Row &r : rows) {
            const Node *parent = r.snap ? t.node("dataset:" + r.name.section('@', 0, 0)) : nullptr;
            if (parent && parent->str("mounted") == "yes" && parent->str("mountpoint").startsWith('/'))
                t.setAttr(r.id, "browse", QStringLiteral("%1/.zfs/snapshot/%2")
                                              .arg(parent->str("mountpoint") == "/" ? QString() : parent->str("mountpoint"), r.name.section('@', 1)));
        }
        for (const Row &r : rows) {
            if (r.snap) {
                t.link("dataset:" + r.name.section('@', 0, 0), r.id, "snapshot");
                continue;
            }
            const int slash = r.name.lastIndexOf('/');
            if (slash < 0)
                t.link("pool:" + r.name, r.id, "dataset");
            else
                t.link("dataset:" + r.name.left(slash), r.id, "child");
            if (r.origin != "-")
                t.link("snapshot:" + r.origin, r.id, "clone");
            t.link(r.id, byName.value("zvol/" + r.name), "zvol");
        }
    }

    void content()
    {
        static const QHash<QString, QString> labelFs{
            {"ufs", "ufs"}, {"ufsid", "ufs"}, {"msdosfs", "msdosfs"}, {"ext2fs", "ext2fs"},
            {"ntfs", "ntfs"}, {"iso9660", "cd9660"}, {"udf", "udf"}, {"reiserfs", "reiserfs"},
            {"swaplinux", "linux-swap"}};
        static const QHash<QString, QString> typeFs{
            {"freebsd-ufs", "ufs"}, {"freebsd-zfs", "zfs-member"}, {"freebsd-swap", "swap"},
            {"efi", "msdosfs"}};
        for (const Node &n : QVector<Node>(t.nodes())) {
            if (n.kind == "label") {
                const QString fs = labelFs.value(n.name.section('/', 0, 0));
                if (!fs.isEmpty())
                    mark(n.id, fs, "filesystem label");
            }
        }
        for (const Node &n : QVector<Node>(t.nodes())) {
            if (n.kind == "mount" || n.kind == "label" || !byName.contains(n.name))
                continue;
            const QString probed = in.fstyp.value(n.name);
            if (!probed.isEmpty())
                mark(n.id, probed == "zfs" ? "zfs-member" : probed, "fstyp");
            // For ext filesystems, record whether the native driver can mount this particular one.
            const QJsonObject sb = parseDumpe2fs(in.dumpe2fs.value(n.name));
            if (!sb.isEmpty()) {
                const ExtVerdict v = extCompatibility(sb.value("features").toString().split(QLatin1Char(' '), Qt::SkipEmptyParts), sb.value("state").toString());
                t.setAttr(n.id, "ext.features", sb.value("features"));
                t.setAttr(n.id, "ext.state", sb.value("state"));
                t.setAttr(n.id, "ext.native", v.native);
                if (!v.reason.isEmpty())
                    t.setAttr(n.id, "ext.reason", v.reason);
            }
        }
        for (const Node &n : QVector<Node>(t.nodes())) {
            const QString fs = typeFs.value(n.str("type"));
            if (n.kind == "partition" && !fs.isEmpty())
                mark(n.id, fs, "partition type (not verified)");
        }
    }
};

}  // namespace

Topology buildTopology(const RawInputs &in)
{
    Builder b{in, {}, {}};
    b.geom();
    b.zfs();     // before mounts so dataset nodes exist
    b.mounts();
    b.fstab();
    b.backups();
    b.geliBackups();
    // What this system cannot do, so that actions can say why and how to fix it.
    for (const QJsonValue &c : in.capabilities)
        if (!c.toObject().value("available").toBool())
            b.t.setAttr(b.t.add("meta", "missing"), c.toObject().value("id").toString(),
                        QStringLiteral("%1 %2").arg(c.toObject().value("detail").toString(), c.toObject().value("hint").toString()).simplified());
    b.content();
    b.t.setAttr(b.t.add("meta", "discovery"), "privileged", in.privileged);
    b.t.setAttr("meta:discovery", "fusefs", in.fusefsLoaded);
    QStringList on, off;
    for (auto i = in.labelKinds.begin(); i != in.labelKinds.end(); ++i)
        (i.value() ? on : off) << i.key();
    if (!in.labelKinds.isEmpty()) {
        b.t.setAttr("meta:discovery", "labelsShown", on.join(", "));
        b.t.setAttr("meta:discovery", "labelsHidden", off.join(", "));
    }
    if (!in.errors.isEmpty())
        b.t.setAttr("meta:discovery", "errors", in.errors.join("\n"));
    return b.t;
}

}  // namespace storm
