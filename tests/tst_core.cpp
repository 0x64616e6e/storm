// Tests for topology construction, planning, the socket service, and jobs.
#include "core/build.h"
#include "core/ext.h"
#include "core/fstab.h"
#include "core/holders.h"
#include "core/layout.h"
#include "core/plan.h"
#include "core/protocol.h"
#include "stormd/jobs.h"
#include "stormd/service.h"

#include <QFile>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

using namespace storm;

namespace {

QString provider(const QString &id, const QString &name, qint64 size, const QString &config, const QString &mode = "r0w0e0")
{
    return QStringLiteral("<provider id=\"%1\"><geom ref=\"x\"/><mode>%5</mode><name>%2</name>"
                          "<mediasize>%3</mediasize><sectorsize>512</sectorsize><stripesize>4096</stripesize>"
                          "<stripeoffset>0</stripeoffset><config>%4</config></provider>").arg(id, name).arg(size).arg(config, mode);
}
QString consumer(const QString &ref)
{
    return QStringLiteral("<consumer id=\"c%1\"><geom ref=\"x\"/><provider ref=\"%1\"/><mode>r1w1e1</mode></consumer>").arg(ref);
}
QString part(const QString &id, const QString &name, qint64 start, qint64 end, const QString &type, const QString &label)
{
    return provider(id, name, (end - start + 1) * 512,
                    QStringLiteral("<start>%1</start><end>%2</end><index>%6</index><type>%3</type><label>%4</label>"
                                   "<rawuuid>uuid-%5</rawuuid>").arg(start).arg(end).arg(type, label, name).arg(name.right(1)));
}

// Two GPT disks (EFI + swap + ZFS mirror halves), a gmirror of two more disks
// carrying a second pool, and a USB stick with a misaligned MBR partition.
QString geomXml()
{
    const qint64 last = 2000000000;
    QString x = "<mesh>";
    x += "<class id=\"k1\"><name>SWAP</name><geom id=\"g0\"><name>swap</name><rank>3</rank>" + consumer("p_ada0p2") + "</geom></class>";
    x += "<class id=\"k2\"><name>DISK</name>";
    for (const char *d : {"ada0", "ada1", "ada2", "ada3", "ada4"})
        x += QStringLiteral("<geom id=\"g_%1\"><name>%1</name><rank>1</rank><config></config>").arg(d)
             + provider(QStringLiteral("p_%1").arg(d), d, (last + 41) * 512,
                        QStringLiteral("<ident>SER-%1</ident><lunid>5000c500%1</lunid><descr>TestDisk 1TB</descr><rotationrate>7200</rotationrate>").arg(d))
             + "</geom>";
    x += "<geom id=\"g_da0\"><name>da0</name><rank>1</rank><config></config>"
         + provider("p_da0", "da0", 60125184LL * 512, "<ident>USB123</ident><descr>USB Stick</descr>") + "</geom></class>";
    x += "<class id=\"k3\"><name>PART</name>";
    for (const char *d : {"ada0", "ada1"})
        x += QStringLiteral("<geom id=\"gp_%1\"><name>%1</name><rank>2</rank><config><scheme>GPT</scheme><entries>128</entries>"
                            "<first>40</first><last>%2</last><state>OK</state></config>").arg(d).arg(last)
             + consumer(QStringLiteral("p_%1").arg(d))
             + part(QStringLiteral("p_%1p1").arg(d), QStringLiteral("%1p1").arg(d), 40, 532519, "efi", QStringLiteral("efi-%1").arg(d))
             + part(QStringLiteral("p_%1p2").arg(d), QStringLiteral("%1p2").arg(d), 532520, 4726823, "freebsd-swap", "")
             // leaves ~1.9 GiB free between p2 and p3
             + part(QStringLiteral("p_%1p3").arg(d), QStringLiteral("%1p3").arg(d), 8388608, last, "freebsd-zfs", "")
             + "</geom>";
    x += "<geom id=\"gp_da0\"><name>da0</name><rank>2</rank><config><scheme>MBR</scheme><entries>4</entries><first>63</first>"
         "<last>60125183</last><state>OK</state></config>" + consumer("p_da0")
         + part("p_da0s1", "da0s1", 63, 60125183, "fat32", "") + "</geom></class>";
    x += "<class id=\"k4\"><name>LABEL</name><geom id=\"gl1\"><name>ada0p1</name><rank>3</rank><config></config>"
         + consumer("p_ada0p1") + provider("p_gpt_efi", "gpt/efi-ada0", 272629760, "<index>0</index>")
         + "</geom><geom id=\"gl2\"><name>da0s1</name><rank>3</rank><config></config>"
         + consumer("p_da0s1") + provider("p_msdos", "msdosfs/STICK", 1000, "<index>0</index>") + "</geom></class>";
    x += "<class id=\"k5\"><name>MIRROR</name><geom id=\"gm\"><name>gm0</name><rank>2</rank><config><State>COMPLETE</State></config>"
         + consumer("p_ada2") + consumer("p_ada3") + provider("p_gm0", "mirror/gm0", last * 512, "") + "</geom></class>";
    return x + "</mesh>";
}

QByteArray zpoolStatus(bool scrubbing = false)
{
    auto leaf = [](const QString &name, const QString &guid) {
        return QJsonObject{{"name", name}, {"vdev_type", "disk"}, {"guid", guid}, {"path", "/dev/" + name},
                           {"class", "normal"}, {"state", "ONLINE"}, {"read_errors", "0"}, {"write_errors", "0"},
                           {"checksum_errors", name == "ada1p3" ? "3" : "0"}};
    };
    QJsonObject mirror{{"name", "mirror-0"}, {"vdev_type", "mirror"}, {"guid", "100"}, {"class", "normal"}, {"state", "ONLINE"},
                       {"vdevs", QJsonObject{{"ada0p3", leaf("ada0p3", "101")}, {"ada1p3", leaf("ada1p3", "102")}}}};
    QJsonObject tank{{"name", "tank"}, {"state", "ONLINE"}, {"error_count", "0"},
                     {"vdevs", QJsonObject{{"tank", QJsonObject{{"name", "tank"}, {"vdev_type", "root"}, {"vdevs", QJsonObject{{"mirror-0", mirror}}}}}}}};
    if (scrubbing)
        tank["scan_stats"] = QJsonObject{{"function", "SCRUB"}, {"state", "SCANNING"}};
    QJsonObject scratch{{"name", "scratch"}, {"state", "ONLINE"},
                        {"vdevs", QJsonObject{{"scratch", QJsonObject{{"name", "scratch"}, {"vdev_type", "root"},
                            {"vdevs", QJsonObject{{"mirror/gm0", leaf("mirror/gm0", "201")}}}}}}}};
    return QJsonDocument(QJsonObject{{"pools", QJsonObject{{"tank", tank}, {"scratch", scratch}}}}).toJson();
}

RawInputs inputs()
{
    RawInputs in;
    in.geomXml = geomXml();
    in.zpoolStatusJson = zpoolStatus();
    in.zpoolList = "tank\t1000\t850\t150\t10\t85\t1.00\tONLINE\t1\toff\t-\n"
                   "scratch\t1000\t100\t900\t0\t10\t1.00\tONLINE\t2\toff\t-\n";
    auto ds = [](const QString &name, const QString &type, const QString &mp, const QString &mounted, const QString &origin = "-",
                 const QString &canmount = "on") {
        return QStringList{name, type, "100", "900", "50", mp, mounted, origin, "lz4", "1.50", "off", canmount, "off", "g" + name}.join('\t') + '\n';
    };
    in.zfsList = ds("tank", "filesystem", "/tank", "yes") + ds("tank/home", "filesystem", "/tank/home", "yes")
                 + ds("tank/home/alice", "filesystem", "/tank/home/alice", "yes")
                 + ds("tank/home@monday", "snapshot", "-", "-") + ds("tank/clone", "filesystem", "/tank/clone", "no", "tank/home@monday")
                 + ds("tank/legacy", "filesystem", "legacy", "no") + ds("scratch", "filesystem", "/scratch", "yes");
    in.mounts = {{"tank", "/tank", "zfs", {"rw"}, 1000, 100, 900},
                 {"tank/home", "/tank/home", "zfs", {"rw"}, 1000, 100, 900},
                 {"tank/home/alice", "/tank/home/alice", "zfs", {"rw"}, 1000, 100, 900},
                 {"/dev/gpt/efi-ada0", "/boot/efi", "msdosfs", {"rw"}, 1000, 100, 900},
                 {"scratch", "/scratch", "zfs", {"rw"}, 1000, 100, 900},
                 {"devfs", "/dev", "devfs", {"rw"}, 0, 0, 0},
                 {"rootpool/ROOT", "/", "zfs", {"rw"}, 1000, 100, 900}};
    in.fstyp.insert("ada1p1", "msdosfs");
    in.fstab = "# Device\tMountpoint\tFStype\tOptions\tDump\tPass#\n"
               "/dev/gpt/efi-ada0\t\t/boot/efi\tmsdosfs\trw\t\t2\t2\n"
               "/dev/ada0p2   none  swap sw 0 0\n"
               "\n"
               "# old data disk, long gone\n"
               "/dev/ada9p1 /data ufs rw 2 2\n"
               "none /var/run/user tmpfs rw 0 0\n";
    in.backups = {{"20261201-101500-abcdef12-gpart-backup-da0.txt", "MBR 4\n1 fat32 63 60125121 \n"},
                  {"20261101-090000-12345678-gpart-backup-da0.txt", "MBR 4\n1 fat32 63 1000 \n"},
                  {"20261001-080000-0000aaaa-gpart-backup-da0.txt", "MBR 4\n1 fat32 63 99999999999 \n"},
                  {"20260901-080000-0000bbbb-gpart-backup-da0.txt", "hello"},
                  {"20261201-101500-abcdef12-gpart-backup-ada2.txt", "GPT 128\n1 freebsd-ufs 40 2048 data\n"},
                  {"notes-gpart-backup-da0.txt", "MBR 4\n"}};
    in.privileged = true;
    return in;
}

PlanContext ctx()
{
    PlanContext c;
    c.dirExists = [](const QString &p) { return p == "/mnt" || p == "/media/stick"; };
    return c;
}

ServiceOptions serviceOptions(const QString &path, int planLifetimeSecs = 600)
{
    ServiceOptions opts;
    opts.socketPath = path;
    opts.planLifetimeSecs = planLifetimeSecs;
    return opts;
}

struct ServiceFixture {
    QTemporaryDir dir;
    Engine engine;
    Journal journal;
    JobManager jobs;
    Service service;

    explicit ServiceFixture(int planLifetimeSecs = 600, Engine::PropertyQuery propertyQuery = {})
        : engine(nullptr, std::move(propertyQuery)),
          journal(dir.filePath("audit.jsonl")),
          jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
               [](const Plan &, const Topology &) { return QString(); }, &journal),
          service(&engine, &jobs, serviceOptions(dir.filePath("stormd.sock"), planLifetimeSecs)) {}
};

QByteArray rpcRequest(int id, const QString &method, const QJsonObject &params = {}, int version = kProtocolVersion)
{
    return QJsonDocument(QJsonObject{{"v", version}, {"id", id}, {"method", method}, {"params", params}})
        .toJson(QJsonDocument::Compact);
}

QByteArray helloRequest(int id, int version = kProtocolVersion)
{
    return rpcRequest(id, "hello", {}, version);
}

QByteArray readLine(QLocalSocket &socket)
{
    QByteArray response;
    for (int elapsed = 0; !response.contains('\n') && elapsed < 2000; elapsed += 10) {
        QTest::qWait(10);
        response += socket.readAll();
    }
    return response;
}

QByteArray exchange(QLocalSocket &socket, const QByteArray &request)
{
    socket.write(request);
    return readLine(socket);
}

}  // namespace

class TestCore : public QObject {
    Q_OBJECT
private slots:
    void geomStackIsOneGraph()
    {
        const Topology t = buildTopology(inputs());
        QCOMPARE(t.ofKind("disk").size(), 6);
        QCOMPARE(t.node("partition:ada0p3")->str("type"), QString("freebsd-zfs"));
        QCOMPARE(t.node("disk:ada0")->str("ident"), QString("SER-ada0"));
        // The mirror sits on two disks and carries a pool: disk -> gmirror -> vdev -> pool -> dataset -> mount.
        QCOMPARE(t.node("geom:mirror/gm0")->kind, QString("geom"));
        const QStringList up = t.allAbove("disk:ada2");
        for (const char *id : {"geom:mirror/gm0", "vdev:scratch/201", "pool:scratch", "dataset:scratch", "mount:/scratch"})
            QVERIFY2(up.contains(id), id);
        QVERIFY(!up.contains("pool:tank"));
        QCOMPARE(rootDisks(t, "mount:/scratch"), QStringList({"disk:ada2", "disk:ada3"}));
        // Nested mounts depend on their parents.
        QVERIFY(t.allAbove("mount:/tank").contains("mount:/tank/home/alice"));
        QVERIFY(t.above("snapshot:tank/home@monday").contains("dataset:tank/clone"));
    }

    void contentDetectionKeepsItsSource()
    {
        const Topology t = buildTopology(inputs());
        QCOMPARE(t.node("partition:ada0p3")->str("content"), QString("zfs-member"));
        QCOMPARE(t.node("partition:ada0p2")->str("content"), QString("swap"));
        QCOMPARE(t.node("partition:ada0p2")->str("contentSource"), QString("active swap"));
        QCOMPARE(t.node("partition:ada0p1")->str("contentSource"), QString("mounted"));
        QCOMPARE(t.node("partition:ada1p1")->str("contentSource"), QString("fstyp"));
        QCOMPARE(t.node("partition:ada1p2")->str("contentSource"), QString("partition type (not verified)"));
        QCOMPARE(contentOf(t, "partition:da0s1"), QString("msdosfs"));
        QCOMPARE(mountsOf(t, "partition:ada0p1"), QStringList{"mount:/boot/efi"});
        QVERIFY(contentOf(t, "disk:ada2").isEmpty());
    }

    void healthUnknownIsNotHealthy()
    {
        const Topology t = buildTopology(inputs());
        QCOMPARE(t.node("disk:ada0")->attrs["health"].toObject()["status"].toString(), QString("unknown"));
        const QJsonObject ok = parseSmartctlJson(R"({"smart_status":{"passed":true},"temperature":{"current":31}})");
        QCOMPARE(ok["status"].toString(), QString("ok"));
        QCOMPARE(ok["temperatureC"].toInt(), 31);
        const QJsonObject bad = parseSmartctlJson(R"({"smart_status":{"passed":true},"ata_smart_attributes":{"table":[
            {"id":5,"name":"Reallocated_Sector_Ct","raw":{"value":12}}]}})");
        QCOMPARE(bad["status"].toString(), QString("warning"));
        const QJsonObject bridge = parseSmartctlJson(R"({"smartctl":{"messages":[{"string":"Unknown USB bridge","severity":"error"}]}})");
        QCOMPARE(bridge["status"].toString(), QString("unknown"));
        QCOMPARE(bridge["reason"].toString(), QString("Unknown USB bridge"));
        const QJsonObject nvme = parseNvmeHealthLog(
            "SMART/Health Information Log\n============================\n"
            "Critical Warning State:         0x00\n Available spare:               0\n"
            "Temperature:                    310 K, 36.85 C, 98.33 F\nAvailable spare:                100\n"
            "Percentage used:                95\nMedia errors:                   0\n");
        QCOMPARE(nvme["status"].toString(), QString("warning"));
        QCOMPARE(nvme["temperatureC"].toInt(), 37);
        QCOMPARE(nvme["availableSparePercent"].toInt(), 100);
        QCOMPARE(parseNvmeHealthLog("garbage")["status"].toString(), QString("unknown"));
    }

    void camTransport()
    {
        const QString text =
            "scbus0 on ahcich0 bus 0:\n<Samsung SSD 860 EVO 1TB RVT04B6Q>  at scbus0 target 0 lun 0 (pass0,ada0)\n"
            "<>                                 at scbus0 target -1 lun ffffffff ()\n"
            "scbus7 on umass-sim0 bus 0:\n<USB SanDisk 3.2Gen1 1.00>         at scbus7 target 0 lun 0 (da0,pass2)\n"
            "scbus8 on nvme0 bus 0:\n<Force MP510>                            at scbus8 target 0 lun 1 (pass3,nda0)\n"
            "scbus9 on nvme2 bus 0:\n<Other NVMe>                             at scbus9 target 0 lun 3 (nvd7,pass4)\n";
        const auto m = parseCamDevlist(text);
        QCOMPARE(m.value("ada0"), QString("SATA"));
        QCOMPARE(m.value("da0"), QString("USB"));
        QCOMPARE(m.value("nda0"), QString("NVMe"));
        QVERIFY(!m.contains("pass0"));
        const auto controllers = parseCamNvmeControllers(text);
        QCOMPARE(controllers.value("nda0"), QString("nvme0"));
        QCOMPARE(controllers.value("nvd7"), QString("nvme2"));
        QVERIFY(!controllers.contains("ada0"));
        QVERIFY(!controllers.contains("pass3"));
    }

    void layoutFindsFreeSpaceAndMisalignment()
    {
        const Topology t = buildTopology(inputs());
        const Layout l = partitionLayout(t, "disk:ada0");
        QVERIFY(l.valid);
        QCOMPARE(l.scheme, QString("GPT"));
        QCOMPARE(l.regions.size(), 4);  // p1, p2, free, p3
        QVERIFY(l.regions[2].free);
        QCOMPARE(l.regions[2].start, 4726824);
        QCOMPARE(l.regions[2].end, 8388607);
        QVERIFY(l.regions[0].aligned);
        const Layout usb = partitionLayout(t, "disk:da0");
        QVERIFY(!usb.regions[0].aligned);  // starts at sector 63
        QVERIFY(!partitionLayout(t, "disk:ada2").valid);
    }

    void warnings()
    {
        const QVector<Warning> ws = topologyWarnings(buildTopology(inputs()));
        auto has = [&](const QString &needle) {
            for (const Warning &w : ws)
                if (w.text.contains(needle))
                    return true;
            return false;
        };
        QVERIFY(has("Pool tank is 85% full"));
        QVERIFY(has("3 checksum errors"));
        QVERIFY(has("da0s1 does not start on a 4 KiB boundary"));
        // scratch is a single vdev as far as ZFS knows, even though GEOM mirrors it underneath.
        QVERIFY(has("Pool scratch: data vdev mirror/gm0 has no redundancy"));
        QVERIFY(!has("Pool tank: data vdev"));
    }

    void jsonRoundTripPreservesFingerprints()
    {
        const Topology a = buildTopology(inputs());
        const Topology b = Topology::fromJson(QJsonDocument::fromJson(QJsonDocument(a.toJson()).toJson()).object());
        QCOMPARE(a.digest(), b.digest());
        QCOMPARE(a.fingerprint("mount:/tank/home"), b.fingerprint("mount:/tank/home"));
    }

    void actionsExplainWhyTheyAreDisabled()
    {
        const Topology t = buildTopology(inputs());
        auto action = [&](const QString &node, const QString &op) {
            for (const Action &a : actionsFor(t, node))
                if (a.op == op)
                    return a;
            return Action{};
        };
        QVERIFY(action("partition:da0s1", "mount").enabled);
        QVERIFY(action("partition:ada0p3", "mount").reason.contains("ZFS pool"));
        QVERIFY(action("disk:ada0", "mount").reason.contains("partition table"));
        QVERIFY(action("mount:/tank/home", "unmount").reason.contains("/tank/home/alice"));
        QVERIFY(action("mount:/tank/home/alice", "unmount").enabled);
        QVERIFY(!action("mount:/", "unmount").enabled);
        QVERIFY(action("dataset:tank/legacy", "mount").reason.contains("legacy"));
        QCOMPARE(action("partition:ada0p1", "unmount").target, QString("mount:/boot/efi"));
        QVERIFY(action("pool:tank", "zpool.scrub").enabled);
        RawInputs in = inputs();
        in.zpoolStatusJson = zpoolStatus(true);
        QVERIFY(actionsFor(buildTopology(in), "pool:tank").first().reason.contains("already in progress"));
    }

    void mountPlan()
    {
        const Topology t = buildTopology(inputs());
        Plan p = makePlan(t, "mount", "partition:da0s1", {{"mountpoint", "/media/stick"}, {"readonly", true}}, ctx());
        QVERIFY(p.executable());
        QCOMPARE(p.steps.size(), 1);
        QCOMPARE(p.steps[0].argv, QStringList({"mount", "-t", "msdosfs", "-o", "ro", "/dev/da0s1", "/media/stick"}));
        QVERIFY(p.locks.contains("disk:da0"));
        QVERIFY(p.fingerprints.contains("disk:da0"));
        // Hostile or wrong mount points never reach a command line.
        for (const char *bad : {"", "relative", "/nonexistent", "/tank", "/mnt/../etc"}) {
            p = makePlan(t, "mount", "partition:da0s1", {{"mountpoint", bad}}, ctx());
            QVERIFY2(!p.executable() && p.steps.isEmpty(), bad);
        }
        p = makePlan(t, "mount", "partition:ada0p3", {{"mountpoint", "/mnt"}}, ctx());
        QVERIFY(!p.executable());
        QVERIFY(!makePlan(t, "format", "disk:ada0", {}, ctx()).executable());
        QVERIFY(!makePlan(t, "mount", "disk:gone", {{"mountpoint", "/mnt"}}, ctx()).executable());
    }

    void recursiveSnapshotListsExactObjects()
    {
        const Topology t = buildTopology(inputs());
        Plan p = makePlan(t, "zfs.snapshot", "dataset:tank/home", {{"name", "pre-upgrade"}, {"recursive", true}}, ctx());
        QVERIFY(p.executable());
        QCOMPARE(p.affected, QStringList({"tank/home@pre-upgrade", "tank/home/alice@pre-upgrade"}));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "snapshot", "-r", "tank/home@pre-upgrade"}));
        QCOMPARE(p.danger, Danger::Routine);
        QVERIFY(!makePlan(t, "zfs.snapshot", "dataset:tank/home", {{"name", "monday"}}, ctx()).executable());
        for (const char *bad : {"", "-r", "a b", "x@y", "a/b", "$(reboot)"})
            QVERIFY2(!makePlan(t, "zfs.snapshot", "dataset:tank/home", {{"name", bad}}, ctx()).executable(), bad);
    }

    void stalePlansAreRefused()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        const Plan p = makePlan(t, "mount", "partition:da0s1", {{"mountpoint", "/media/stick"}}, ctx());
        QVERIFY(validatePlan(p, t, ctx()).isEmpty());

        // Usage counters changing is not a reason to refuse.
        RawInputs busy = in;
        busy.mounts[0].used += 4096;
        busy.zpoolList.replace("\t850\t", "\t851\t");
        QVERIFY(validatePlan(p, buildTopology(busy), ctx()).isEmpty());

        // A different stick in the same slot is.
        RawInputs swapped = in;
        swapped.geomXml.replace("USB123", "USB999");
        QVERIFY(validatePlan(p, buildTopology(swapped), ctx()).contains("disk:da0 changed"));

        // So is someone mounting it in the meantime.
        RawInputs mounted = in;
        mounted.mounts.push_back({"/dev/da0s1", "/mnt", "msdosfs", {"rw"}, 1, 1, 0});
        QVERIFY(validatePlan(p, buildTopology(mounted), ctx()).contains("Already mounted"));

        // And a recursive snapshot whose set of datasets grew.
        const Plan snap = makePlan(t, "zfs.snapshot", "dataset:tank/home", {{"name", "s1"}, {"recursive", true}}, ctx());
        RawInputs grown = in;
        grown.zfsList += QStringList{"tank/home/bob", "filesystem", "1", "1", "1", "/tank/home/bob", "no", "-", "lz4", "1.00", "off", "on", "off", "gb"}.join('\t') + '\n';
        QVERIFY(!validatePlan(snap, buildTopology(grown), ctx()).isEmpty());
    }

    void planJsonRoundTrip()
    {
        const Topology t = buildTopology(inputs());
        Plan p = makePlan(t, "unmount", "mount:/tank/home/alice", {}, ctx());
        p.id = "abc";
        p.created = QDateTime::fromString("2026-01-02T03:04:05Z", Qt::ISODate);
        const Plan q = Plan::fromJson(QJsonDocument::fromJson(QJsonDocument(p.toJson()).toJson()).object());
        QCOMPARE(q.id, p.id);
        QCOMPARE(q.danger, Danger::Caution);
        QCOMPARE(q.steps[0].argv, QStringList({"zfs", "unmount", "tank/home/alice"}));
        QCOMPARE(q.fingerprints, p.fingerprints);
        QCOMPARE(q.warnings, p.warnings);
        QCOMPARE(q.created, p.created);
    }

    void destructivePlanNeedsSerialAndAnIdleDevice()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        const Plan p = makePlan(t, "gpart.destroy", "disk:da0", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("B123"));  // serial USB123
        QVERIFY(!p.confirmPrompt.contains("B123"));
        QCOMPARE(p.affected, QStringList{"da0s1"});
        QCOMPARE(p.steps.size(), 2);
        // The table is saved first, and the destroy step is not interruptible.
        QCOMPARE(p.steps[0].argv, QStringList({"gpart", "backup", "da0"}));
        QCOMPARE(p.steps[0].capture, QString("gpart-backup-da0"));
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "destroy", "-F", "da0"}));
        QVERIFY(!p.steps[1].cancelSafe);
        bool sawData = false;
        for (const Fact &f : p.facts)
            sawData = sawData || (f.label == "Current data" && f.value.contains("da0s1: msdosfs"));
        QVERIFY(sawData);
        const Plan q = Plan::fromJson(p.toJson());
        QCOMPARE(q.steps[0].capture, p.steps[0].capture);
        QCOMPARE(q.confirmToken, p.confirmToken);

        // A disk carrying a mounted filesystem, swap and a pool member is refused, with each reason.
        const Plan busy = makePlan(t, "gpart.destroy", "disk:ada0", {}, ctx());
        QVERIFY(!busy.executable());
        QVERIFY(busy.steps.isEmpty());
        const QString why = busy.blockers.join('\n');
        QVERIFY2(why.contains("Unmount /boot/efi first"), qPrintable(why));
        QVERIFY2(why.contains("Turn off swap on ada0p2"), qPrintable(why));
        QVERIFY2(why.contains("ZFS pool 'tank'"), qPrintable(why));
        QVERIFY2(!why.contains("/tank/home"), qPrintable(why));  // covered by the pool reason

        // A filesystem from another disk mounted inside this pool is not this device's to unmount.
        RawInputs nested = in;
        nested.mounts.push_back({"/dev/da0s1", "/tank/stick", "msdosfs", {"rw"}, 1, 1, 0});
        const Topology nt = buildTopology(nested);
        QVERIFY(nt.allAbove("partition:ada0p3").contains("mount:/tank/stick"));  // reachable through the hierarchy
        const QString poolWhy = makePlan(nt, "gpart.delete", "partition:ada0p3", {}, ctx()).blockers.join('\n');
        QVERIFY2(poolWhy.contains("ZFS pool 'tank'") && !poolWhy.contains("/tank/stick"), qPrintable(poolWhy));
        QVERIFY(makePlan(nt, "gpart.delete", "partition:da0s1", {}, ctx()).blockers.join('\n').contains("Unmount /tank/stick first"));
        QVERIFY(!busy.warnings.filter("boot partition").isEmpty());

        // Members of a gmirror and devices without a table.
        QVERIFY(!makePlan(t, "gpart.destroy", "disk:ada2", {}, ctx()).executable());
        for (const Action &a : actionsFor(t, "disk:ada2"))
            QVERIFY(a.op != "gpart.destroy");
        for (const Action &a : actionsFor(t, "disk:ada0"))
            if (a.op == "gpart.destroy")
                QVERIFY(!a.enabled && !a.reason.isEmpty());

        // Something unknown has a partition open for writing.
        RawInputs open = in;
        open.geomXml.replace("<mode>r0w0e0</mode><name>da0s1</name>", "<mode>r1w1e0</mode><name>da0s1</name>");
        QVERIFY(makePlan(buildTopology(open), "gpart.destroy", "disk:da0", {}, ctx()).blockers.join(' ').contains("open for writing"));

        // A different stick in the same slot invalidates the reviewed plan.
        RawInputs swapped = in;
        swapped.geomXml.replace("USB123", "USB999");
        QVERIFY(!validatePlan(p, buildTopology(swapped), ctx()).isEmpty());
        QVERIFY(validatePlan(p, t, ctx()).isEmpty());

        // Without a serial number the device name has to be typed instead.
        RawInputs anon = in;
        anon.geomXml.replace("<ident>USB123</ident>", "");
        QCOMPARE(makePlan(buildTopology(anon), "gpart.destroy", "disk:da0", {}, ctx()).confirmToken, QString("da0"));
    }

    // ---- Partition tables ----

    void partitionTableCreateAndRepair()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        Plan p = makePlan(t, "gpart.create", "disk:ada4", {{"scheme", "gpt"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("ada4"));  // serial SER-ada4
        QCOMPARE(p.steps.size(), 1);
        QCOMPARE(p.steps[0].argv, QStringList({"gpart", "create", "-s", "gpt", "ada4"}));
        QVERIFY(!p.steps[0].cancelSafe);
        QVERIFY(!makePlan(t, "gpart.create", "disk:ada4", {{"scheme", "MBR"}}, ctx()).warnings.filter("legacy").isEmpty());
        for (const char *bad : {"", "zfs", "gpt -F", "GPT;"})
            QVERIFY2(!makePlan(t, "gpart.create", "disk:ada4", {{"scheme", bad}}, ctx()).executable(), bad);
        QVERIFY(makePlan(t, "gpart.create", "disk:da0", {{"scheme", "GPT"}}, ctx()).blockers.join(' ').contains("already has a MBR partition table"));
        QVERIFY(makePlan(t, "gpart.create", "disk:ada2", {{"scheme", "GPT"}}, ctx()).blockers.join(' ').contains("GEOM MIRROR"));

        // MBR and BSD cannot describe more than 2^32 sectors.
        RawInputs big = in;
        QVERIFY(big.geomXml.contains("<name>ada4</name><mediasize>1024000020992</mediasize>"));
        big.geomXml.replace("<name>ada4</name><mediasize>1024000020992</mediasize>", "<name>ada4</name><mediasize>3298534883328</mediasize>");
        const Topology bt = buildTopology(big);
        QVERIFY(makePlan(bt, "gpart.create", "disk:ada4", {{"scheme", "MBR"}}, ctx()).blockers.join(' ').contains("use GPT"));
        QVERIFY(makePlan(bt, "gpart.create", "disk:ada4", {{"scheme", "GPT"}}, ctx()).executable());

        auto action = [](const Topology &topo, const QString &node, const QString &op) {
            for (const Action &a : actionsFor(topo, node))
                if (a.op == op)
                    return a;
            return Action{};
        };
        const Action create = action(t, "disk:ada4", "gpart.create");
        QVERIFY(create.enabled);
        QCOMPARE(create.params[0].choices, QStringList({"GPT", "MBR", "BSD"}));
        QVERIFY(action(t, "disk:da0", "gpart.create").op.isEmpty());
        QVERIFY(action(t, "partition:ada0p1", "gpart.create").op.isEmpty());  // not offered on ordinary partitions

        // Repair is offered only for a table the kernel reports as corrupt.
        QVERIFY(action(t, "disk:da0", "gpart.recover").op.isEmpty());
        QVERIFY(!makePlan(t, "gpart.recover", "disk:da0", {}, ctx()).executable());
        RawInputs corrupt = in;
        corrupt.geomXml.replace("<last>60125183</last><state>OK</state>", "<last>60125183</last><state>CORRUPT</state>");
        const Topology ct = buildTopology(corrupt);
        QVERIFY(action(ct, "disk:da0", "gpart.recover").enabled);
        p = makePlan(ct, "gpart.recover", "disk:da0", {}, ctx());
        QVERIFY(p.executable());
        QCOMPARE(p.steps[0].argv, QStringList({"gpart", "recover", "da0"}));
        QCOMPARE(p.danger, Danger::Caution);
    }

    void addPartitionInFreeSpace()
    {
        const Topology t = buildTopology(inputs());
        Action add;
        for (const Action &a : actionsFor(t, "disk:ada0"))
            if (a.op == "gpart.add")
                add = a;
        QVERIFY(add.enabled);
        // ada0 has one gap, between p2 and p3.
        QCOMPARE(add.params[0].choices.size(), 1);
        const QString region = add.params[0].choices.first();
        QVERIFY2(region.startsWith("4726824 "), qPrintable(region));
        QCOMPARE(add.params.last().name, QString("label"));  // GPT

        // Whole region: start moves up to the next 1 MiB boundary, size is a multiple of 4 KiB.
        Plan p = makePlan(t, "gpart.add", "disk:ada0", {{"region", region}, {"type", "freebsd-ufs"}, {"label", "data"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Caution);
        QVERIFY(p.confirmToken.isEmpty());  // nothing existing is destroyed
        QCOMPARE(p.steps.size(), 2);
        QCOMPARE(p.steps[0].capture, QString("gpart-backup-ada0"));
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "add", "-t", "freebsd-ufs", "-b", "4728832", "-s", "3659776", "-l", "data", "ada0"}));
        QCOMPARE(4728832 % 2048, 0);
        QCOMPARE(4728832 + 3659776 - 1, 8388607);  // ends exactly where the gap ends
        QVERIFY(!p.steps[1].cancelSafe);

        p = makePlan(t, "gpart.add", "disk:ada0", {{"region", region}, {"type", "freebsd-swap"}, {"size", "1G"}}, ctx());
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "add", "-t", "freebsd-swap", "-b", "4728832", "-s", "2097152", "ada0"}));
        QCOMPARE(makePlan(t, "gpart.add", "disk:ada0", {{"region", region}, {"type", "efi"}, {"size", "1.5 gib"}}, ctx()).steps[1].argv[7], QString("3145728"));

        auto why = [&](QJsonObject params) {
            if (!params.contains("region")) params["region"] = region;
            if (!params.contains("type")) params["type"] = "freebsd-ufs";
            const Plan q = makePlan(t, "gpart.add", "disk:ada0", params, ctx());
            return q.steps.isEmpty() ? q.blockers.join(' ') : QString("<executable>");
        };
        QVERIFY(why({{"size", "5G"}}).contains("at most"));
        QVERIFY(why({{"size", "lots"}}).contains("number with a unit"));
        QVERIFY(why({{"size", "100"}}).contains("number with a unit"));
        QVERIFY(why({{"size", "-1G"}}).contains("number with a unit"));
        QVERIFY(why({{"type", "freebsd"}}).contains("not a partition type"));  // an MBR type
        QVERIFY(why({{"type", "freebsd-ufs -F"}}).contains("not a partition type"));
        QVERIFY(why({{"label", "has space"}}).contains("Labels may contain"));
        QVERIFY(why({{"label", "efi-ada0"}}).contains("already in use"));
        QVERIFY(why({{"region", "40 — somewhere else"}}).contains("no longer exists"));
        QVERIFY(why({{"region", ""}}).contains("no longer exists"));

        // A full table offers the action disabled, with the reason.
        for (const Action &a : actionsFor(t, "disk:da0"))
            if (a.op == "gpart.add")
                QVERIFY(!a.enabled && a.reason.contains("no free space"));
        QVERIFY(!makePlan(t, "gpart.add", "disk:ada4", {{"region", region}, {"type", "freebsd-ufs"}}, ctx()).executable());  // no table
    }

    void deleteResizeAndRelabelPartitions()
    {
        const Topology t = buildTopology(inputs());

        // Delete: destructive, typed confirmation, blocked while in use.
        Plan p = makePlan(t, "gpart.delete", "partition:da0s1", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("B123"));
        QCOMPARE(p.steps[0].capture, QString("gpart-backup-da0"));
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "delete", "-i", "1", "da0"}));
        QCOMPARE(makePlan(t, "gpart.delete", "partition:ada1p2", {}, ctx()).steps[1].argv, QStringList({"gpart", "delete", "-i", "2", "ada1"}));
        QVERIFY(makePlan(t, "gpart.delete", "partition:ada0p1", {}, ctx()).blockers.join(' ').contains("Unmount /boot/efi"));
        QVERIFY(makePlan(t, "gpart.delete", "partition:ada0p3", {}, ctx()).blockers.join(' ').contains("ZFS pool 'tank'"));
        QVERIFY(!makePlan(t, "gpart.delete", "disk:ada0", {}, ctx()).executable());

        // Grow into the gap after p2: allowed while in use, no typed confirmation, start does not move.
        p = makePlan(t, "gpart.resize", "partition:ada0p2", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Caution);
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "resize", "-i", "2", "-s", "7856088", "ada0"}));
        QCOMPARE(532520 + 7856088, 8388608);  // up to, not into, p3
        QVERIFY(!p.warnings.filter("growfs").isEmpty());
        QVERIFY(makePlan(t, "gpart.resize", "partition:ada0p2", {{"size", "100G"}}, ctx()).blockers.join(' ').contains("at most"));
        QVERIFY(makePlan(t, "gpart.resize", "partition:ada0p3", {}, ctx()).blockers.join(' ').contains("no free space directly after"));
        QVERIFY(makePlan(t, "gpart.resize", "partition:ada0p2", {{"size", "big"}}, ctx()).blockers.join(' ').contains("number with a unit"));

        // Shrinking destroys what lies beyond the new end: destructive, and refused while in use.
        p = makePlan(t, "gpart.resize", "partition:ada1p2", {{"size", "1G"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("ada1"));
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "resize", "-i", "2", "-s", "2097152", "ada1"}));
        QVERIFY(makePlan(t, "gpart.resize", "partition:ada0p2", {{"size", "1G"}}, ctx()).blockers.join(' ').contains("Turn off swap"));

        // Type and label.
        p = makePlan(t, "gpart.modify", "partition:ada1p1", {{"type", "efi"}, {"label", "boot1"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "modify", "-i", "1", "-l", "boot1", "ada1"}));  // type unchanged, so not passed
        p = makePlan(t, "gpart.modify", "partition:ada1p2", {{"type", "freebsd-ufs"}}, ctx());
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "modify", "-i", "2", "-t", "freebsd-ufs", "ada1"}));
        QVERIFY(!p.warnings.filter("does not convert").isEmpty());
        QVERIFY(makePlan(t, "gpart.modify", "partition:ada1p1", {{"type", "efi"}, {"label", "efi-ada1"}}, ctx()).blockers.join(' ').contains("Nothing would change"));
        // /boot/efi and fstab use /dev/gpt/efi-ada0: relabelling would cut them off.
        const QString used = makePlan(t, "gpart.modify", "partition:ada0p1", {{"label", "other"}}, ctx()).blockers.join(' ');
        QVERIFY2(used.contains("/dev/gpt/efi-ada0") && used.contains("/boot/efi"), qPrintable(used));
        QVERIFY(makePlan(t, "gpart.modify", "partition:da0s1", {{"label", "x"}}, ctx()).blockers.join(' ').contains("Only GPT"));
        QVERIFY(makePlan(t, "gpart.modify", "partition:ada1p1", {{"label", "a;b"}}, ctx()).blockers.join(' ').contains("Labels may contain"));

        QStringList ops;
        for (const Action &a : actionsFor(t, "partition:ada0p1"))
            ops << a.op + (a.enabled ? "" : "!");
        for (const char *op : {"gpart.delete!", "gpart.resize", "gpart.modify"})
            QVERIFY2(ops.contains(op), op);
    }

    void formatPlans()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        auto argvOf = [&](const QString &op, const QString &node, const QJsonObject &params) {
            const Plan q = makePlan(t, op, node, params, ctx());
            return q.steps.isEmpty() ? QStringList{"BLOCKED: " + q.blockers.join(' ')} : q.steps[0].argv;
        };

        // UFS: journaling by default, options map to newfs flags.
        Plan p = makePlan(t, "format.ufs", "partition:da0s1", {{"label", "data"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("B123"));
        QCOMPARE(p.steps.size(), 1);
        QCOMPARE(p.steps[0].argv, QStringList({"newfs", "-j", "-L", "data", "/dev/da0s1"}));
        QVERIFY(!p.steps[0].cancelSafe);
        QVERIFY(!p.warnings.filter("Change it to freebsd-ufs").isEmpty());  // partition type is fat32
        QVERIFY(p.preview.isEmpty() && !p.locks.contains("file:/etc/fstab"));
        QCOMPARE(argvOf("format.ufs", "partition:da0s1", {{"journal", false}, {"trim", true}}), QStringList({"newfs", "-U", "-t", "/dev/da0s1"}));
        QCOMPARE(argvOf("format.ufs", "partition:da0s1", {{"journal", false}, {"softupdates", false}}), QStringList({"newfs", "/dev/da0s1"}));
        QCOMPARE(argvOf("format.ufs", "disk:ada4", {}), QStringList({"newfs", "-j", "/dev/ada4"}));  // a whole blank disk

        // Format, mount now, and mount at boot: fstab is edited last and uses the new label.
        p = makePlan(t, "format.ufs", "partition:da0s1", {{"label", "data"}, {"mountpoint", "/media/stick"}, {"fstab", true}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps.size(), 3);
        QCOMPARE(p.steps[1].argv, QStringList({"mount", "-t", "ufs", "/dev/da0s1", "/media/stick"}));
        QCOMPARE(p.steps[2].edit["line"].toString(), QString("/dev/ufs/data\t/media/stick\tufs\trw\t2\t2"));
        QVERIFY(p.preview.contains("+ /dev/ufs/data"));
        QVERIFY(p.locks.contains("file:/etc/fstab"));
        // The old msdosfs/STICK label disappears with the old filesystem, so it is never used.
        p = makePlan(t, "format.ufs", "partition:da0s1", {{"mountpoint", "/media/stick"}, {"fstab", true}}, ctx());
        QVERIFY(p.steps[2].edit["line"].toString().startsWith("/dev/da0s1\t"));
        QVERIFY(!p.warnings.filter("raw device name").isEmpty());
        p = makePlan(t, "format.ufs", "partition:da0s1", {{"mountpoint", "/media/stick"}}, ctx());
        QCOMPARE(p.steps.size(), 2);

        QVERIFY(argvOf("format.ufs", "partition:da0s1", {{"fstab", true}})[0].contains("Give a mount point"));
        QVERIFY(argvOf("format.ufs", "partition:da0s1", {{"mountpoint", "/nonexistent"}})[0].contains("not an existing directory"));
        QVERIFY(argvOf("format.ufs", "partition:da0s1", {{"mountpoint", "/tank"}})[0].contains("already mounted"));
        QVERIFY(argvOf("format.ufs", "partition:da0s1", {{"mountpoint", "/data"}, {"fstab", true}})[0].contains("BLOCKED"));
        QVERIFY(argvOf("format.ufs", "partition:da0s1", {{"label", "a b"}})[0].contains("UFS labels"));
        QVERIFY(argvOf("format.ufs", "partition:da0s1", {{"label", "x -O 1"}})[0].contains("UFS labels"));

        // FAT.
        QCOMPARE(argvOf("format.msdosfs", "partition:ada1p1", {{"label", "EFISYS"}, {"fattype", "32"}}),
                 QStringList({"newfs_msdos", "-F", "32", "-c", "4", "-L", "EFISYS", "/dev/ada1p1"}));  // 260 MiB: 2 KiB clusters
        {
            RawInputs tiny = in;  // FAT32 cannot exist on 16 MiB
            QVERIFY(tiny.geomXml.contains("<name>ada1p1</name><mediasize>272629760</mediasize>"));
            tiny.geomXml.replace("<name>ada1p1</name><mediasize>272629760</mediasize>", "<name>ada1p1</name><mediasize>16777216</mediasize>");
            const Plan small = makePlan(buildTopology(tiny), "format.msdosfs", "partition:ada1p1", {{"fattype", "32"}}, ctx());
            QVERIFY(!small.executable() && small.blockers.join(QLatin1Char(' ')).contains("too small for FAT32"));
            QVERIFY(makePlan(buildTopology(tiny), "format.msdosfs", "partition:ada1p1", {{"fattype", "auto"}}, ctx()).executable());
        }
        QCOMPARE(argvOf("format.msdosfs", "partition:ada1p1", {}), QStringList({"newfs_msdos", "/dev/ada1p1"}));
        QVERIFY(argvOf("format.msdosfs", "partition:ada1p1", {{"label", "efisys"}})[0].contains("FAT labels"));
        QVERIFY(argvOf("format.msdosfs", "partition:ada1p1", {{"fattype", "64"}})[0].contains("Choose FAT12"));
        // A label another filesystem already has would make /dev/msdosfs/<label> ambiguous; reusing its own is fine.
        QVERIFY(argvOf("format.msdosfs", "partition:ada1p1", {{"label", "STICK"}})[0].contains("already used by another filesystem"));
        QCOMPARE(argvOf("format.msdosfs", "partition:da0s1", {{"label", "STICK"}}), QStringList({"newfs_msdos", "-L", "STICK", "/dev/da0s1"}));

        // Never while in use, never on a device that holds a partition table.
        QVERIFY(argvOf("format.ufs", "partition:ada0p1", {})[0].contains("Unmount /boot/efi"));
        QVERIFY(argvOf("format.ufs", "partition:ada0p3", {})[0].contains("ZFS pool 'tank'"));
        QVERIFY(argvOf("format.ufs", "disk:ada0", {})[0].contains("holds a partition table"));
        QVERIFY(argvOf("format.ufs", "label:gpt/efi-ada0", {})[0].contains("BLOCKED"));

        auto ops = [](const Topology &topo, const QString &node) {
            QStringList l;
            for (const Action &a : actionsFor(topo, node))
                l << a.op + (a.enabled ? "" : "!");
            return l;
        };
        QVERIFY(ops(t, "partition:ada1p2").contains("format.ufs") && ops(t, "partition:ada1p2").contains("format.msdosfs"));
        QVERIFY(ops(t, "disk:ada4").contains("format.ufs"));
        QVERIFY(ops(t, "partition:ada0p1").contains("format.ufs!"));
        QVERIFY(ops(t, "disk:ada0").filter("format.").isEmpty());

        // A missing tool disables the action and says how to get it.
        RawInputs bare = in;
        bare.capabilities = {QJsonObject{{"id", "fs.msdosfs"}, {"available", false}, {"detail", "Missing: newfs_msdos."}, {"hint", "pkg install example"}},
                             QJsonObject{{"id", "fs.ufs"}, {"available", true}}};
        const Topology bt = buildTopology(bare);
        QVERIFY(ops(bt, "partition:ada1p2").contains("format.msdosfs!") && ops(bt, "partition:ada1p2").contains("format.ufs"));
        const Plan missing = makePlan(bt, "format.msdosfs", "partition:ada1p2", {}, ctx());
        QVERIFY(!missing.executable());
        QVERIFY2(missing.blockers.join(' ').contains("Missing: newfs_msdos. pkg install example"), qPrintable(missing.blockers.join(' ')));
    }

    // ---- ext2/3/4 ----
    // Feature lines below are real `dumpe2fs -h` output from e2fsprogs 1.47.4.

    void extCompatibilityFollowsTheKernelsFeatureLists()
    {
        auto verdict = [](const QString &features, const QString &state = "clean") {
            return extCompatibility(features.split(' ', Qt::SkipEmptyParts), state);
        };
        const QString ext2 = "ext_attr resize_inode dir_index filetype sparse_super large_file";
        const QString ext4 = "has_journal ext_attr resize_inode dir_index orphan_file filetype extent 64bit flex_bg "
                             "metadata_csum_seed sparse_super large_file huge_file dir_nlink extra_isize metadata_csum";
        QCOMPARE(verdict(ext2).native, QString("read-write"));
        QCOMPARE(verdict(ext4).native, QString("read-write"));  // mke2fs defaults today; the journal is simply ignored

        // Read-only-compatible features the driver lacks: mountable, but not for writing.
        ExtVerdict v = verdict(ext4 + " quota project");
        QCOMPARE(v.native, QString("read-only"));
        QVERIFY(v.reason.contains("quota, project"));
        // Incompatible features: no mount at all, and only those are named.
        v = verdict(ext4 + " large_dir inline_data encrypt casefold quota bigalloc verity");
        QCOMPARE(v.native, QString("none"));
        QVERIFY2(v.reason.contains("large_dir, inline_data, encrypt, casefold") && !v.reason.contains("quota"), qPrintable(v.reason));
        v = verdict(ext4 + " needs_recovery");
        QCOMPARE(v.native, QString("none"));
        QVERIFY(v.reason.contains("not unmounted cleanly"));
        QCOMPARE(verdict(ext4, "not clean").native, QString("read-only"));

        // Features newer than this table are assumed to break the mount, never assumed harmless.
        QCOMPARE(verdict(ext2 + " shiny_new_thing").native, QString("none"));
        QCOMPARE(verdict(ext2 + " FEATURE_I31").native, QString("none"));
        QCOMPARE(verdict(ext2 + " FEATURE_R20").native, QString("read-only"));
        QCOMPARE(verdict(ext2 + " FEATURE_C9").native, QString("read-write"));

        // What STORM asks mke2fs for is always read-write mountable.
        for (const char *version : {"ext2", "ext3", "ext4"}) {
            QStringList f = extCreateFeatures(version).split(',');
            QCOMPARE(f.takeFirst(), QString("none"));
            QCOMPARE(extCompatibility(f, "clean").native, QString("read-write"));
        }
        QVERIFY(extCreateFeatures("ext4").contains("extent") && !extCreateFeatures("ext3").contains("extent"));
        QVERIFY(extCreateFeatures("ext5").isEmpty());

        const QJsonObject sb = parseDumpe2fs(
            "Filesystem volume name:   <none>\nLast mounted on:          <not available>\n"
            "Filesystem UUID:          0add1c19-df5d-4315-9c90-1dbaa105cf86\nFilesystem magic number:  0xEF53\n"
            "Filesystem features:      has_journal ext_attr resize_inode dir_index filetype extent 64bit flex_bg sparse_super large_file\n"
            "Filesystem flags:         signed_directory_hash \nFilesystem state:         clean\n");
        QCOMPARE(sb["state"].toString(), QString("clean"));
        QVERIFY(sb["features"].toString().startsWith("has_journal ext_attr"));
        QVERIFY(!sb.contains("label"));
        QVERIFY(parseDumpe2fs("dumpe2fs: No such file or directory while trying to open /nonexistent\n").isEmpty());
    }

    void extFilesystemsInPlans()
    {
        const QString good = "Filesystem features:      has_journal ext_attr dir_index filetype extent 64bit flex_bg sparse_super large_file\nFilesystem state:         clean\n";
        auto with = [&](const QString &dump, bool mounted = false) {
            RawInputs in = inputs();
            in.fstyp.insert("ada1p2", "ext2fs");
            if (!dump.isEmpty())
                in.dumpe2fs.insert("ada1p2", dump);
            if (mounted)
                in.mounts.push_back({"/dev/ada1p2", "/mnt", "ext2fs", {"rw"}, 1, 1, 0});
            return buildTopology(in);
        };
        auto mountWhy = [&](const Topology &t, bool readOnly) {
            const Plan p = makePlan(t, "mount", "partition:ada1p2", {{"mountpoint", "/mnt"}, {"readonly", readOnly}}, ctx());
            return p.executable() ? QString("ok") : p.blockers.join(' ');
        };
        Topology t = with(good);
        QCOMPARE(t.node("partition:ada1p2")->str("ext.native"), QString("read-write"));
        QCOMPARE(mountWhy(t, false), QString("ok"));
        QVERIFY(!makePlan(t, "mount", "partition:ada1p2", {{"mountpoint", "/mnt"}}, ctx()).warnings.filter("journal").isEmpty());

        Topology ro = with(QString(good).replace("large_file", "large_file quota"));
        QVERIFY(mountWhy(ro, false).contains("Mount it read-only instead"));
        QCOMPARE(mountWhy(ro, true), QString("ok"));
        QVERIFY(makePlan(ro, "fstab.add", "partition:ada1p2", {{"mountpoint", "/mnt"}, {"options", "rw"}}, ctx()).blockers.join(' ').contains("read-only"));
        QVERIFY(makePlan(ro, "fstab.add", "partition:ada1p2", {{"mountpoint", "/mnt"}, {"options", "ro"}}, ctx()).executable());

        Topology none = with(QString(good).replace("large_file", "large_file encrypt"));
        QVERIFY(mountWhy(none, false).contains("encrypt"));
        QVERIFY(mountWhy(none, true).contains("encrypt"));

        // Without e2fsprogs the flags are unknown, and the plan says so instead of guessing.
        Topology unknown = with({});
        QVERIFY(unknown.node("partition:ada1p2")->str("ext.native").isEmpty());
        QVERIFY(!makePlan(unknown, "mount", "partition:ada1p2", {{"mountpoint", "/mnt"}}, ctx()).warnings.filter("could not read").isEmpty());

        // Check, repair, resize.
        Plan p = makePlan(t, "fs.check", "partition:ada1p2", {}, ctx());
        QVERIFY(p.executable());
        QCOMPARE(p.steps[0].argv, QStringList({"e2fsck", "-f", "-n", "/dev/ada1p2"}));
        QVERIFY(p.steps[0].okExits.isEmpty());
        QCOMPARE(p.danger, Danger::Routine);
        p = makePlan(t, "fs.check", "partition:ada1p2", {{"mode", "repair safely"}}, ctx());
        QCOMPARE(p.steps[0].argv, QStringList({"e2fsck", "-f", "-p", "/dev/ada1p2"}));
        QCOMPARE(p.steps[0].okExits, (QVector<int>{1, 2}));  // "errors were corrected" is success
        QCOMPARE(Plan::fromJson(p.toJson()).steps[0].okExits, (QVector<int>{1, 2}));
        p = makePlan(t, "fs.check", "partition:ada1p2", {{"mode", "repair everything"}}, ctx());
        QCOMPARE(p.steps[0].argv, QStringList({"e2fsck", "-f", "-y", "/dev/ada1p2"}));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("ada1"));
        QVERIFY(!makePlan(t, "fs.check", "partition:ada1p2", {{"mode", "-y"}}, ctx()).executable());
        QVERIFY(!makePlan(t, "fs.check", "disk:ada4", {}, ctx()).executable());  // nothing there to check
        QVERIFY(makePlan(with(good, true), "fs.check", "partition:ada1p2", {}, ctx()).blockers.join(' ').contains("Unmount /mnt first"));

        p = makePlan(t, "ext.resize", "partition:ada1p2", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"e2fsck", "-f", "-p", "/dev/ada1p2"}));
        QCOMPARE(p.steps[1].argv, QStringList({"resize2fs", "/dev/ada1p2"}));
        QCOMPARE(makePlan(t, "ext.resize", "partition:ada1p2", {{"size", "1G"}}, ctx()).steps[1].argv, QStringList({"resize2fs", "/dev/ada1p2", "1048576K"}));
        QVERIFY(makePlan(t, "ext.resize", "partition:ada1p2", {{"size", "50G"}}, ctx()).blockers.join(' ').contains("Grow the partition first"));

        // Creating: a fixed feature list, so the result does not depend on mke2fs.conf.
        const Topology base = buildTopology(inputs());
        p = makePlan(base, "format.ext", "partition:da0s1", {{"label", "data"}, {"mountpoint", "/media/stick"}, {"fstab", true}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QVERIFY(p.title.contains("as ext4"));
        QCOMPARE(p.steps[0].argv, QStringList({"mke2fs", "-q", "-F", "-t", "ext4", "-O", extCreateFeatures("ext4"), "-L", "data", "/dev/da0s1"}));
        QCOMPARE(p.steps[1].argv, QStringList({"mount", "-t", "ext2fs", "/dev/da0s1", "/media/stick"}));
        QVERIFY(p.steps[2].edit["line"].toString().startsWith("/dev/ext2fs/data\t/media/stick\text2fs\t"));
        p = makePlan(base, "format.ext", "partition:da0s1", {{"version", "ext2"}, {"compatible", false}}, ctx());
        QCOMPARE(p.steps[0].argv, QStringList({"mke2fs", "-q", "-F", "-t", "ext2", "/dev/da0s1"}));
        QVERIFY(!p.warnings.filter("mke2fs's own defaults").isEmpty());
        QVERIFY(!makePlan(base, "format.ext", "partition:da0s1", {{"version", "ext5"}}, ctx()).executable());
        QVERIFY(!makePlan(base, "format.ext", "partition:da0s1", {{"label", "seventeen-chars-x"}}, ctx()).executable());

        // e2fsprogs not installed: every ext tool action is disabled with the install hint.
        RawInputs bare = inputs();
        bare.fstyp.insert("ada1p2", "ext2fs");
        bare.capabilities = {QJsonObject{{"id", "fs.ext.tools"}, {"available", false}, {"detail", "Missing: mke2fs, e2fsck, resize2fs."}, {"hint", "pkg install e2fsprogs-core"}}};
        int disabled = 0;
        for (const Action &a : actionsFor(buildTopology(bare), "partition:ada1p2"))
            if (a.op == "fs.check" || a.op == "ext.resize" || a.op == "format.ext") {
                QVERIFY2(!a.enabled && a.reason.contains("pkg install e2fsprogs-core"), qPrintable(a.op));
                ++disabled;
            }
        QCOMPARE(disabled, 3);
    }

    void ntfsAndExfatGoThroughFuse()
    {
        auto with = [&](const QString &fs, bool fuseLoaded = false) {
            RawInputs in = inputs();
            in.fstyp.insert("ada1p2", fs);
            in.fusefsLoaded = fuseLoaded;
            return buildTopology(in);
        };
        // NTFS: the module is loaded as a visible step, then ntfs-3g does the mount.
        Topology t = with("ntfs");
        Plan p = makePlan(t, "mount", "partition:ada1p2", {{"mountpoint", "/mnt"}, {"readonly", true}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps.size(), 2);
        QCOMPARE(p.steps[0].argv, QStringList({"kldload", "-n", "fusefs"}));
        QCOMPARE(p.steps[1].argv, QStringList({"ntfs-3g", "-o", "ro", "/dev/ada1p2", "/mnt"}));
        QVERIFY(!p.warnings.filter("FUSE program, not a kernel driver").isEmpty());
        p = makePlan(with("ntfs", true), "mount", "partition:ada1p2", {{"mountpoint", "/mnt"}}, ctx());
        QCOMPARE(p.steps.size(), 1);  // already loaded: no kldload step
        QCOMPARE(p.steps[0].argv, QStringList({"ntfs-3g", "/dev/ada1p2", "/mnt"}));

        p = makePlan(t, "fstab.add", "partition:ada1p2", {{"mountpoint", "/mnt"}, {"options", "rw,noatime"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].edit["line"].toString(), QString("/dev/ada1p2\t/mnt\tntfs\tmountprog=/usr/local/bin/ntfs-3g,late,rw,noatime\t0\t0"));
        QVERIFY(!p.warnings.filter("kld_list+=fusefs").isEmpty());

        t = with("exfat");
        p = makePlan(t, "mount", "partition:ada1p2", {{"mountpoint", "/mnt"}}, ctx());
        QCOMPARE(p.steps[1].argv, QStringList({"mount.exfat-fuse", "/dev/ada1p2", "/mnt"}));
        p = makePlan(t, "fstab.add", "partition:ada1p2", {{"mountpoint", "/mnt"}, {"options", "late,ro"}}, ctx());
        QCOMPARE(p.steps[0].edit["line"].toString(), QString("/dev/ada1p2\t/mnt\texfat\tmountprog=/usr/local/sbin/mount.exfat-fuse,late,ro\t0\t0"));

        // A FUSE mount is reported by the kernel as fusefs.<helper>; the device is still shown as NTFS.
        RawInputs mounted = inputs();
        mounted.mounts.push_back({"/dev/ada1p2", "/mnt", "fusefs.ntfs", {"rw"}, 1, 1, 0});
        QCOMPARE(contentOf(buildTopology(mounted), "partition:ada1p2"), QString("ntfs"));

        // Without ntfs-3g, mounting is offered disabled with the package to install.
        RawInputs bare = inputs();
        bare.fstyp.insert("ada1p2", "ntfs");
        bare.capabilities = {QJsonObject{{"id", "fs.ntfs"}, {"available", false}, {"detail", "Missing: ntfs-3g, mkntfs, ntfsfix."}, {"hint", "pkg install fusefs-ntfs"}}};
        const Topology bt = buildTopology(bare);
        int checked = 0;
        for (const Action &a : actionsFor(bt, "partition:ada1p2"))
            if (a.op == "mount" || a.op == "fstab.add" || a.op == "format.ntfs" || a.op == "fs.check") {
                QVERIFY2(!a.enabled && a.reason.contains("pkg install fusefs-ntfs"), qPrintable(a.op + ": " + a.reason));
                ++checked;
            }
        QCOMPARE(checked, 4);
        QVERIFY(!makePlan(bt, "mount", "partition:ada1p2", {{"mountpoint", "/mnt"}}, ctx()).executable());

        // Creating.
        const Topology base = buildTopology(inputs());
        p = makePlan(base, "format.ntfs", "partition:da0s1", {{"label", "data"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"mkntfs", "-F", "-Q", "-L", "data", "/dev/da0s1"}));
        QCOMPARE(p.danger, Danger::Destructive);
        p = makePlan(base, "format.ntfs", "partition:da0s1", {{"quick", false}}, ctx());
        QCOMPARE(p.steps[0].argv, QStringList({"mkntfs", "-F", "/dev/da0s1"}));
        QVERIFY(!p.warnings.filter("takes a long time").isEmpty());
        p = makePlan(base, "format.ntfs", "partition:da0s1", {{"label", "data"}, {"mountpoint", "/media/stick"}, {"fstab", true}}, ctx());
        QCOMPARE(p.steps.size(), 4);  // format, load FUSE, mount, fstab
        QCOMPARE(p.steps[2].argv, QStringList({"ntfs-3g", "/dev/da0s1", "/media/stick"}));
        QCOMPARE(p.steps[3].edit["line"].toString(), QString("/dev/ntfs/data\t/media/stick\tntfs\tmountprog=/usr/local/bin/ntfs-3g,late,rw\t0\t0"));
        QVERIFY(!makePlan(base, "format.ntfs", "partition:da0s1", {{"label", "my disk"}}, ctx()).executable());

        p = makePlan(base, "format.exfat", "partition:da0s1", {{"label", "CARD"}, {"mountpoint", "/media/stick"}, {"fstab", true}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"mkexfatfs", "-n", "CARD", "/dev/da0s1"}));
        // exFAT labels get no /dev node on FreeBSD, so fstab falls back to the raw name and says so.
        QVERIFY(p.steps.last().edit["line"].toString().startsWith("/dev/da0s1\t/media/stick\texfat\tmountprog="));
        QVERIFY(!p.warnings.filter("raw device name").isEmpty());
        QVERIFY(!makePlan(base, "format.exfat", "partition:da0s1", {{"label", "sixteen-chars-xx"}}, ctx()).executable());
    }

    void checkAndRepairEveryFilesystem()
    {
        auto argv = [&](const QString &fs, const QString &mode) {
            RawInputs in = inputs();
            in.fstyp.insert("ada1p2", fs);
            const Plan p = makePlan(buildTopology(in), "fs.check", "partition:ada1p2", {{"mode", mode}}, ctx());
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv;
        };
        QCOMPARE(argv("ufs", "check only"), QStringList({"fsck_ffs", "-n", "/dev/ada1p2"}));
        QCOMPARE(argv("ufs", "repair safely"), QStringList({"fsck_ffs", "-f", "-p", "/dev/ada1p2"}));
        QCOMPARE(argv("ufs", "repair everything"), QStringList({"fsck_ffs", "-f", "-y", "/dev/ada1p2"}));
        QCOMPARE(argv("msdosfs", "check only"), QStringList({"fsck_msdosfs", "-n", "/dev/ada1p2"}));
        QCOMPARE(argv("msdosfs", "repair everything"), QStringList({"fsck_msdosfs", "-y", "/dev/ada1p2"}));
        QCOMPARE(argv("exfat", "check only"), QStringList({"exfatfsck", "-n", "/dev/ada1p2"}));
        QCOMPARE(argv("exfat", "repair safely"), QStringList({"exfatfsck", "-p", "/dev/ada1p2"}));
        QCOMPARE(argv("ntfs", "check only"), QStringList({"ntfsfix", "-n", "/dev/ada1p2"}));
        QCOMPARE(argv("ntfs", "repair safely"), QStringList({"ntfsfix", "/dev/ada1p2"}));
        // ntfsfix has no "fix everything" mode, and STORM does not pretend it does.
        QVERIFY(argv("ntfs", "repair everything")[0].contains("not available for NTFS"));
        QVERIFY(argv("ufs", "--help")[0].contains("BLOCKED"));
        QVERIFY(argv("hammer", "check only")[0].contains("no filesystem STORM can check"));

        RawInputs in = inputs();
        in.fstyp.insert("ada1p2", "ntfs");
        const Topology t = buildTopology(in);
        for (const Action &a : actionsFor(t, "partition:ada1p2"))
            if (a.op == "fs.check")
                QCOMPARE(a.params[0].choices, QStringList({"check only", "repair safely"}));
        QVERIFY(!makePlan(t, "fs.check", "partition:ada1p2", {{"mode", "repair safely"}}, ctx()).warnings.filter("not chkdsk").isEmpty());
        // The mounted FAT partition cannot be checked until it is unmounted.
        QVERIFY(makePlan(t, "fs.check", "partition:ada0p1", {}, ctx()).blockers.join(' ').contains("Unmount /boot/efi first"));
    }

    void whoIsUsingAFilesystem()
    {
        // Real fstat(1) output, plus a row for another filesystem that must be ignored.
        const QString fstat =
            "USER     CMD          PID   FD MOUNT      INUM MODE         SZ|DV R/W\n"
            "dann     firefox    26886   wd /home/dann     34 drwxr-xr-x      36  r\n"
            "dann     firefox    26886   19 /home/dann    442 -rw-r--r--       0  w\n"
            "dann     firefox    26886   30 /home/dann 538261 -rw-r--r--  4455982  r\n"
            "root     sshd        1201 text /        9912 -r-xr-xr-x  1203112  r\n"
            "alice    vim         4410    4 /home/dann    777 -rw-------    1024  r\n";
        const QStringList users = parseFstat(fstat, "/home/dann");
        QCOMPARE(users.size(), 2);
        QCOMPARE(users[0], QString("vim (process 4410, user alice): 1 open file"));
        QCOMPARE(users[1], QString("firefox (process 26886, user dann): working directory, 2 open files, writing"));
        QVERIFY(parseFstat(fstat, "/mnt").isEmpty());

        const QString md = "md0\tvnode\t   64M\t/data/images/disk.img\nmd1\tswap\t    1G\t-\nmd2\tvnode\t  10M\t/database/x.img\n";
        QCOMPARE(parseMdconfig(md, "/data"), QStringList{"memory disk md0, backed by the file /data/images/disk.img"});
        QVERIFY(parseMdconfig(md, "/dat").isEmpty());  // a path prefix is not a parent directory
        QCOMPARE(parseJls("jid=3 name=web path=/jails/web\njid=4 name=db path=/tank/db\n", "/jails"),
                 QStringList{"jail web (id 3), rooted at /jails/web"});
        QCOMPARE(parseExports("# comment\n/data/pub /data/src -ro -network 10.0.0.0/24\n/other host1\nV4: /data\n", "/data"),
                 QStringList({"NFS export of /data/pub in /etc/exports", "NFS export of /data/src in /etc/exports"}));
    }

    void unmountWorkflow()
    {
        const Topology t = buildTopology(inputs());
        QStringList busy{"vim (process 7, user alice): 1 open file"};
        PlanContext c = ctx();
        c.holders = [&](const QString &mp) { return mp == "/tank/home/alice" ? busy : QStringList(); };

        // In use: a plain unmount is not attempted, and says who to close.
        Plan p = makePlan(t, "unmount", "mount:/tank/home/alice", {}, c);
        QVERIFY(!p.executable());
        QVERIFY2(p.blockers.join(' ').contains("Still in use by: vim (process 7, user alice)"), qPrintable(p.blockers.join(' ')));

        // Forcing is its own destructive plan, confirmed by typing the mount point.
        p = makePlan(t, "unmount.force", "mount:/tank/home/alice", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("/tank/home/alice"));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "unmount", "-f", "tank/home/alice"}));
        QCOMPARE(p.affected, busy);
        QVERIFY(!p.warnings.filter("not yet written to disk is lost").isEmpty());
        QVERIFY(validatePlan(p, t, c).isEmpty());
        // If a different set of programs would be cut off than the one reviewed, it is refused.
        busy << "tar (process 9, user root): 3 open files, writing";
        QVERIFY(validatePlan(p, t, c).contains("affected objects changed"));
        QCOMPARE(makePlan(t, "unmount.force", "mount:/boot/efi", {}, c).steps[0].argv, QStringList({"umount", "-f", "/boot/efi"}));

        // Not in use: goes ahead, and the plan says nothing was found.
        busy.clear();
        p = makePlan(t, "unmount", "mount:/tank/home/alice", {}, c);
        QVERIFY(p.executable());
        bool sawNothing = false;
        for (const Fact &f : p.facts)
            sawNothing = sawNothing || (f.label == "In use by" && f.value == "Nothing found");
        QVERIFY(sawNothing);
        c.holdersComplete = false;
        QVERIFY(!makePlan(t, "unmount", "mount:/tank/home/alice", {}, c).warnings.filter("only see your own processes").isEmpty());
        // With no way to ask, the plan says the kernel will be the judge.
        QVERIFY(!makePlan(t, "unmount", "mount:/tank/home/alice", {}, ctx()).warnings.filter("Device busy").isEmpty());

        // A whole tree, deepest first.
        c.holdersComplete = true;
        p = makePlan(t, "unmount.tree", "mount:/tank", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.affected, QStringList({"/tank/home/alice", "/tank/home", "/tank"}));
        QCOMPARE(p.steps.size(), 3);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "unmount", "tank/home/alice"}));
        QCOMPARE(p.steps[2].argv, QStringList({"zfs", "unmount", "tank"}));
        busy = QStringList{"vim (process 7, user alice): 1 open file"};
        QVERIFY(makePlan(t, "unmount.tree", "mount:/tank", {}, c).blockers.join(' ').contains("/tank/home/alice: vim"));
        for (const char *op : {"unmount", "unmount.tree", "unmount.force"})
            QVERIFY2(!makePlan(t, op, "mount:/", {}, c).executable(), op);
        QVERIFY(makePlan(t, "unmount.force", "mount:/tank/home", {}, c).blockers.join(' ').contains("Unmount /tank/home/alice first"));

        auto ops = [&](const QString &node) {
            QStringList l;
            for (const Action &a : actionsFor(t, node))
                l << a.op + (a.advanced ? "(advanced)" : "") + (a.enabled ? "" : "!");
            return l;
        };
        QCOMPARE(ops("mount:/tank/home/alice"), QStringList({"unmount", "unmount.force(advanced)"}));
        QCOMPARE(ops("mount:/tank/home"), QStringList({"unmount!", "unmount.tree", "unmount.force(advanced)!"}));
        QCOMPARE(ops("mount:/"), QStringList({"unmount!", "unmount.force(advanced)!"}));
    }

    void trimAndDiscard()
    {
        RawInputs in = inputs();
        in.deleteMethod = {{"ada4", "DSM_TRIM"}, {"ada1", "NONE"}, {"ada3", "ZERO"}, {"da0", "UNMAP"}};
        in.fstyp.insert("ada1p2", "ufs");
        Topology t = buildTopology(in);
        QCOMPARE(t.node("disk:ada4")->str("trim"), QString("yes"));
        QCOMPARE(t.node("disk:ada1")->str("trim"), QString("no"));
        QCOMPARE(t.node("disk:ada3")->str("trim"), QString("no"));  // writing zeroes is not discarding
        QCOMPARE(t.node("disk:ada0")->str("trim"), QString("unknown"));

        // Everything on a provider: destructive, typed serial, and honest about what TRIM is not.
        Plan p = makePlan(t, "trim.device", "disk:ada4", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("ada4"));
        QCOMPARE(p.steps[0].argv, QStringList({"trim", "-f", "/dev/ada4"}));
        QVERIFY(!p.steps[0].cancelSafe);
        QVERIFY(!p.warnings.filter("not a secure erase").isEmpty());
        QVERIFY(p.warnings.filter("does not say whether").isEmpty());

        // A device that says it cannot TRIM is refused; one that does not say gets a warning.
        QVERIFY(makePlan(t, "trim.device", "partition:ada1p2", {}, ctx()).blockers.join(' ').contains("ada1 does not support TRIM (delete method: NONE)"));
        const Topology silent = buildTopology(inputs());
        p = makePlan(silent, "trim.device", "disk:ada4", {}, ctx());
        QVERIFY(p.executable() && !p.warnings.filter("does not say whether it supports TRIM").isEmpty());
        QVERIFY(makePlan(t, "trim.device", "disk:ada0", {}, ctx()).blockers.join(' ').contains("holds a partition table"));
        QVERIFY(makePlan(t, "trim.device", "partition:da0s1", {}, ctx()).executable());

        // A free region: exact byte offsets from the table, and never while a partition is in use.
        RawInputs gap = in;
        QVERIFY(gap.geomXml.contains("<start>63</start><end>60125183</end>"));
        gap.geomXml.replace("<start>63</start><end>60125183</end>", "<start>63</start><end>30000000</end>");
        const Topology gt = buildTopology(gap);
        Action free;
        for (const Action &a : actionsFor(gt, "disk:da0"))
            if (a.op == "trim.free")
                free = a;
        QVERIFY(free.enabled && free.advanced);
        p = makePlan(gt, "trim.free", "disk:da0", {{"region", free.params[0].choices.first()}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"trim", "-f", "-o", "15360000512", "-l", "15424093696", "/dev/da0"}));
        QCOMPARE(15360000512LL, 30000001LL * 512);                    // first sector after the partition
        QCOMPARE(15360000512LL + 15424093696LL, 60125184LL * 512);    // up to the end of the table, no further
        QCOMPARE(p.confirmToken, QString("B123"));
        QVERIFY(!makePlan(gt, "trim.free", "disk:da0", {{"region", "63 — not free"}}, ctx()).executable());
        for (const Action &a : actionsFor(t, "disk:ada0"))
            if (a.op == "trim.free")
                QVERIFY2(!a.enabled && a.reason.contains("kernel does not allow"), qPrintable(a.reason));

        // Free blocks inside UFS: checked first, so the discard pass has nothing to repair.
        in.deleteMethod.insert("ada1", "DSM_TRIM");
        t = buildTopology(in);
        p = makePlan(t, "ufs.trimfree", "partition:ada1p2", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Caution);
        QCOMPARE(p.steps[0].argv, QStringList({"fsck_ffs", "-f", "-n", "/dev/ada1p2"}));
        QCOMPARE(p.steps[1].argv, QStringList({"fsck_ffs", "-f", "-E", "-y", "/dev/ada1p2"}));
        in.mounts.push_back({"/dev/ada1p2", "/mnt", "ufs", {"rw"}, 1, 1, 0});
        QVERIFY(makePlan(buildTopology(in), "ufs.trimfree", "partition:ada1p2", {}, ctx()).blockers.join(' ').contains("Unmount /mnt first"));

        QStringList ops;
        for (const Action &a : actionsFor(t, "partition:ada1p2"))
            ops << a.op + (a.advanced ? "(advanced)" : "");
        QVERIFY(ops.contains("ufs.trimfree") && ops.contains("trim.device(advanced)"));
    }

    void deviceAdministration()
    {
        const Topology t = buildTopology(inputs());
        auto argv = [&](const Topology &topo, const QString &op, const QString &node) {
            const Plan p = makePlan(topo, op, node, {}, ctx());
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv;
        };
        // Looking for new devices belongs to the system, not to one disk: it is offered on the overview.
        const QVector<Action> global = actionsFor(t, "overview:");
        QVERIFY(global.size() >= 2);  // rescan first, then the things that are created from several devices
        QCOMPARE(global[0].op, QString("cam.rescan"));
        QCOMPARE(argv(t, global[0].op, global[0].target), QStringList({"camcontrol", "rescan", "all"}));

        QCOMPARE(argv(t, "cam.reprobe", "disk:ada4"), QStringList({"camcontrol", "reprobe", "ada4"}));
        QVERIFY(argv(t, "cam.reprobe", "partition:ada0p1")[0].contains("BLOCKED"));

        // A SATA disk in standby wakes itself; a stopped SCSI/USB unit does not, so it must be idle.
        Plan p = makePlan(t, "disk.standby", "disk:ada0", {}, ctx());
        QVERIFY(p.executable());
        QCOMPARE(p.steps[0].argv, QStringList({"camcontrol", "standby", "ada0"}));
        QVERIFY(!p.warnings.filter("spin up again almost immediately").isEmpty());
        QCOMPARE(argv(t, "disk.standby", "disk:da0"), QStringList({"camcontrol", "stop", "da0"}));
        QCOMPARE(argv(t, "disk.start", "disk:da0"), QStringList({"camcontrol", "start", "da0"}));
        QVERIFY(argv(t, "disk.start", "disk:ada0")[0].contains("wake up by themselves"));

        QCOMPARE(argv(t, "disk.eject", "disk:da0"), QStringList({"camcontrol", "eject", "da0"}));
        QVERIFY(argv(t, "disk.eject", "disk:ada4")[0].contains("Only USB disks and optical drives"));
        RawInputs in = inputs();
        in.mounts.push_back({"/dev/da0s1", "/mnt", "msdosfs", {"rw"}, 1, 1, 0});
        const Topology mounted = buildTopology(in);
        QVERIFY(argv(mounted, "disk.eject", "disk:da0")[0].contains("Unmount /mnt first"));
        QVERIFY(argv(mounted, "disk.standby", "disk:da0")[0].contains("Unmount /mnt first"));

        auto ops = [&](const Topology &topo, const QString &node) {
            QStringList l;
            for (const Action &a : actionsFor(topo, node))
                if (a.op.startsWith("cam.") || a.op.startsWith("disk."))
                    l << a.op + (a.enabled ? "" : "!");
            return l;
        };
        QCOMPARE(ops(t, "disk:da0"), QStringList({"disk.eject", "cam.reprobe", "disk.standby", "disk.start"}));
        QCOMPARE(ops(mounted, "disk:da0"), QStringList({"disk.eject!", "cam.reprobe", "disk.standby!", "disk.start"}));
        QCOMPARE(ops(t, "disk:ada4"), QStringList({"cam.reprobe", "disk.standby"}));
        QVERIFY(ops(t, "partition:ada0p1").isEmpty());
    }

    void bootCodeAndAttributes()
    {
        RawInputs in = inputs();
        // Turn ada1p2 into a BIOS boot partition; ada1 also carries a freebsd-zfs partition.
        QVERIFY(in.geomXml.contains("<type>freebsd-swap</type><label></label><rawuuid>uuid-ada1p2</rawuuid>"));
        in.geomXml.replace("<type>freebsd-swap</type><label></label><rawuuid>uuid-ada1p2</rawuuid>",
                           "<type>freebsd-boot</type><label></label><rawuuid>uuid-ada1p2</rawuuid>");
        const Topology t = buildTopology(in);
        auto argv = [&](const Topology &topo, const QString &op, const QString &node, const QJsonObject &params) {
            const Plan p = makePlan(topo, op, node, params, ctx());
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps.last().argv;
        };

        // One step per pool disk that has a boot partition: tank is on ada0p3 and ada1p3, and only ada1 has one.
        Plan pb = makePlan(t, "zpool.bootcode", "pool:tank", {}, ctx());
        QVERIFY2(pb.executable(), qPrintable(pb.blockers.join(' ')));
        QCOMPARE(pb.steps.size(), 1);
        QCOMPARE(pb.steps[0].argv, QStringList({"gpart", "bootcode", "-b", "/boot/pmbr", "-p", "/boot/gptzfsboot", "-i", "2", "ada1"}));
        QCOMPARE(pb.affected, QStringList({"ada1p2"}));
        QVERIFY(!pb.warnings.filter("EFI system partition").isEmpty() && !pb.warnings.filter("no boot filesystem set").isEmpty());
        QVERIFY(validatePlan(pb, t, ctx()).isEmpty());
        QVERIFY(makePlan(buildTopology(inputs()), "zpool.bootcode", "pool:tank", {}, ctx()).blockers.join(' ').contains("has a freebsd-boot partition"));
        QVERIFY(makePlan(t, "zpool.bootcode", "pool:scratch", {}, ctx()).blockers.join(' ').contains("has a freebsd-boot partition"));

        // UEFI: the loader is a file, copied into the mounted EFI system partition.
        RawInputs efi = inputs();
        efi.fstyp.insert("ada0p1", "msdosfs");
        const Topology te = buildTopology(efi);
        Plan pe = makePlan(te, "efi.loader", "partition:ada0p1", {}, ctx());
        QVERIFY2(pe.executable(), qPrintable(pe.blockers.join(' ')));
        QCOMPARE(pe.steps.size(), 2);
        QCOMPARE(pe.steps[0].argv, QStringList({"mkdir", "-p", "/boot/efi/efi/freebsd"}));
        QCOMPARE(pe.steps[1].argv, QStringList({"cp", "/boot/loader.efi", "/boot/efi/efi/freebsd/loader.efi"}));
        QVERIFY(!pe.warnings.filter("is not saved").isEmpty());
        pe = makePlan(te, "efi.loader", "partition:ada0p1", {{"fallback", true}}, ctx());
        QCOMPARE(pe.steps.size(), 4);
        QVERIFY(pe.steps[3].argv[2].startsWith("/boot/efi/efi/boot/boot") && pe.steps[3].argv[2].endsWith(".efi"));
        QVERIFY(!pe.warnings.filter("another operating system").isEmpty());
        QVERIFY(makePlan(te, "efi.loader", "partition:ada1p1", {}, ctx()).blockers.join(' ').contains("is not mounted"));
        QVERIFY(makePlan(te, "efi.loader", "partition:ada0p3", {}, ctx()).blockers.join(' ').contains("Not an EFI system partition"));
        RawInputs noLoader = efi;
        noLoader.capabilities = {QJsonObject{{"id", "boot.efi"}, {"available", false}, {"detail", "Missing: /boot/loader.efi."}, {"hint", "base"}}};
        QVERIFY(makePlan(buildTopology(noLoader), "efi.loader", "partition:ada0p1", {}, ctx()).blockers.join(' ').contains("Missing: /boot/loader.efi"));
        {
            QStringList l;
            for (const Action &a : actionsFor(te, "partition:ada0p1"))
                l << a.op + (a.enabled ? "" : "!");
            QVERIFY(l.contains("efi.loader"));
            l.clear();
            for (const Action &a : actionsFor(t, "pool:tank"))
                l << a.op + (a.enabled ? "" : "!");
            QVERIFY(l.contains("zpool.bootcode"));
        }

        // GPT: protective MBR code on the disk, the loader into the freebsd-boot partition.
        Plan p = makePlan(t, "gpart.bootcode", "partition:ada1p2", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"gpart", "bootcode", "-b", "/boot/pmbr", "-p", "/boot/gptzfsboot", "-i", "2", "ada1"}));
        QVERIFY(!p.steps[0].cancelSafe);
        QVERIFY(!p.warnings.filter("UEFI does not use it").isEmpty());
        p = makePlan(t, "gpart.bootcode", "partition:ada1p2", {{"loader", "gptboot"}}, ctx());
        QCOMPARE(p.steps[0].argv[5], QString("/boot/gptboot"));
        QVERIFY(!p.warnings.filter("gptzfsboot is the usual choice").isEmpty());  // the disk has a ZFS partition
        for (const char *bad : {"evil", "../../etc/passwd", "mbr", ""})
            QVERIFY2(argv(t, "gpart.bootcode", "partition:ada1p2", {{"loader", bad}})[0].contains("BLOCKED"), bad);

        // MBR: one sector at the start of the disk.
        QCOMPARE(argv(t, "gpart.bootcode", "disk:da0", {}), QStringList({"gpart", "bootcode", "-b", "/boot/mbr", "da0"}));
        QCOMPARE(argv(t, "gpart.bootcode", "disk:da0", {{"loader", "boot0"}}), QStringList({"gpart", "bootcode", "-b", "/boot/boot0", "da0"}));
        QVERIFY(argv(t, "gpart.bootcode", "disk:ada0", {})[0].contains("BLOCKED"));         // a GPT disk itself
        QVERIFY(argv(t, "gpart.bootcode", "partition:ada0p1", {})[0].contains("BLOCKED"));  // an EFI partition

        RawInputs bare = in;
        bare.capabilities = {QJsonObject{{"id", "boot.bios"}, {"available", false}, {"detail", "Missing: /boot/gptzfsboot."}, {"hint", "Part of the FreeBSD base system"}}};
        QVERIFY(argv(buildTopology(bare), "gpart.bootcode", "partition:ada1p2", {})[0].contains("Missing: /boot/gptzfsboot"));

        // Attributes: only what the scheme has, only a real change, and the table is saved first.
        p = makePlan(t, "gpart.attribute", "partition:da0s1", {{"attribute", "active"}, {"state", "set"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].capture, QString("gpart-backup-da0"));
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "set", "-a", "active", "-i", "1", "da0"}));
        QVERIFY(argv(t, "gpart.attribute", "partition:da0s1", {{"attribute", "active"}, {"state", "unset"}})[0].contains("does not have the active attribute"));
        QVERIFY(argv(t, "gpart.attribute", "partition:da0s1", {{"attribute", "bootme"}})[0].contains("Choose one of: active"));
        QCOMPARE(argv(t, "gpart.attribute", "partition:ada1p1", {{"attribute", "bootonce"}, {"state", "set"}}),
                 QStringList({"gpart", "set", "-a", "bootonce", "-i", "1", "ada1"}));
        for (const char *bad : {"bootfailed", "lenovofix", "active", "-F"})
            QVERIFY2(argv(t, "gpart.attribute", "partition:ada1p1", {{"attribute", bad}})[0].contains("BLOCKED"), bad);
        QVERIFY(argv(t, "gpart.attribute", "partition:ada1p1", {{"attribute", "bootme"}, {"state", "toggle"}})[0].contains("Choose set or unset"));

        // A partition can carry several attributes at once; all are kept.
        RawInputs flagged = in;
        flagged.geomXml.replace("<rawuuid>uuid-da0s1</rawuuid>", "<rawuuid>uuid-da0s1</rawuuid><attrib>active</attrib>");
        flagged.geomXml.replace("<rawuuid>uuid-ada1p1</rawuuid>", "<rawuuid>uuid-ada1p1</rawuuid><attrib>bootme</attrib><attrib>bootonce</attrib>");
        const Topology ft = buildTopology(flagged);
        QCOMPARE(ft.node("partition:ada1p1")->str("attrib"), QString("bootme,bootonce"));
        QVERIFY(argv(ft, "gpart.attribute", "partition:da0s1", {{"attribute", "active"}, {"state", "set"}})[0].contains("already has the active attribute"));
        QCOMPARE(argv(ft, "gpart.attribute", "partition:da0s1", {{"attribute", "active"}, {"state", "unset"}}),
                 QStringList({"gpart", "unset", "-a", "active", "-i", "1", "da0"}));
        QCOMPARE(argv(ft, "gpart.attribute", "partition:ada1p1", {{"attribute", "bootonce"}, {"state", "unset"}})[1], QString("unset"));

        Action attr, boot;
        for (const Action &a : actionsFor(ft, "partition:da0s1"))
            if (a.op == "gpart.attribute")
                attr = a;
        for (const Action &a : actionsFor(t, "partition:ada1p2"))
            if (a.op == "gpart.bootcode")
                boot = a;
        QVERIFY(attr.advanced && attr.params[1].def.toString() == "unset");  // offered as the change that makes sense
        QVERIFY(boot.advanced && boot.params[0].def.toString() == "gptzfsboot");
        QCOMPARE(boot.params[0].choices, QStringList({"gptzfsboot", "gptboot"}));
    }

    void impossiblePartitionTablesAreReported()
    {
        auto warned = [](const RawInputs &in, const QString &needle) {
            for (const Warning &w : topologyWarnings(buildTopology(in)))
                if (w.severity == "critical" && w.text.contains(needle))
                    return true;
            return false;
        };
        QVERIFY(!warned(inputs(), "overlaps"));
        QVERIFY(!warned(inputs(), "extends past the end"));
        RawInputs overlap = inputs();
        overlap.geomXml.replace("<start>532520</start><end>4726823</end>", "<start>532520</start><end>9000000</end>");  // p2 runs into p3
        QVERIFY(warned(overlap, "ada0p3 overlaps ada0p2 (sectors 8388608 to 9000000)"));
        RawInputs beyond = inputs();
        beyond.geomXml.replace("<start>63</start><end>60125183</end>", "<start>63</start><end>70000000</end>");
        QVERIFY(warned(beyond, "da0s1 extends past the end of da0 (ends at sector 70000000, device has 60125184)"));
    }

    // ---- ZFS pools ----

    void poolExportRenameDestroy()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        PlanContext c = ctx();
        QStringList busy;
        c.holders = [&](const QString &mp) { return mp == "/scratch" ? busy : QStringList(); };

        Plan p = makePlan(t, "zpool.export", "pool:scratch", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "export", "scratch"}));
        QCOMPARE(p.danger, Danger::Caution);
        busy << "tar (process 9, user root): 2 open files, writing";
        QVERIFY(makePlan(t, "zpool.export", "pool:scratch", {}, c).blockers.join(' ').contains("/scratch: tar (process 9"));
        busy.clear();

        // Something from another device mounted inside the pool has to go first.
        RawInputs nested = in;
        nested.mounts.push_back({"/dev/da0s1", "/tank/stick", "msdosfs", {"rw"}, 1, 1, 0});
        QVERIFY(makePlan(buildTopology(nested), "zpool.export", "pool:tank", {}, c).blockers.join(' ').contains("Unmount /tank/stick first"));
        // The pool the system runs from cannot be exported, renamed or destroyed.
        RawInputs root = in;
        for (RawMount &m : root.mounts)
            if (m.path == "/")
                m.source = "tank";
        const Topology rt = buildTopology(root);
        for (const char *op : {"zpool.export", "zpool.rename", "zpool.destroy"}) {
            const Plan q = makePlan(rt, op, "pool:tank", {{"name", "other"}}, c);
            QVERIFY2(!q.executable() && q.blockers.join(' ').contains("root filesystem of the running system"), op);
        }
        for (const Action &a : actionsFor(rt, "pool:tank"))
            if (a.op == "zpool.export" || a.op == "zpool.rename" || a.op == "zpool.destroy")
                QVERIFY2(!a.enabled, qPrintable(a.op));

        // Destroy: the pool's own name must be typed, and everything in it is listed.
        p = makePlan(t, "zpool.destroy", "pool:tank", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("tank"));
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "destroy", "tank"}));
        QVERIFY(!p.steps[0].cancelSafe);
        for (const char *inside : {"tank", "tank/home", "tank/home/alice", "tank/home@monday", "tank/clone", "tank/legacy"})
            QVERIFY2(p.affected.contains(inside), inside);
        QVERIFY(!p.affected.contains("scratch"));

        // Rename is export, then import by id under the new name.
        p = makePlan(t, "zpool.rename", "pool:scratch", {{"name", "fast"}}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "export", "scratch"}));
        QCOMPARE(p.steps[1].argv, QStringList({"zpool", "import", "2", "fast"}));  // guid from the fixture
        for (const char *bad : {"", "1fast", "a b", "mirror2", "raidz", "log", "tank", "fast;reboot", "-f"})
            QVERIFY2(!makePlan(t, "zpool.rename", "pool:scratch", {{"name", bad}}, c).executable(), bad);

        QStringList ops;
        for (const Action &a : actionsFor(t, "pool:scratch"))
            if (a.op == "zpool.export" || a.op == "zpool.rename" || a.op == "zpool.destroy")
                ops << a.op + (a.advanced ? "(advanced)" : "");
        QCOMPARE(ops, QStringList({"zpool.export", "zpool.rename", "zpool.destroy(advanced)"}));
    }

    void datasets()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        PlanContext c = ctx();
        QStringList busy;
        c.holders = [&](const QString &mp) { return mp == "/tank/home/alice" ? busy : QStringList(); };
        auto argv = [&](const Topology &topo, const QString &op, const QString &ds, const QJsonObject &params = {}) {
            const Plan p = makePlan(topo, op, "dataset:" + ds, params, c);
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv;
        };

        // Create a filesystem: only the options that were asked for are passed.
        Plan p = makePlan(t, "zfs.create", "dataset:tank/home", {{"name", "bob"}}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "create", "tank/home/bob"}));
        QVERIFY(!p.changes.filter("Mount it at /tank/home/bob").isEmpty());
        QCOMPARE(argv(t, "zfs.create", "tank/home", {{"name", "bob"}, {"compression", "zstd"}, {"mountpoint", "/srv/bob"}, {"quota", "50G"}}),
                 QStringList({"zfs", "create", "-o", "compression=zstd", "-o", "mountpoint=/srv/bob", "-o", "quota=53687091200", "tank/home/bob"}));
        QCOMPARE(argv(t, "zfs.create", "tank", {{"name", "data"}}), QStringList({"zfs", "create", "tank/data"}));
        QVERIFY(argv(t, "zfs.create", "tank/home", {{"name", "alice"}})[0].contains("already exists"));
        for (const char *bad : {"", "a/b", "x@y", "-r", "a b", "bob;id"})
            QVERIFY2(argv(t, "zfs.create", "tank/home", {{"name", bad}})[0].contains("BLOCKED"), bad);
        QVERIFY(argv(t, "zfs.create", "tank/home", {{"name", "bob"}, {"compression", "brotli"}})[0].contains("Compression can be"));
        QVERIFY(argv(t, "zfs.create", "tank/home", {{"name", "bob"}, {"mountpoint", "/tank"}})[0].contains("already mounted at /tank"));
        QVERIFY(argv(t, "zfs.create", "tank/home", {{"name", "bob"}, {"mountpoint", "relative"}})[0].contains("absolute path"));
        QVERIFY(argv(t, "zfs.create", "tank/home", {{"name", "bob"}, {"quota", "lots"}})[0].contains("quota"));
        QVERIFY(!makePlan(t, "zfs.create", "snapshot:tank/home@monday", {{"name", "x"}}, c).executable());

        // Volumes: a fixed size reserves the space, so it has to be there; sparse does not.
        QVERIFY(argv(t, "zfs.create.volume", "tank/home", {{"name", "vol"}, {"size", "20G"}})[0].contains("Make the volume smaller, or sparse"));
        p = makePlan(t, "zfs.create.volume", "dataset:tank/home", {{"name", "vol"}, {"size", "20G"}, {"sparse", true}}, c);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "create", "-s", "-V", "21474836480", "tank/home/vol"}));
        QVERIFY(!p.warnings.filter("promises more space than it reserves").isEmpty());
        QVERIFY(argv(t, "zfs.create.volume", "tank/home", {{"name", "vol"}, {"size", "big"}, {"sparse", true}})[0].contains("number with a unit"));

        // Rename and move within the pool.
        p = makePlan(t, "zfs.rename", "dataset:tank/home/alice", {{"name", "tank/alice"}}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "rename", "tank/home/alice", "tank/alice"}));
        QCOMPARE(makePlan(t, "zfs.rename", "dataset:tank/home", {{"name", "tank/users"}}, c).affected,
                 QStringList({"tank/home", "tank/home@monday", "tank/home/alice"}));
        QVERIFY(argv(t, "zfs.rename", "tank/home/alice", {{"name", "scratch/alice"}})[0].contains("into another pool"));
        QVERIFY(argv(t, "zfs.rename", "tank/home/alice", {{"name", "tank/clone"}})[0].contains("already exists"));
        QVERIFY(argv(t, "zfs.rename", "tank/home/alice", {{"name", "tank/nope/alice"}})[0].contains("does not exist"));
        QVERIFY(argv(t, "zfs.rename", "tank/home/alice", {{"name", "tank/home/alice"}})[0].contains("already its name"));
        QVERIFY(argv(t, "zfs.rename", "tank/home", {{"name", "tank/home/alice/home"}})[0].contains("inside itself"));
        QVERIFY(argv(t, "zfs.rename", "tank/home/alice", {{"name", "alice"}})[0].contains("Give the full new name"));
        QVERIFY(argv(t, "zfs.rename", "tank", {{"name", "tank2"}})[0].contains("rename the pool instead"));

        QCOMPARE(argv(t, "zfs.promote", "tank/clone"), QStringList({"zfs", "promote", "tank/clone"}));
        QVERIFY(argv(t, "zfs.promote", "tank/home")[0].contains("Only a clone"));

        // Destroy: the full name is typed, everything that goes is listed, and nothing is taken along silently.
        p = makePlan(t, "zfs.destroy", "dataset:tank/home/alice", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("tank/home/alice"));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "destroy", "tank/home/alice"}));
        QVERIFY(argv(t, "zfs.destroy", "tank/home")[0].contains("tank/clone is a clone of tank/home@monday"));
        QVERIFY(argv(t, "zfs.destroy", "tank")[0].contains("destroy the pool instead"));
        RawInputs noClone = in;
        QStringList rows = noClone.zfsList.split('\n');
        rows.removeIf([](const QString &r) { return r.startsWith("tank/clone\t"); });
        noClone.zfsList = rows.join('\n');
        const Topology nt = buildTopology(noClone);
        p = makePlan(nt, "zfs.destroy", "dataset:tank/home", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "destroy", "-r", "tank/home"}));
        QCOMPARE(p.affected, QStringList({"tank/home", "tank/home@monday", "tank/home/alice"}));

        // In use, booted from, or holding the running system: refused.
        busy << "vim (process 7, user alice): 1 open file";
        QVERIFY(argv(t, "zfs.destroy", "tank/home/alice")[0].contains("/tank/home/alice: vim"));
        QVERIFY(argv(t, "zfs.rename", "tank/home/alice", {{"name", "tank/alice"}})[0].contains("vim"));
        busy.clear();
        RawInputs boot = noClone;
        boot.zpoolList.replace("\toff\t-\n", "\toff\ttank/home/alice\n");
        QVERIFY(argv(buildTopology(boot), "zfs.destroy", "tank/home")[0].contains("boots from tank/home/alice"));
        RawInputs root = noClone;
        for (RawMount &m : root.mounts)
            if (m.path == "/")
                m.source = "tank/home/alice";
        QVERIFY(argv(buildTopology(root), "zfs.destroy", "tank/home")[0].contains("root filesystem of the running system"));

        auto ops = [&](const QString &ds) {
            QStringList l;
            for (const Action &a : actionsFor(t, "dataset:" + ds))
                if (a.op.startsWith("zfs.") && a.op != "zfs.snapshot" && a.op != "zfs.set" && a.op != "zfs.inherit")
                    l << a.op + (a.advanced ? "(advanced)" : "");
            return l;
        };
        QCOMPARE(ops("tank/home"), QStringList({"zfs.create", "zfs.create.volume", "zfs.rename", "zfs.destroy(advanced)"}));
        QCOMPARE(ops("tank/clone"), QStringList({"zfs.create", "zfs.create.volume", "zfs.rename", "zfs.promote", "zfs.destroy(advanced)"}));
        QCOMPARE(ops("tank"), QStringList({"zfs.create", "zfs.create.volume"}));  // the root dataset goes with the pool
    }

    void snapshots()
    {
        // tank/home gets two more snapshots after "monday", and tank/home/alice one of the same name as "tuesday".
        auto with = [](int holdsOnWednesday, const QString &cloneOrigin = "tank/home@monday") {
            RawInputs in = inputs();
            auto row = [](const QString &name, qint64 created, int holds) {
                return QStringList{name, "snapshot", "10", "-", "50", "-", "-", "-", "-", "1.00", "-", "-", "-", "g" + name,
                                   QString::number(created), QString::number(holds)}.join('\t') + '\n';
            };
            in.zfsList += row("tank/home@tuesday", 200, 0) + row("tank/home@wednesday", 300, holdsOnWednesday) + row("tank/home/alice@tuesday", 210, 0);
            in.zfsList.replace("\ttank/home@monday\tlz4", "\t" + cloneOrigin + "\tlz4");  // what tank/clone was cloned from
            return buildTopology(in);
        };
        const Topology t = with(0);
        PlanContext c = ctx();
        QStringList busy, asked;
        c.holders = [&](const QString &mp) { return mp == "/tank/home" ? busy : QStringList(); };
        c.snapshotReclaim = [&](const QString &spec) { asked << spec; return qint64(12345); };
        auto argv = [&](const Topology &topo, const QString &op, const QString &snap, const QJsonObject &params = {}) {
            const Plan p = makePlan(topo, op, "snapshot:" + snap, params, c);
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv;
        };
        QCOMPARE(t.node("snapshot:tank/home@monday")->str("browse"), QString("/tank/home/.zfs/snapshot/monday"));
        QCOMPARE(t.node("snapshot:tank/home@wednesday")->num("creation"), 300);

        // Rollback: later snapshots go, and the plan lists them. The newest needs no -r.
        Plan p = makePlan(t, "zfs.rollback", "snapshot:tank/home@tuesday", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("tank/home@tuesday"));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "rollback", "-r", "tank/home@tuesday"}));
        QCOMPARE(p.affected, QStringList{"tank/home@wednesday"});
        QCOMPARE(argv(t, "zfs.rollback", "tank/home@wednesday"), QStringList({"zfs", "rollback", "tank/home@wednesday"}));
        QCOMPARE(makePlan(t, "zfs.rollback", "snapshot:tank/home@monday", {}, c).affected, QStringList({"tank/home@tuesday", "tank/home@wednesday"}));
        // A held later snapshot, a clone of a later snapshot, or a busy filesystem stops it.
        QVERIFY(argv(with(1), "zfs.rollback", "tank/home@tuesday")[0].contains("tank/home@wednesday is held"));
        QVERIFY(argv(with(0, "tank/home@tuesday"), "zfs.rollback", "tank/home@monday")[0].contains("tank/clone is a clone of the later snapshot tank/home@tuesday"));
        QCOMPARE(argv(with(0, "tank/home@tuesday"), "zfs.rollback", "tank/home@tuesday"), QStringList({"zfs", "rollback", "-r", "tank/home@tuesday"}));  // its own clone survives
        busy << "vim (process 7, user alice): 1 open file";
        QVERIFY(argv(t, "zfs.rollback", "tank/home@tuesday")[0].contains("/tank/home is in use by vim"));
        busy.clear();

        // Clone.
        QCOMPARE(argv(t, "zfs.clone", "tank/home@tuesday", {{"name", "tank/copy"}}), QStringList({"zfs", "clone", "tank/home@tuesday", "tank/copy"}));
        QVERIFY(argv(t, "zfs.clone", "tank/home@tuesday", {{"name", "scratch/copy"}})[0].contains("same pool"));
        QVERIFY(argv(t, "zfs.clone", "tank/home@tuesday", {{"name", "tank/clone"}})[0].contains("already exists"));
        QVERIFY(argv(t, "zfs.clone", "tank/home@tuesday", {{"name", "copy"}})[0].contains("full name"));
        QVERIFY(argv(t, "zfs.clone", "tank/home@tuesday", {{"name", "tank/nope/copy"}})[0].contains("does not exist"));
        QVERIFY(argv(t, "zfs.clone", "tank/home@tuesday", {{"name", "tank/a@b"}})[0].contains("full name"));

        // Hold and release.
        QCOMPARE(argv(t, "zfs.hold", "tank/home@tuesday"), QStringList({"zfs", "hold", "storm", "tank/home@tuesday"}));
        QCOMPARE(argv(t, "zfs.hold", "tank/home@tuesday", {{"tag", "keep"}})[2], QString("keep"));
        QVERIFY(argv(t, "zfs.hold", "tank/home@tuesday", {{"tag", "two words"}})[0].contains("short tag"));
        QVERIFY(argv(t, "zfs.release", "tank/home@tuesday")[0].contains("has no holds"));
        QCOMPARE(argv(with(1), "zfs.release", "tank/home@wednesday", {{"tag", "keep"}}), QStringList({"zfs", "release", "keep", "tank/home@wednesday"}));

        // Destroy one: the short name is typed, and ZFS is asked what it would free.
        asked.clear();
        p = makePlan(t, "zfs.snapshot.destroy", "snapshot:tank/home@tuesday", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "destroy", "tank/home@tuesday"}));
        QCOMPARE(p.confirmToken, QString("tuesday"));
        QCOMPARE(asked, QStringList{"tank/home@tuesday"});
        bool sawReclaim = false;
        for (const Fact &f : p.facts)
            sawReclaim = sawReclaim || (f.label == "Space freed" && f.value.startsWith("12.1 KiB"));
        QVERIFY(sawReclaim);
        QVERIFY(argv(t, "zfs.snapshot.destroy", "tank/home@monday")[0].contains("tank/clone is a clone of tank/home@monday"));
        QVERIFY(argv(with(1), "zfs.snapshot.destroy", "tank/home@wednesday")[0].contains("is held (1 hold)"));

        // A range is written oldest%newest whichever end was picked, and lists everything in between.
        p = makePlan(t, "zfs.snapshot.destroy", "snapshot:tank/home@wednesday", {{"upto", "tuesday"}}, c);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "destroy", "tank/home@tuesday%wednesday"}));
        QCOMPARE(p.affected, QStringList({"tank/home@tuesday", "tank/home@wednesday"}));
        QCOMPARE(argv(t, "zfs.snapshot.destroy", "tank/home@tuesday", {{"upto", "wednesday"}})[2], QString("tank/home@tuesday%wednesday"));
        QVERIFY(argv(t, "zfs.snapshot.destroy", "tank/home@wednesday", {{"upto", "monday"}})[0].contains("clone of tank/home@monday"));  // monday is in the range
        QVERIFY(argv(t, "zfs.snapshot.destroy", "tank/home@tuesday", {{"upto", "nope"}})[0].contains("no other snapshot called nope"));
        QCOMPARE(argv(t, "zfs.snapshot.destroy", "tank/home@tuesday", {{"upto", "(only this one)"}}), QStringList({"zfs", "destroy", "tank/home@tuesday"}));

        // Recursive: the same name on the datasets below, each listed.
        p = makePlan(t, "zfs.snapshot.destroy", "snapshot:tank/home@tuesday", {{"recursive", true}}, c);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "destroy", "-r", "tank/home@tuesday"}));
        QCOMPARE(p.affected, QStringList({"tank/home@tuesday", "tank/home/alice@tuesday"}));
        QVERIFY(argv(t, "zfs.snapshot.destroy", "tank/home@tuesday", {{"recursive", true}, {"upto", "wednesday"}})[0].contains("cannot be combined"));
        // Without a way to ask ZFS, the plan says the freed space is not known rather than adding figures up.
        const Plan blind = makePlan(t, "zfs.snapshot.destroy", "snapshot:tank/home@tuesday", {}, ctx());
        bool sawUnknown = false;
        for (const Fact &f : blind.facts)
            sawUnknown = sawUnknown || (f.label == "Space freed" && f.value.startsWith("Not known"));
        QVERIFY(sawUnknown);

        auto ops = [&](const Topology &topo, const QString &snap) {
            QStringList l;
            for (const Action &a : actionsFor(topo, "snapshot:" + snap))
                l << a.op + (a.advanced ? "(advanced)" : "") + (a.enabled ? "" : "!");
            return l;
        };
        QCOMPARE(ops(t, "tank/home@tuesday"), QStringList({"zfs.clone", "zfs.hold", "zfs.rollback(advanced)", "zfs.snapshot.destroy(advanced)"}));
        QCOMPARE(ops(with(1), "tank/home@wednesday"), QStringList({"zfs.clone", "zfs.hold", "zfs.release", "zfs.rollback(advanced)", "zfs.snapshot.destroy(advanced)!"}));
        QVERIFY(!makePlan(t, "zfs.rollback", "dataset:tank/home", {}, c).executable());
    }

    void geomLabels()
    {
        RawInputs in = inputs();
        in.labelKinds = {{"gpt", true}, {"ufs", true}, {"gptid", false}, {"disk_ident", false}};
        // Make ada1p2 a plain GPT partition with nothing recognisable on it.
        in.geomXml.replace("<type>freebsd-swap</type><label></label><rawuuid>uuid-ada1p2</rawuuid>", "<type>linux-data</type><label></label><rawuuid>uuid-ada1p2</rawuuid>");
        const Topology t = buildTopology(in);
        QCOMPARE(t.node("meta:discovery")->str("labelsShown"), QString("gpt, ufs"));
        QCOMPARE(t.node("meta:discovery")->str("labelsHidden"), QString("disk_ident, gptid"));
        auto argv = [](const Topology &topo, const QString &op, const QString &node, const QString &name = {}) {
            const Plan p = makePlan(topo, op, node, {{"name", name}}, PlanContext());
            QStringList all;
            for (const Step &s : p.steps)
                all << s.argv.join(' ');
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : all;
        };

        // A blank whole disk can be labelled; the plan says to use the label from then on.
        Plan p = makePlan(t, "glabel.label", "disk:ada4", {{"name", "backup"}}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"glabel", "label", "backup", "ada4"}));
        QVERIFY(!p.warnings.filter("use /dev/label/backup and not /dev/ada4").isEmpty());
        for (const char *bad : {"", "sixteen-chars-xx", "two words", "a/b", "-v"})
            QVERIFY2(argv(t, "glabel.label", "disk:ada4", bad)[0].contains("BLOCKED"), bad);
        // The last sector is not free on a disk with a partition table, nor on a device already holding a filesystem.
        QVERIFY(argv(t, "glabel.label", "disk:ada0", "x")[0].contains("backup copy in the last sector"));
        QVERIFY(argv(t, "glabel.label", "partition:da0s1", "x")[0].contains("already contains msdosfs"));
        QVERIFY(argv(t, "glabel.label", "label:gpt/efi-ada0", "x")[0].contains("Choose a disk, a partition"));
        // On a GPT partition it works, but the table's own label is the better tool.
        p = makePlan(t, "glabel.label", "partition:ada1p2", {{"name", "data"}}, PlanContext());
        QVERIFY(p.executable() && !p.warnings.filter("already has room for a label in the partition table").isEmpty());

        // An existing glabel label on the stick's partition.
        RawInputs labelled = in;
        labelled.geomXml.replace("msdosfs/STICK", "label/stick");
        Topology lt = buildTopology(labelled);
        QCOMPARE(argv(lt, "glabel.remove", "label:label/stick"), QStringList({"glabel stop stick", "glabel clear da0s1"}));
        QCOMPARE(argv(lt, "glabel.rename", "label:label/stick", "usb"), QStringList({"glabel stop stick", "glabel clear da0s1", "glabel label usb da0s1"}));
        QVERIFY(argv(lt, "glabel.rename", "label:label/stick", "stick")[0].contains("already the label"));
        QVERIFY(argv(lt, "glabel.label", "disk:ada4", "stick")[0].contains("already in use"));
        QVERIFY(argv(lt, "glabel.label", "partition:da0s1", "second")[0].contains("already has the label stick"));
        QVERIFY(argv(lt, "glabel.remove", "label:gpt/efi-ada0")[0].contains("Not a label made with glabel"));

        // Mounted through the label, or named by it in fstab: it stays.
        labelled.mounts.push_back({"/dev/label/stick", "/mnt", "msdosfs", {"rw"}, 1, 1, 0});
        QVERIFY(argv(buildTopology(labelled), "glabel.remove", "label:label/stick")[0].contains("Unmount /mnt first"));
        labelled.mounts.removeLast();
        labelled.fstab += "/dev/label/stick\t/media/stick\tmsdosfs\trw,noauto\t0\t0\n";
        QVERIFY(argv(buildTopology(labelled), "glabel.rename", "label:label/stick", "usb")[0].contains("/etc/fstab refers to /dev/label/stick"));

        QStringList ops;
        for (const Action &a : actionsFor(lt, "label:label/stick"))
            if (a.op.startsWith("glabel."))
                ops << a.op;
        QCOMPARE(ops, QStringList({"glabel.rename", "glabel.remove"}));
        for (const Action &a : actionsFor(t, "disk:ada4"))
            if (a.op == "glabel.label")
                QVERIFY(a.enabled && a.advanced);
        for (const Action &a : actionsFor(t, "label:gpt/efi-ada0"))
            QVERIFY(!a.op.startsWith("glabel."));
    }

    void secretsReachTheCommandAndNothingElse()
    {
        QTemporaryDir dir;
        Journal journal(dir.filePath("audit.jsonl"));
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        const QString passphrase = "correct horse battery";
        Plan p;
        p.title = "t";
        p.secrets = {{"passphrase", "Passphrase", true}};
        // The command checks what it was given on stdin, and (like a careless tool) echoes it back.
        p.steps = {{"Use the passphrase", {"sh", "-c", "read x; echo \"got: $x\"; echo \"again $x\" >&2; test \"$x\" = \"$(printf 'correct\\040horse\\040battery')\""},
                    true, {}, {}, {}, {}, "passphrase"}};
        // A plan carries the question, never an answer.
        const QByteArray planJson = QJsonDocument(p.toJson()).toJson();
        QVERIFY(planJson.contains("Passphrase") && !planJson.contains("correct horse"));
        QCOMPARE(Plan::fromJson(p.toJson()).secrets.size(), 1);
        QVERIFY(Plan::fromJson(p.toJson()).secrets[0].confirm);
        QCOMPARE(Plan::fromJson(p.toJson()).steps[0].stdinSecret, QString("passphrase"));

        QString err;
        QVERIFY(jobs.submit(p, "u", 1, &err).isEmpty());  // not supplied: refused before anything runs
        QVERIFY(err.contains("passphrase this plan needs was not supplied"));
        QVERIFY(jobs.submit(p, "u", 1, &err, {{"passphrase", "two\nlines"}}).isEmpty());
        QVERIFY(jobs.toJson().isEmpty());

        const QString id = jobs.submit(p, "u", 1, &err, {{"passphrase", passphrase}});
        QVERIFY2(!id.isEmpty(), qPrintable(err));
        QTRY_VERIFY(jobs.job(id)->done());
        const Job *job = jobs.job(id);
        QCOMPARE(job->state, QString("succeeded"));          // so the command really received it
        QCOMPARE(job->steps[0].out, QString("got: [secret]\n"));
        QCOMPARE(job->steps[0].err, QString("again [secret]\n"));
        QVERIFY(job->secrets.isEmpty());                     // forgotten once the job is over
        // Not in what clients are sent, and not in the audit journal.
        QVERIFY(!QJsonDocument(jobs.toJson()).toJson().contains("correct horse"));
        QFile f(journal.path());
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QByteArray written = f.readAll();
        QVERIFY(written.contains("job.finished") && !written.contains("correct horse"));

        // A wrong passphrase fails the job, and is not recorded either.
        const QString bad = jobs.submit(p, "u", 1, &err, {{"passphrase", "wrong guess"}});
        QTRY_VERIFY(jobs.job(bad)->done());
        QCOMPARE(jobs.job(bad)->state, QString("failed"));
        QVERIFY(!QJsonDocument(jobs.toJson()).toJson().contains("wrong guess"));
    }

    void geliEncryption()
    {
        // ada4 already set up for GELI, and optionally unlocked as ada4.eli.
        auto with = [](bool initialised, bool unlocked) {
            RawInputs in = inputs();
            if (initialised)
                in.fstyp.insert("ada4", "geli");
            if (unlocked)
                in.geomXml.replace("</mesh>", "<class id=\"k9\"><name>ELI</name><geom id=\"ge\"><name>ada4.eli</name><rank>2</rank><config></config>"
                                              + consumer("p_ada4") + provider("p_ada4eli", "ada4.eli", 1024000016896LL, "") + "</geom></class></mesh>");
            return in;
        };
        const Topology t = buildTopology(inputs());
        auto why = [](const Topology &topo, const QString &op, const QString &node, const QJsonObject &params = {}) {
            const Plan p = makePlan(topo, op, node, params, PlanContext());
            return p.steps.isEmpty() ? p.blockers.join(' ') : QString("<executable>");
        };

        // Set up: the passphrase is asked for twice at execution and passed on stdin; no step carries it.
        Plan p = makePlan(t, "geli.init", "disk:ada4", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("ada4"));
        QCOMPARE(p.secrets.size(), 1);
        QVERIFY(p.secrets[0].confirm);
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "init", "-s", "4096", "-e", "AES-XTS", "-l", "256", "-J", "-", "ada4"}));
        QCOMPARE(p.steps[0].stdinSecret, QString("passphrase"));
        QCOMPARE(p.steps[1].argv, QStringList({"geli", "attach", "-j", "-", "ada4"}));
        QCOMPARE(p.steps[1].stdinSecret, QString("passphrase"));
        QVERIFY(!p.warnings.filter("cannot be recovered by anyone").isEmpty());
        QVERIFY(why(t, "geli.init", "disk:ada0").contains("holds a partition table"));
        QVERIFY(why(t, "geli.init", "partition:ada0p1").contains("Unmount /boot/efi"));
        QVERIFY(why(buildTopology(with(true, false)), "geli.init", "disk:ada4").contains("already set up for GELI"));
        QVERIFY(!makePlan(t, "geli.init", "disk:ada4", {{"sectorsize", "123"}}, PlanContext()).executable());

        // Unlock.
        const Topology locked = buildTopology(with(true, false));
        p = makePlan(locked, "geli.attach", "disk:ada4", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "attach", "-j", "-", "ada4"}));
        QVERIFY(!p.secrets[0].confirm);  // an existing passphrase is asked for once
        QVERIFY(why(t, "geli.attach", "disk:ada4").contains("does not look like a GELI device"));

        // Lock, and what the unlocked device does to everything else.
        const Topology open = buildTopology(with(true, true));
        QVERIFY(why(open, "geli.attach", "disk:ada4").contains("already unlocked as ada4.eli"));
        QCOMPARE(makePlan(open, "geli.detach", "geom:ada4.eli", {}, PlanContext()).steps[0].argv, QStringList({"geli", "detach", "ada4.eli"}));
        QVERIFY(why(open, "geli.detach", "disk:ada4").contains("Not an unlocked GELI device"));
        RawInputs used = with(true, true);
        used.mounts.push_back({"/dev/ada4.eli", "/mnt", "ufs", {"rw"}, 1, 1, 0});
        const Topology mounted = buildTopology(used);
        QVERIFY(why(mounted, "geli.detach", "geom:ada4.eli").contains("Unmount /mnt first"));
        QVERIFY(why(mounted, "geli.kill", "disk:ada4").contains("Unmount /mnt first"));

        // Destroying the keys: destructive and typed, allowed whether locked or unlocked but idle.
        p = makePlan(open, "geli.kill", "disk:ada4", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "kill", "ada4"}));
        QCOMPARE(p.danger, Danger::Destructive);
        QVERIFY(p.secrets.isEmpty());
        QVERIFY(makePlan(locked, "geli.kill", "disk:ada4", {}, PlanContext()).executable());
        QVERIFY(why(t, "geli.kill", "disk:ada4").contains("does not look like a GELI device"));

        RawInputs bare = inputs();
        bare.capabilities = {QJsonObject{{"id", "geom.eli"}, {"available", false}, {"detail", "Missing: geom_eli.ko."}, {"hint", "base"}}};
        QVERIFY(why(buildTopology(bare), "geli.init", "disk:ada4").contains("Missing: geom_eli.ko"));

        auto ops = [](const Topology &topo, const QString &node) {
            QStringList l;
            for (const Action &a : actionsFor(topo, node))
                if (a.op.startsWith("geli."))
                    l << a.op + (a.advanced ? "(advanced)" : "");
            return l;
        };
        QCOMPARE(ops(t, "disk:ada4"), QStringList{"geli.init(advanced)"});
        QCOMPARE(ops(locked, "disk:ada4"), QStringList({"geli.attach", "geli.setkey", "geli.backup", "geli.boot(advanced)", "geli.kill(advanced)"}));
        QCOMPARE(ops(open, "disk:ada4"), QStringList({"geli.setkey", "geli.backup", "geli.boot(advanced)", "geli.kill(advanced)"}));

        // A key can be a passphrase, a key file, or both.
        p = makePlan(t, "geli.init", "disk:ada4", {{"keyfile", "/root/ada4.key"}}, PlanContext());
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "init", "-s", "4096", "-e", "AES-XTS", "-l", "256", "-J", "-", "-K", "/root/ada4.key", "ada4"}));
        QCOMPARE(p.steps[1].argv, QStringList({"geli", "attach", "-j", "-", "-k", "/root/ada4.key", "ada4"}));
        p = makePlan(locked, "geli.attach", "disk:ada4", {{"keyfile", "/root/ada4.key"}, {"passphrase", false}}, PlanContext());
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "attach", "-p", "-k", "/root/ada4.key", "ada4"}));
        QVERIFY(p.secrets.isEmpty() && p.steps[0].stdinSecret.isEmpty());
        QVERIFY(!p.warnings.filter("anyone who can read the key file").isEmpty());
        QVERIFY(why(locked, "geli.attach", "disk:ada4", {{"passphrase", false}}).contains("a passphrase, a key file, or both"));
        for (const char *bad : {"relative.key", "-", "/etc/../root/key", "/root/"})
            QVERIFY2(why(locked, "geli.attach", "disk:ada4", {{"keyfile", bad}}).contains("absolute path"), bad);

        // Changing the passphrase: only on an unlocked device, so the old one need not be asked for.
        p = makePlan(open, "geli.setkey", "disk:ada4", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "setkey", "-J", "-", "ada4"}));
        QCOMPARE(p.steps[0].stdinSecret, QString("passphrase"));
        QVERIFY(p.secrets[0].confirm);
        QVERIFY(!p.warnings.filter("still opens the device with the old passphrase").isEmpty());
        QVERIFY(why(locked, "geli.setkey", "disk:ada4").contains("Unlock ada4 first"));
        QVERIFY(why(t, "geli.setkey", "disk:ada4").contains("does not look like a GELI device"));

        // Saving the metadata: geli writes the file itself, at a path stormd fills in.
        p = makePlan(locked, "geli.backup", "disk:ada4", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "backup", "ada4", kSaveMarker}));
        QCOMPARE(p.steps[0].capture, QString("geli-backup-ada4.eli"));
        QCOMPARE(p.danger, Danger::Routine);

        // Restoring it: from a saved copy for a device of this name, typed, and only while locked.
        QVERIFY(why(locked, "geli.restore", "disk:ada4").contains("No saved metadata"));
        auto withSaved = [&](bool attached) {
            RawInputs in = with(true, attached);
            in.geliBackups = {"20261210-101500-abcdef12-geli-backup-ada4.eli", "20261101-090000-12345678-geli-backup-ada4.eli",
                              "20261201-090000-12345678-geli-backup-ada3.eli", "junk.eli"};
            return buildTopology(in);
        };
        const Topology saved = withSaved(false);
        QCOMPARE(saved.ofKind("elibackup").size(), 3);
        p = makePlan(saved, "geli.restore", "disk:ada4", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "restore", kSavedMarker, "ada4"}));
        QCOMPARE(p.steps[0].stdinBackup, QString("20261210-101500-abcdef12-geli-backup-ada4.eli"));  // newest by default
        QCOMPARE(p.danger, Danger::Destructive);
        QVERIFY(!p.confirmToken.isEmpty());
        QVERIFY(why(saved, "geli.restore", "disk:ada4", {{"backup", "20261201-090000-12345678-geli-backup-ada3.eli"}}).contains("Choose one of the saved copies"));
        QVERIFY(why(saved, "geli.restore", "disk:ada4", {{"backup", "../../etc/passwd"}}).contains("Choose one of the saved copies"));
        QVERIFY(why(withSaved(true), "geli.restore", "disk:ada4").contains("Lock it first"));
        QVERIFY(ops(saved, "disk:ada4").contains("geli.restore(advanced)"));

        // Unlocking at boot, three ways.
        p = makePlan(locked, "geli.boot", "disk:ada4", {{"when", "ask for the passphrase early, before the system starts"}}, PlanContext());
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "configure", "-b", "ada4"}));
        QCOMPARE(p.steps[1].argv, QStringList({"sysrc", "-f", "/boot/loader.conf", "geom_eli_load=YES"}));
        QVERIFY(p.preview.contains("geom_eli_load"));
        p = makePlan(locked, "geli.boot", "disk:ada4", {{"when", "unlock during startup (rc.conf)"}}, PlanContext());
        QCOMPARE(p.steps.size(), 1);
        QCOMPARE(p.steps[0].argv, QStringList({"sysrc", "geli_devices+=ada4"}));
        p = makePlan(locked, "geli.boot", "disk:ada4", {{"when", "do not unlock at boot"}}, PlanContext());
        QCOMPARE(p.steps[0].argv, QStringList({"geli", "configure", "-B", "ada4"}));
        QCOMPARE(p.steps[1].argv, QStringList({"sysrc", "geli_devices-=ada4"}));
        QVERIFY(why(locked, "geli.boot", "disk:ada4", {{"when", "sometimes"}}).contains("Choose when"));
        QCOMPARE(ops(open, "geom:ada4.eli"), QStringList{"geli.detach"});
        QVERIFY(ops(t, "disk:ada0").isEmpty());
    }

    void encryptedDatasets()
    {
        RawInputs in = inputs();
        auto row = [](const QString &name, const QString &mp, const QString &mounted, const QString &key, const QString &root) {
            return QStringList{name, "filesystem", "100", "900", "50", mp, mounted, "-", "lz4", "1.00", "aes-256-gcm", "on", "off", "g" + name,
                               "100", "0", key, root}.join('\t') + '\n';
        };
        in.zfsList += row("tank/secret", "/tank/secret", "yes", "available", "tank/secret")
                    + row("tank/secret/inner", "/tank/secret/inner", "yes", "available", "tank/secret")
                    + row("tank/vault", "/tank/vault", "no", "unavailable", "tank/vault");
        in.mounts.push_back({"tank/secret", "/tank/secret", "zfs", {"rw"}, 1, 1, 0});
        in.mounts.push_back({"tank/secret/inner", "/tank/secret/inner", "zfs", {"rw"}, 1, 1, 0});
        const Topology t = buildTopology(in);
        PlanContext c = ctx();
        QStringList busy;
        c.holders = [&](const QString &mp) { return mp == "/tank/secret/inner" ? busy : QStringList(); };
        auto why = [&](const QString &op, const QString &ds, const QJsonObject &params = {}) {
            const Plan p = makePlan(t, op, "dataset:" + ds, params, c);
            return p.steps.isEmpty() ? p.blockers.join(' ') : QString("<executable>");
        };

        // Creating with its own passphrase: asked twice at execution, given to zfs on stdin.
        Plan p = makePlan(t, "zfs.create", "dataset:tank/home", {{"name", "private"}, {"encrypt", true}}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "create", "-o", "encryption=on", "-o", "keyformat=passphrase", "-o", "keylocation=prompt", "tank/home/private"}));
        QCOMPARE(p.steps[0].stdinSecret, QString("passphrase"));
        QVERIFY(p.secrets.size() == 1 && p.secrets[0].confirm);
        // Inside an encrypted dataset the key is shared: no second passphrase, whatever was ticked.
        p = makePlan(t, "zfs.create", "dataset:tank/secret", {{"name", "more"}, {"encrypt", true}}, c);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "create", "tank/secret/more"}));
        QVERIFY(p.secrets.isEmpty() && !p.changes.filter("same key as tank/secret").isEmpty());
        QVERIFY(makePlan(t, "zfs.create", "dataset:tank/home", {{"name", "plain"}}, c).secrets.isEmpty());

        // Unlock: load the key, then mount.
        p = makePlan(t, "zfs.loadkey", "dataset:tank/vault", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "load-key", "tank/vault"}));
        QCOMPARE(p.steps[0].stdinSecret, QString("passphrase"));
        QCOMPARE(p.steps[1].argv, QStringList({"zfs", "mount", "tank/vault"}));
        QVERIFY(!p.secrets[0].confirm);
        QCOMPARE(makePlan(t, "zfs.loadkey", "dataset:tank/vault", {{"mount", false}}, c).steps.size(), 1);
        QVERIFY(why("zfs.loadkey", "tank/secret").contains("already unlocked"));
        // A locked dataset cannot be mounted the ordinary way.
        QVERIFY(why("mount", "tank/vault").contains("encrypted and locked"));

        // Lock: everything sharing the key is unmounted first, deepest first, and must be idle.
        p = makePlan(t, "zfs.unloadkey", "dataset:tank/secret", {}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QStringList commands;
        for (const Step &s : p.steps)
            commands << s.argv.join(' ');
        QCOMPARE(commands, QStringList({"zfs unmount tank/secret/inner", "zfs unmount tank/secret", "zfs unload-key tank/secret"}));
        busy << "vim (process 7, user alice): 1 open file";
        QVERIFY(why("zfs.unloadkey", "tank/secret").contains("/tank/secret/inner: vim"));
        busy.clear();
        QVERIFY(why("zfs.unloadkey", "tank/vault").contains("already locked"));

        // Changing the passphrase needs the dataset unlocked, and acts on the dataset that owns the key.
        p = makePlan(t, "zfs.changekey", "dataset:tank/secret", {}, c);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "change-key", "-o", "keyformat=passphrase", "-o", "keylocation=prompt", "tank/secret"}));
        QVERIFY(p.secrets[0].confirm && p.steps[0].stdinSecret == "passphrase");
        QVERIFY(why("zfs.changekey", "tank/vault").contains("has to be unlocked"));
        QVERIFY(why("zfs.changekey", "tank/secret/inner").contains("uses the key of tank/secret"));
        QVERIFY(why("zfs.loadkey", "tank/home").contains("Not an encrypted"));

        auto ops = [&](const QString &ds) {
            QStringList l;
            for (const Action &a : actionsFor(t, "dataset:" + ds))
                if (a.op.endsWith("key"))
                    l << a.op + (a.enabled ? "" : "!");
            return l;
        };
        QCOMPARE(ops("tank/secret"), QStringList({"zfs.unloadkey", "zfs.changekey"}));
        QCOMPARE(ops("tank/vault"), QStringList{"zfs.loadkey"});
        QVERIFY(ops("tank/secret/inner").isEmpty() && ops("tank/home").isEmpty());
    }

    void geomArrays()
    {
        // The fixture's gmirror gm0 (ada2 + ada3) carries pool "scratch". Variants: without the pool on it,
        // with ada3 still being rebuilt, and as a stripe instead of a mirror.
        auto with = [](bool idle, bool rebuilding, bool stripe) {
            RawInputs in = inputs();
            if (idle) {
                in.zpoolList = in.zpoolList.section('\n', 0, 0) + '\n';
                QStringList rows = in.zfsList.split('\n');
                rows.removeIf([](const QString &r) { return r.startsWith("scratch\t"); });
                in.zfsList = rows.join('\n');
                in.mounts.removeIf([](const RawMount &m) { return m.path == "/scratch"; });
            }
            if (rebuilding) {
                in.geomXml.replace("<config><State>COMPLETE</State></config>", "<config><State>DEGRADED</State></config>");
                in.geomXml.replace("<provider ref=\"p_ada2\"/><mode>r1w1e1</mode></consumer>",
                                   "<provider ref=\"p_ada2\"/><mode>r1w1e1</mode><config><State>ACTIVE</State></config></consumer>");
                in.geomXml.replace("<provider ref=\"p_ada3\"/><mode>r1w1e1</mode></consumer>",
                                   "<provider ref=\"p_ada3\"/><mode>r1w1e1</mode><config><State>SYNCHRONIZING</State><Synchronized>42%</Synchronized></config></consumer>");
            }
            if (stripe) {
                in.geomXml.replace("<name>MIRROR</name>", "<name>STRIPE</name>");
                in.geomXml.replace("mirror/gm0", "stripe/gm0");
            }
            return buildTopology(in);
        };
        auto commands = [](const Topology &topo, const QString &op, const QString &node, const QJsonObject &params = {}) {
            const Plan p = makePlan(topo, op, node, params, PlanContext());
            QStringList all;
            for (const Step &s : p.steps)
                all << s.argv.join(' ');
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : all;
        };
        const Topology t = with(false, false, false);

        // State and rebuild progress come from the kernel's description of each member.
        const Topology syncing = with(true, true, false);
        QCOMPARE(syncing.node("geom:mirror/gm0")->attrs["components"].toArray().size(), 2);
        QStringList notes;
        for (const Warning &w : topologyWarnings(syncing))
            if (w.nodeId == "geom:mirror/gm0")
                notes << w.severity + ": " + w.text;
        QVERIFY2(notes.filter("critical: mirror/gm0 is degraded").size() == 1 && notes.filter("info: mirror/gm0: ada3 is being rebuilt, 42% done").size() == 1,
                 qPrintable(notes.join(" | ")));

        // Create: the module is loaded and made permanent as visible steps, then the array is labelled.
        const QJsonArray two{"ada4 — x", "da0s1 — x"};
        Plan p = makePlan(t, "graid.create", "meta:discovery", {{"kind", "mirror"}, {"name", "gm1"}, {"devices", two}}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("gm1"));
        QCOMPARE(commands(t, "graid.create", "meta:discovery", {{"kind", "mirror"}, {"name", "gm1"}, {"devices", two}}),
                 QStringList({"kldload -n geom_mirror", "sysrc -f /boot/loader.conf geom_mirror_load=YES", "gmirror label gm1 ada4 da0s1"}));
        QVERIFY(!p.warnings.filter("differ in size").isEmpty());
        QVERIFY(p.fingerprints.contains("disk:da0") && p.locks.contains("disk:ada4"));
        p = makePlan(t, "graid.create", "meta:discovery", {{"kind", "stripe"}, {"name", "fast"}, {"devices", two}, {"persist", false}}, PlanContext());
        QCOMPARE(p.steps.size(), 2);
        QCOMPARE(p.steps[1].argv, QStringList({"gstripe", "label", "fast", "ada4", "da0s1"}));
        QVERIFY(!p.warnings.filter("no redundancy").isEmpty() && !p.warnings.filter("does not appear after a restart").isEmpty());
        QCOMPARE(commands(t, "graid.create", "meta:discovery", {{"kind", "concat"}, {"name", "big"}, {"devices", two}}).last(), QString("gconcat label big ada4 da0s1"));
        auto createWhy = [&](const QJsonObject &params) { return commands(t, "graid.create", "meta:discovery", params)[0]; };
        QVERIFY(createWhy({{"kind", "mirror"}, {"name", "gm0"}, {"devices", two}}).contains("/dev/mirror/gm0 already exists"));
        QVERIFY(createWhy({{"kind", "mirror"}, {"name", "gm1"}, {"devices", QJsonArray{"ada4 — x"}}}).contains("at least 2 devices; 1 selected"));
        QVERIFY(createWhy({{"kind", "raid5"}, {"name", "gm1"}, {"devices", two}}).contains("Choose mirror, stripe or concat"));
        QVERIFY(createWhy({{"kind", "mirror"}, {"name", "bad name"}, {"devices", two}}).contains("at most 15 characters"));
        QVERIFY(createWhy({{"kind", "mirror"}, {"name", "gm1"}, {"devices", QJsonArray{"ada4 — x", "ada0p3 — x"}}}).contains("ZFS pool 'tank'"));
        QVERIFY(createWhy({{"kind", "mirror"}, {"name", "gm1"}, {"devices", QJsonArray{"ada4 — x", "ada0 — x"}}}).contains("not a device an array can be built on"));

        // Destroy: refused while in use; a mirror cleans up after itself, stripe and concat need two steps.
        QVERIFY(commands(t, "graid.destroy", "geom:mirror/gm0")[0].contains("ZFS pool 'scratch'"));
        const Topology idle = with(true, false, false);
        p = makePlan(idle, "graid.destroy", "geom:mirror/gm0", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"gmirror", "destroy", "gm0"}));
        QCOMPARE(p.confirmToken, QString("gm0"));
        QCOMPARE(p.affected, QStringList({"ada2", "ada3"}));
        const Topology striped = with(true, false, true);
        QCOMPARE(commands(striped, "graid.destroy", "geom:stripe/gm0"), QStringList({"gstripe stop gm0", "gstripe clear ada2 ada3"}));
        QVERIFY(commands(striped, "gmirror.remove", "geom:stripe/gm0", {{"member", "ada3"}})[0].contains("cannot be added, removed or rebuilt"));

        // Members of a mirror. Adding is allowed while the mirror is in use.
        p = makePlan(t, "gmirror.insert", "geom:mirror/gm0", {{"device", "ada4 — x"}}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"gmirror", "insert", "gm0", "ada4"}));
        QCOMPARE(p.confirmToken, QString("ada4"));  // the new device's serial suffix
        QVERIFY(commands(t, "gmirror.insert", "geom:mirror/gm0", {{"device", "da0s1 — x"}})[0].contains("smaller than the mirror"));
        QCOMPARE(commands(t, "gmirror.remove", "geom:mirror/gm0", {{"member", "ada3"}}), QStringList{"gmirror remove gm0 ada3"});
        QVERIFY(!makePlan(t, "gmirror.remove", "geom:mirror/gm0", {{"member", "ada3"}}, PlanContext()).warnings.filter("without redundancy").isEmpty());
        QVERIFY(commands(t, "gmirror.remove", "geom:mirror/gm0", {{"member", "ada9"}})[0].contains("Choose one of the mirror's members: ada2, ada3"));
        // While ada3 is still being rebuilt, ada2 is the only good copy: it can be neither removed nor rebuilt.
        QVERIFY(commands(syncing, "gmirror.remove", "geom:mirror/gm0", {{"member", "ada2"}})[0].contains("only up-to-date member"));
        QVERIFY(commands(syncing, "gmirror.rebuild", "geom:mirror/gm0", {{"member", "ada2"}})[0].contains("only up-to-date member"));
        QCOMPARE(commands(syncing, "gmirror.remove", "geom:mirror/gm0", {{"member", "ada3"}}), QStringList{"gmirror remove gm0 ada3"});
        QCOMPARE(commands(syncing, "gmirror.rebuild", "geom:mirror/gm0", {{"member", "ada3"}}), QStringList{"gmirror rebuild gm0 ada3"});
        QCOMPARE(commands(syncing, "gmirror.forget", "geom:mirror/gm0"), QStringList{"gmirror forget gm0"});

        auto ops = [](const Topology &topo, const QString &node) {
            QStringList l;
            for (const Action &a : actionsFor(topo, node))
                if (a.op.startsWith("gmirror.") || a.op.startsWith("graid."))
                    l << a.op + (a.advanced ? "(advanced)" : "") + (a.enabled ? "" : "!");
            return l;
        };
        QCOMPARE(ops(t, "geom:mirror/gm0"), QStringList({"gmirror.insert", "gmirror.remove", "gmirror.rebuild", "gmirror.forget!", "graid.destroy(advanced)!"}));
        QCOMPARE(ops(syncing, "geom:mirror/gm0"), QStringList({"gmirror.insert", "gmirror.remove", "gmirror.rebuild", "gmirror.forget", "graid.destroy(advanced)"}));
        QCOMPARE(ops(striped, "geom:stripe/gm0"), QStringList{"graid.destroy(advanced)"});
        QCOMPARE(ops(t, "overview:"), QStringList{"graid.create(advanced)"});
        QVERIFY(ops(t, "disk:ada4").isEmpty());
    }

    void multipath()
    {
        // ada2 and ada3 as two paths to one device, instead of two halves of a mirror.
        auto with = [](const QString &stateOfAda3, const QString &overall) {
            RawInputs in = inputs();
            in.geomXml.replace("<name>MIRROR</name>", "<name>MULTIPATH</name>");
            in.geomXml.replace("mirror/gm0", "multipath/mp0");
            in.geomXml.replace("<name>gm0</name>", "<name>mp0</name>");
            in.geomXml.replace("<config><State>COMPLETE</State></config>", "<config><Mode>Active/Passive</Mode><State>" + overall + "</State></config>");
            in.geomXml.replace("<provider ref=\"p_ada2\"/><mode>r1w1e1</mode></consumer>",
                               "<provider ref=\"p_ada2\"/><mode>r1w1e1</mode><config><State>ACTIVE</State></config></consumer>");
            in.geomXml.replace("<provider ref=\"p_ada3\"/><mode>r1w1e1</mode></consumer>",
                               "<provider ref=\"p_ada3\"/><mode>r1w1e1</mode><config><State>" + stateOfAda3 + "</State></config></consumer>");
            return buildTopology(in);
        };
        auto command = [](const Topology &topo, const QString &op, const QString &path = {}) {
            const Plan p = makePlan(topo, op, "geom:multipath/mp0", {{"path", path}}, PlanContext());
            return p.steps.isEmpty() ? "BLOCKED: " + p.blockers.join(' ') : p.steps[0].argv.join(' ');
        };
        const Topology healthy = with("PASSIVE", "OPTIMAL");
        // The member disks know they are paths, so that they are not shown or handled as separate disks.
        QCOMPARE(healthy.node("disk:ada2")->str("multipath"), QString("multipath/mp0"));
        QCOMPARE(healthy.node("disk:ada3")->str("pathState"), QString("PASSIVE"));
        QCOMPARE(healthy.node("geom:multipath/mp0")->str("geom.mode"), QString("Active/Passive"));
        for (const Warning &w : topologyWarnings(healthy))
            QVERIFY2(w.nodeId != "geom:multipath/mp0", qPrintable(w.text));

        QCOMPARE(command(healthy, "gmultipath.fail", "ada3"), QString("gmultipath fail mp0 ada3"));
        QCOMPARE(command(healthy, "gmultipath.rotate"), QString("gmultipath rotate mp0"));
        QVERIFY(command(healthy, "gmultipath.restore", "ada3").contains("not marked as failed (state: PASSIVE)"));
        QVERIFY(command(healthy, "gmultipath.fail", "ada9").contains("Choose one of the device's paths: ada2, ada3"));

        // With one path failed, the other is all there is.
        const Topology degraded = with("FAIL", "DEGRADED");
        QStringList notes;
        for (const Warning &w : topologyWarnings(degraded))
            if (w.nodeId == "geom:multipath/mp0")
                notes << w.severity + ": " + w.text;
        QVERIFY2(notes.filter("warning: multipath/mp0 has lost a path").size() == 1 && notes.filter("the path through ada3 has failed").size() == 1,
                 qPrintable(notes.join(" | ")));
        QVERIFY(command(degraded, "gmultipath.fail", "ada2").contains("only working path"));
        QVERIFY(command(degraded, "gmultipath.fail", "ada3").contains("already marked as failed"));
        QVERIFY(command(degraded, "gmultipath.rotate").contains("no other working path"));
        QCOMPARE(command(degraded, "gmultipath.restore", "ada3"), QString("gmultipath restore mp0 ada3"));
        bool broken = false;
        for (const Warning &w : topologyWarnings(with("FAIL", "BROKEN")))
            broken = broken || (w.severity == "critical" && w.text.contains("no working path left"));
        QVERIFY(broken);

        auto ops = [](const Topology &topo) {
            QStringList l;
            for (const Action &a : actionsFor(topo, "geom:multipath/mp0"))
                if (a.op.startsWith("gmultipath."))
                    l << a.op + (a.enabled ? "" : "!");
            return l;
        };
        QCOMPARE(ops(healthy), QStringList({"gmultipath.fail", "gmultipath.restore!", "gmultipath.rotate"}));
        QCOMPARE(ops(degraded), QStringList({"gmultipath.fail!", "gmultipath.restore", "gmultipath.rotate!"}));
        QVERIFY(!makePlan(healthy, "gmultipath.fail", "disk:ada2", {{"path", "ada2"}}, PlanContext()).executable());
    }

    // Whatever a provider is part of, an operation that would overwrite it is refused and names what is using it.
    void destructiveOperationsNameTheConsumer()
    {
        RawInputs in = inputs();
        in.fstyp.insert("ada4", "geli");
        in.geomXml.replace("</mesh>", "<class id=\"k9\"><name>ELI</name><geom id=\"ge\"><name>ada4.eli</name><rank>2</rank><config></config>"
                                      + consumer("p_ada4") + provider("p_ada4eli", "ada4.eli", 1024000016896LL, "") + "</geom></class></mesh>");
        const Topology t = buildTopology(in);
        struct Case {
            QString node, expect;
        };
        // A gmirror member, an unlocked GELI device's backing disk, a pool member, a swap partition, a mounted partition.
        const QVector<Case> cases{{"disk:ada2", "mirror/gm0 (GEOM MIRROR)"}, {"disk:ada4", "ada4.eli (GEOM ELI)"},
                                  {"partition:ada0p3", "ZFS pool 'tank'"}, {"partition:ada0p2", "swap on ada0p2"},
                                  {"partition:ada0p1", "Unmount /boot/efi"}};
        const QVector<QPair<QString, QJsonObject>> operations{
            {"format.ufs", {}}, {"format.msdosfs", {}}, {"format.ext", {}}, {"format.ntfs", {}}, {"format.exfat", {}},
            {"swap.on", {}}, {"trim.device", {}}, {"gpart.create", {{"scheme", "GPT"}}}, {"gpart.delete", {}},
            {"geli.init", {}}, {"glabel.label", {{"name", "x"}}}};
        for (const Case &c : cases) {
            for (const auto &op : operations) {
                if (op.first == "gpart.delete" && !c.node.startsWith("partition:"))
                    continue;
                if (op.first == "gpart.create" && c.node.startsWith("partition:"))
                    continue;  // not offered on ordinary partitions
                if (op.first == "swap.on" && c.node == "partition:ada0p2")
                    continue;  // "already in use as swap" is the more direct answer there
                if (op.first == "geli.init" && c.node == "disk:ada4")
                    continue;  // "already set up for GELI" comes first
                const Plan p = makePlan(t, op.first, c.node, op.second, PlanContext());
                QVERIFY2(p.steps.isEmpty() && p.blockers.join(' ').contains(c.expect),
                         qPrintable(QStringLiteral("%1 on %2: %3").arg(op.first, c.node, p.steps.isEmpty() ? p.blockers.join(' ') : "EXECUTABLE")));
            }
            // The same devices cannot be handed to a new pool or array either.
            const QString dev = c.node.section(':', 1);
            const QJsonArray pair{dev + " — x", "da0s1 — x"};
            const Plan pool = makePlan(t, "zpool.create", "meta:discovery", {{"name", "p"}, {"layout", "mirror"}, {"devices", pair}}, PlanContext());
            QVERIFY2(pool.steps.isEmpty() && pool.blockers.join(' ').contains(c.expect), qPrintable("zpool.create with " + dev + ": " + pool.blockers.join(' ')));
            const Plan array = makePlan(t, "graid.create", "meta:discovery", {{"kind", "mirror"}, {"name", "a"}, {"devices", pair}}, PlanContext());
            QVERIFY2(array.steps.isEmpty() && array.blockers.join(' ').contains(c.expect), qPrintable("graid.create with " + dev + ": " + array.blockers.join(' ')));
        }
    }

    void datasetProperties()
    {
        const Topology t = buildTopology(inputs());
        PlanContext c = ctx();
        QStringList busy;
        c.holders = [&](const QString &mp) { return mp == "/tank/home/alice" ? busy : QStringList(); };
        auto set = [&](const QString &ds, const QString &prop, const QString &value) {
            const Plan p = makePlan(t, "zfs.set", "dataset:" + ds, {{"property", prop}, {"value", value}}, c);
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv;
        };

        // Fixed sets of values, with compression levels accepted too.
        QCOMPARE(set("tank/home", "compression", "zstd"), QStringList({"zfs", "set", "compression=zstd", "tank/home"}));
        QCOMPARE(set("tank/home", "compression", "zstd-19").join(" ").section(" ", 2, 2), QString("compression=zstd-19"));
        QCOMPARE(set("tank/home", "compression", "gzip-9").join(" ").section(" ", 2, 2), QString("compression=gzip-9"));
        QVERIFY(set("tank/home", "compression", "lz4")[0].contains("already lz4"));  // the fixture's current value
        QVERIFY(set("tank/home", "compression", "zstd-99")[0].contains("compression can be"));
        QVERIFY(set("tank/home", "atime", "sometimes")[0].contains("atime can be: on, off"));
        QCOMPARE(set("tank/home", "atime", "off").join(" ").section(" ", 2, 2), QString("atime=off"));

        // Sizes are checked and passed to ZFS as exact bytes.
        QCOMPARE(set("tank/home", "quota", "50G").join(" ").section(" ", 2, 2), QString("quota=53687091200"));
        QCOMPARE(set("tank/home", "quota", "none").join(" ").section(" ", 2, 2), QString("quota=none"));
        QCOMPARE(set("tank/home", "recordsize", "1M").join(" ").section(" ", 2, 2), QString("recordsize=1048576"));
        QVERIFY(set("tank/home", "recordsize", "3M")[0].contains("power of two"));
        QVERIFY(set("tank/home", "recordsize", "32M")[0].contains("power of two"));
        QVERIFY(set("tank/home", "quota", "lots")[0].contains("as a size"));
        QVERIFY(set("tank/home", "quota", "50")[0].contains("already uses"));  // 50 bytes; the fixture dataset uses 100
        QVERIFY(set("tank/home", "volsize", "10G")[0].contains("Only volumes have a size"));

        // What ZFS reports, and what is fixed at creation, cannot be set.
        QVERIFY(set("tank/home", "used", "1G")[0].contains("Reported by ZFS"));
        QVERIFY(set("tank/home", "casesensitivity", "insensitive")[0].contains("Fixed when the dataset is created"));
        QVERIFY(set("tank/home", "encryption", "on")[0].contains("Fixed when the dataset is created"));
        for (const char *bad : {"", "Compression", "compression=off", "a b", "-o", "quota;reboot"})
            QVERIFY2(set("tank/home", bad, "on")[0].contains("Choose a property"), bad);
        QVERIFY(set("tank/home", "sharenfs", "line one\nline two")[0].contains("plain text on one line"));

        // Unknown and user properties pass through, with a note.
        Plan p = makePlan(t, "zfs.set", "dataset:tank/home", {{"property", "com.example:backup"}, {"value", "weekly"}}, c);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "set", "com.example:backup=weekly", "tank/home"}));
        QVERIFY(!p.warnings.filter("user property").isEmpty());
        p = makePlan(t, "zfs.set", "dataset:tank/home", {{"property", "futurefeature"}, {"value", "on"}}, c);
        QVERIFY(p.executable() && !p.warnings.filter("STORM does not know the property").isEmpty());

        // Changing where a filesystem is mounted remounts it: nobody may be using it, and the new place must be free.
        p = makePlan(t, "zfs.set", "dataset:tank/home/alice", {{"property", "mountpoint"}, {"value", "/srv/alice"}}, c);
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "set", "mountpoint=/srv/alice", "tank/home/alice"}));
        QVERIFY(!p.steps[0].cancelSafe);
        QVERIFY(!p.changes.filter("mount it again at its new place").isEmpty());
        busy << "vim (process 7, user alice): 1 open file";
        QVERIFY(set("tank/home/alice", "mountpoint", "/srv/alice")[0].contains("/tank/home/alice is in use by vim"));
        QVERIFY(set("tank/home", "mountpoint", "/srv/home")[0].contains("vim"));  // a child below it is busy
        QVERIFY(set("tank/home/alice", "canmount", "off")[0].contains("vim"));
        QCOMPARE(set("tank/home/alice", "compression", "zstd").join(" ").section(" ", 2, 2), QString("compression=zstd"));  // unrelated to mounting: fine
        busy.clear();
        QVERIFY(set("tank/home/alice", "mountpoint", "/tank")[0].contains("already mounted at /tank"));
        QVERIFY(set("tank/home/alice", "mountpoint", "relative")[0].contains("absolute path"));
        QCOMPARE(set("tank/home/alice", "mountpoint", "legacy").join(" ").section(" ", 2, 2), QString("mountpoint=legacy"));
        QVERIFY(!makePlan(t, "zfs.set", "dataset:tank/home", {{"property", "mountpoint"}, {"value", "/srv/home"}}, c).warnings.filter("move with it").isEmpty());

        // Risky settings say so.
        QVERIFY(!makePlan(t, "zfs.set", "dataset:tank/home", {{"property", "sync"}, {"value", "disabled"}}, c).warnings.filter("believed were committed").isEmpty());
        QVERIFY(!makePlan(t, "zfs.set", "dataset:tank/home", {{"property", "dedup"}, {"value", "on"}}, c).warnings.filter("does not undo it").isEmpty());

        // Reset to the inherited value.
        p = makePlan(t, "zfs.inherit", "dataset:tank/home/alice", {{"property", "compression"}}, c);
        QCOMPARE(p.steps[0].argv, QStringList({"zfs", "inherit", "compression", "tank/home/alice"}));
        QVERIFY(!p.changes.filter("follows tank/home").isEmpty());
        QVERIFY(!makePlan(t, "zfs.inherit", "dataset:tank", {{"property", "compression"}}, c).changes.filter("ZFS default applies").isEmpty());
        QVERIFY(!makePlan(t, "zfs.inherit", "dataset:tank/home", {{"property", "used"}}, c).executable());
        QVERIFY(!makePlan(t, "zfs.set", "snapshot:tank/home@monday", {{"property", "atime"}, {"value", "off"}}, c).executable());

        // Shrinking a volume is destructive; the table the GUI reads agrees with the planner.
        const PropertyInfo comp = datasetPropertyInfo("compression");
        QVERIFY(comp.known && comp.editable && comp.choices.contains("zstd"));
        QVERIFY(!datasetPropertyInfo("used").editable && !datasetPropertyInfo("volblocksize").editable);
        QVERIFY(datasetPropertyInfo("org.example:x").editable && !datasetPropertyInfo("org.example:x").known);
        QVERIFY(commonDatasetProperties().contains("mountpoint"));
    }

    void poolMaintenance()
    {
        // tank with the given scan_stats, as zpool status -j -p reports them.
        auto withScan = [](const QJsonObject &stats, const QString &status = {}) {
            RawInputs in = inputs();
            QJsonObject root = QJsonDocument::fromJson(in.zpoolStatusJson).object();
            QJsonObject pools = root["pools"].toObject(), tank = pools["tank"].toObject();
            if (!stats.isEmpty())
                tank["scan_stats"] = stats;
            if (!status.isEmpty())
                tank["status"] = status;
            pools["tank"] = tank;
            root["pools"] = pools;
            in.zpoolStatusJson = QJsonDocument(root).toJson();
            return in;
        };
        auto argv = [](const Topology &topo, const QString &op, const QJsonObject &params = {}) {
            const Plan p = makePlan(topo, op, "pool:tank", params, PlanContext());
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv;
        };
        auto ops = [](const Topology &topo) {
            QStringList l;
            for (const Action &a : actionsFor(topo, "pool:tank"))
                if (a.op.startsWith("zpool.scrub") || a.op == "zpool.upgrade")
                    l << a.op + (a.enabled ? "" : "!");
            return l;
        };

        // A running scrub can be paused or stopped, and shows how far it is.
        const Topology running = buildTopology(withScan({{"function", "SCRUB"}, {"state", "SCANNING"}, {"to_examine", "1000"}, {"issued", "421"}, {"scrub_pause", "0"}}));
        QCOMPARE(running.node("pool:tank")->str("scanSummary"), QString("scrub in progress, 42.1% done (421 B of 1000 B checked)"));
        // With the time known, the rest is estimated from how fast this pass has gone, pauses not counted.
        RawInputs timed = withScan({{"function", "RESILVER"}, {"state", "SCANNING"}, {"to_examine", "1000"}, {"issued", "400"}, {"scrub_pause", "0"},
                                    {"pass_start", "1000"}, {"scrub_spent_paused", "20"}, {"issued_bytes_per_scan", "400"}, {"skipped", "0"}});
        timed.now = 1120;  // 100 s of work for 400 B: 600 B more take 150 s
        QCOMPARE(buildTopology(timed).node("pool:tank")->str("scanSummary"),
                 QString("resilver in progress, 40.0% done (400 B of 1000 B checked), about 3 minutes left"));
        QCOMPARE(buildTopology(timed).node("pool:tank")->num("scanSecondsLeft"), qint64(150));
        timed.now = 1025;  // too early to say
        QVERIFY(!buildTopology(timed).node("pool:tank")->str("scanSummary").contains("left"));

        // "written" comes with the dataset list when the collector asked for it; defaults come from STORM's table.
        RawInputs wr = inputs();
        wr.zfsList = "tank/home@monday\tsnapshot\t100\t900\t50\t-\t-\t-\tlz4\t1.50\toff\ton\toff\tg1\t1700000000\t0\t-\t-\t4096\n";
        QCOMPARE(buildTopology(wr).node("snapshot:tank/home@monday")->num("written"), qint64(4096));
        QVERIFY(!buildTopology(inputs()).node("snapshot:tank/home@monday")->attrs.contains("written"));
        QCOMPARE(datasetPropertyInfo("recordsize").defaultValue, QString("131072"));
        QCOMPARE(datasetPropertyInfo("compression").defaultValue, QString("on"));
        QVERIFY(datasetPropertyInfo("mountpoint").defaultValue.isEmpty() && datasetPropertyInfo("used").defaultValue.isEmpty());
        QCOMPARE(ops(running), QStringList({"zpool.scrub!", "zpool.scrub.pause", "zpool.scrub.stop", "zpool.upgrade!"}));
        QCOMPARE(argv(running, "zpool.scrub.pause"), QStringList({"zpool", "scrub", "-p", "tank"}));
        QCOMPARE(argv(running, "zpool.scrub.stop"), QStringList({"zpool", "scrub", "-s", "tank"}));
        QVERIFY(argv(running, "zpool.scrub.resume")[0].contains("no paused scrub"));

        const Topology paused = buildTopology(withScan({{"function", "SCRUB"}, {"state", "SCANNING"}, {"to_examine", "1000"}, {"issued", "421"}, {"scrub_pause", "1796515478"}}));
        QVERIFY(paused.node("pool:tank")->str("scanSummary").startsWith("scrub paused, 42.1% done"));
        QCOMPARE(ops(paused), QStringList({"zpool.scrub!", "zpool.scrub.resume", "zpool.scrub.stop", "zpool.upgrade!"}));
        QCOMPARE(argv(paused, "zpool.scrub.resume"), QStringList({"zpool", "scrub", "tank"}));
        QVERIFY(argv(paused, "zpool.scrub.pause")[0].contains("already paused"));

        // A resilver is not a scrub: it cannot be paused or stopped here.
        const Topology resilver = buildTopology(withScan({{"function", "RESILVER"}, {"state", "SCANNING"}, {"to_examine", "10"}, {"issued", "5"}}));
        QCOMPARE(ops(resilver), QStringList({"zpool.scrub!", "zpool.upgrade!"}));
        QVERIFY(argv(resilver, "zpool.scrub.stop")[0].contains("running a resilver, not a scrub"));

        const Topology finished = buildTopology(withScan({{"function", "SCRUB"}, {"state", "FINISHED"}, {"end_time", "1796515478"}, {"errors", "0"}}));
        QVERIFY2(finished.node("pool:tank")->str("scanSummary").startsWith("last scrub finished 20") && finished.node("pool:tank")->str("scanSummary").endsWith("0 error(s)"),
                 qPrintable(finished.node("pool:tank")->str("scanSummary")));
        QCOMPARE(ops(finished), QStringList({"zpool.scrub", "zpool.upgrade!"}));
        QVERIFY(argv(finished, "zpool.scrub.pause")[0].contains("No scrub is running"));

        // TRIM of the pool's free space.
        const Topology t = buildTopology(inputs());
        QCOMPARE(argv(t, "zpool.trim"), QStringList({"zpool", "trim", "tank"}));
        QCOMPARE(argv(t, "zpool.trim.cancel"), QStringList({"zpool", "trim", "-c", "tank"}));
        RawInputs noTrim = inputs();
        noTrim.deleteMethod = {{"ada0", "NONE"}, {"ada1", "NONE"}};
        QVERIFY(argv(buildTopology(noTrim), "zpool.trim")[0].contains("None of the pool's devices supports TRIM"));
        noTrim.deleteMethod = {{"ada0", "NONE"}, {"ada1", "DSM_TRIM"}};
        QVERIFY(!makePlan(buildTopology(noTrim), "zpool.trim", "pool:tank", {}, PlanContext()).warnings.filter("ada0 do not support TRIM").isEmpty());

        // Properties: only known ones, only valid values, only a real change.
        QCOMPARE(argv(t, "zpool.set", {{"property", "autotrim"}, {"value", "on"}}), QStringList({"zpool", "set", "autotrim=on", "tank"}));
        QVERIFY(argv(t, "zpool.set", {{"property", "autotrim"}, {"value", "off"}})[0].contains("already 'off'"));
        QVERIFY(argv(t, "zpool.set", {{"property", "autotrim"}, {"value", "maybe"}})[0].contains("can be: on, off"));
        QVERIFY(argv(t, "zpool.set", {{"property", "ashift"}, {"value", "12"}})[0].contains("Choose a property"));
        QVERIFY(argv(t, "zpool.set", {{"property", "autotrim=on -f"}, {"value", "on"}})[0].contains("Choose a property"));
        QCOMPARE(argv(t, "zpool.set", {{"property", "comment"}, {"value", "backup pool"}}), QStringList({"zpool", "set", "comment=backup pool", "tank"}));
        QVERIFY(argv(t, "zpool.set", {{"property", "comment"}, {"value", QString(33, 'x')}})[0].contains("at most 32"));
        QCOMPARE(argv(t, "zpool.set", {{"property", "bootfs"}, {"value", "tank/home"}}), QStringList({"zpool", "set", "bootfs=tank/home", "tank"}));
        QVERIFY(argv(t, "zpool.set", {{"property", "bootfs"}, {"value", "scratch"}})[0].contains("must be a filesystem in pool tank"));
        QVERIFY(argv(t, "zpool.set", {{"property", "bootfs"}, {"value", "tank/home@monday"}})[0].contains("must be a filesystem"));
        QVERIFY(argv(t, "zpool.set", {{"property", "bootfs"}, {"value", ""}})[0].contains("already not set"));
        Plan p = makePlan(t, "zpool.set", "pool:tank", {{"property", "failmode"}, {"value", "panic"}}, PlanContext());
        QVERIFY(p.executable() && !p.warnings.filter("crashes on purpose").isEmpty());
        // When the collector supplies the extra columns, the current values are known.
        RawInputs full = inputs();
        full.zpoolList = "tank\t1000\t850\t150\t10\t85\t1.00\tONLINE\t1\toff\ttank/home\ton\toff\tcontinue\toff\tmain pool\n";
        const Topology ft = buildTopology(full);
        QCOMPARE(ft.node("pool:tank")->str("failmode"), QString("continue"));
        QCOMPARE(ft.node("pool:tank")->str("comment"), QString("main pool"));
        QVERIFY(argv(ft, "zpool.set", {{"property", "autoexpand"}, {"value", "on"}})[0].contains("already 'on'"));
        QCOMPARE(argv(ft, "zpool.set", {{"property", "bootfs"}, {"value", ""}}), QStringList({"zpool", "set", "bootfs=", "tank"}));

        // Upgrading features is offered only when ZFS says there is something to enable, and is typed.
        QVERIFY(argv(t, "zpool.upgrade").contains("upgrade"));  // the plan itself is always available by name...
        QVERIFY(ops(t).contains("zpool.upgrade!"));             // ...but the action is disabled without a reason to
        RawInputs old = withScan({}, "Some supported and requested features are not enabled on the pool. The pool can still be used, but some features are unavailable.");
        old.zpoolList = full.zpoolList;
        const Topology ot = buildTopology(old);
        QVERIFY(ops(ot).contains("zpool.upgrade"));
        p = makePlan(ot, "zpool.upgrade", "pool:tank", {}, PlanContext());
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "upgrade", "tank"}));
        QCOMPARE(p.confirmToken, QString("tank"));
        QVERIFY(!p.warnings.filter("There is no way back").isEmpty());
        QVERIFY(!p.warnings.filter("update the boot code").isEmpty());  // bootfs is set on this pool
    }

    void poolDevices()
    {
        // Edits the captured `zpool status` JSON: marks tank's second mirror half faulted, and gives tank a log device.
        auto withStatus = [](bool secondHalfFaulted, bool withLog) {
            RawInputs in = inputs();
            QJsonObject root = QJsonDocument::fromJson(in.zpoolStatusJson).object();
            QJsonObject pools = root["pools"].toObject(), tank = pools["tank"].toObject();
            QJsonObject vdevs = tank["vdevs"].toObject(), top = vdevs["tank"].toObject();
            QJsonObject groups = top["vdevs"].toObject(), mirror = groups["mirror-0"].toObject(), leaves = mirror["vdevs"].toObject();
            if (secondHalfFaulted) {
                QJsonObject half = leaves["ada1p3"].toObject();
                half["state"] = "FAULTED";
                leaves["ada1p3"] = half;
            }
            mirror["vdevs"] = leaves;
            groups["mirror-0"] = mirror;
            top["vdevs"] = groups;
            vdevs["tank"] = top;
            tank["vdevs"] = vdevs;
            if (withLog)
                tank["logs"] = QJsonObject{{"slog", QJsonObject{{"name", "slog"}, {"vdev_type", "disk"}, {"guid", "301"}, {"path", "/dev/nope"}, {"state", "ONLINE"}}}};
            pools["tank"] = tank;
            root["pools"] = pools;
            in.zpoolStatusJson = QJsonDocument(root).toJson();
            return in;
        };
        const Topology t = buildTopology(inputs());
        auto argv = [](const Topology &topo, const QString &op, const QString &node, const QJsonObject &params = {}) {
            const Plan p = makePlan(topo, op, node, params, PlanContext());
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps.last().argv;
        };
        auto ops = [](const Topology &topo, const QString &node) {
            QStringList l;
            for (const Action &a : actionsFor(topo, node))
                if (a.op.startsWith("vdev."))
                    l << a.op + (a.advanced ? "(advanced)" : "") + (a.enabled ? "" : "!");
            return l;
        };
        const QString half = "vdev:tank/101", other = "vdev:tank/102", lone = "vdev:scratch/201";

        // A healthy mirror half: devices are named to zpool by guid.
        QCOMPARE(ops(t, half), QStringList({"vdev.clear!", "vdev.offline", "vdev.replace", "vdev.attach", "vdev.detach(advanced)"}));
        QCOMPARE(argv(t, "vdev.offline", half), QStringList({"zpool", "offline", "tank", "101"}));
        QCOMPARE(argv(t, "vdev.detach", half), QStringList({"zpool", "detach", "tank", "101"}));
        QVERIFY(!makePlan(t, "vdev.detach", half, {}, PlanContext()).warnings.filter("no redundancy any more").isEmpty());
        QCOMPARE(argv(t, "vdev.clear", other), QStringList({"zpool", "clear", "tank", "102"}));  // it has checksum errors
        QCOMPARE(argv(t, "vdev.clear", "pool:tank"), QStringList({"zpool", "clear", "tank"}));
        QVERIFY(argv(t, "vdev.online", half)[0].contains("already online"));
        QVERIFY(argv(t, "vdev.offline", "vdev:tank/100")[0].contains("not a whole group"));

        // With the other half faulted, this one is the last copy: it cannot be taken away.
        const Topology degraded = buildTopology(withStatus(true, false));
        QVERIFY2(argv(degraded, "vdev.offline", half)[0].contains("the pool's data would be unavailable"), qPrintable(argv(degraded, "vdev.offline", half)[0]));
        QVERIFY(argv(degraded, "vdev.detach", half)[0].contains("BLOCKED"));
        QCOMPARE(argv(degraded, "vdev.online", other), QStringList({"zpool", "online", "tank", "102"}));
        QVERIFY(ops(degraded, other).contains("vdev.online") && !ops(degraded, other).contains("vdev.offline"));
        QVERIFY(ops(degraded, half).contains("vdev.offline!"));

        // A lone device has nothing to fall back on, but it can be given a mirror.
        QVERIFY(argv(t, "vdev.offline", lone)[0].contains("no redundancy to fall back on"));
        QVERIFY(argv(t, "vdev.detach", lone)[0].contains("Only a member of a mirror"));
        QString ada4;
        for (const Action &a : actionsFor(t, lone))
            if (a.op == "vdev.attach") {
                QCOMPARE(a.title, QString("Mirror this device"));
                QCOMPARE(a.params[0].choices.size(), 1);  // only ada4 is idle and large enough
                ada4 = a.params[0].choices.first();
            }
        QVERIFY(ada4.startsWith("ada4 "));
        Plan p = makePlan(t, "vdev.attach", lone, {{"device", ada4}}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "attach", "scratch", "201", "/dev/ada4"}));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("ada4"));  // serial suffix of the device that gets overwritten
        QVERIFY(p.fingerprints.contains("disk:ada4") && p.locks.contains("pool:scratch") && p.locks.contains("disk:ada4"));

        // Replace: the new device must be large enough; existing data on it means -f, and the plan says what is there.
        QCOMPARE(argv(t, "vdev.replace", half, {{"device", ada4}}), QStringList({"zpool", "replace", "tank", "101", "/dev/ada4"}));
        QVERIFY(argv(t, "vdev.replace", half, {{"device", "da0s1 — small"}})[0].contains("is smaller than the device it would stand in for"));
        QVERIFY(argv(t, "vdev.replace", half, {{"device", "ada0p1 — mounted"}})[0].contains("Unmount /boot/efi"));
        QVERIFY(argv(t, "vdev.replace", half, {{"device", ""}})[0].contains("Choose the device"));
        RawInputs used = inputs();
        used.fstyp.insert("ada4", "ufs");
        QCOMPARE(argv(buildTopology(used), "vdev.replace", half, {{"device", ada4}}), QStringList({"zpool", "replace", "-f", "tank", "101", "/dev/ada4"}));
        QVERIFY(argv(t, "vdev.attach", "vdev:tank/100", {{"device", ada4}})[0].contains("not a group"));

        // Adding devices: data must match the pool's existing protection.
        auto add = [&](const QString &pool, const QString &role, const QString &layout, const QStringList &devs) {
            QJsonArray chosen;
            for (const QString &d : devs)
                chosen.append(d + " — x");
            return makePlan(t, "vdev.add", "pool:" + pool, {{"role", role}, {"layout", layout}, {"devices", chosen}}, PlanContext());
        };
        p = add("tank", "more storage (data)", "mirror", {"ada4", "ada1p2"});
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "add", "-f", "tank", "mirror", "/dev/ada4", "/dev/ada1p2"}));  // ada1p2 is typed as swap
        QCOMPARE(p.confirmToken, QString("tank"));
        QCOMPARE(p.affected, QStringList({"ada4", "ada1p2"}));
        QVERIFY(!p.warnings.filter("cannot be removed again").isEmpty());
        QVERIFY2(add("tank", "more storage (data)", "single", {"ada4"}).blockers.join(' ').contains("stores its data on mirror vdevs"), "lone disk into a mirror pool");
        QCOMPARE(add("scratch", "more storage (data)", "single", {"ada4"}).steps[0].argv, QStringList({"zpool", "add", "scratch", "/dev/ada4"}));
        p = add("tank", "log (separate intent log)", "single", {"ada4"});
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "add", "tank", "log", "/dev/ada4"}));
        QVERIFY(!p.warnings.filter("unmirrored log device").isEmpty());
        QCOMPARE(add("tank", "spare (hot spare)", "single", {"ada4"}).steps[0].argv, QStringList({"zpool", "add", "tank", "spare", "/dev/ada4"}));
        QVERIFY(!add("tank", "special (metadata)", "single", {"ada4"}).warnings.filter("loses the whole pool").isEmpty());
        QVERIFY(add("tank", "cache (L2ARC)", "mirror", {"ada4", "ada1p2"}).blockers.join(' ').contains("always added singly"));
        QVERIFY(add("tank", "log (separate intent log)", "raidz1", {"ada4", "ada1p2", "ada1p1"}).blockers.join(' ').contains("not raidz"));
        QVERIFY(add("tank", "more storage (data)", "mirror", {"ada4"}).blockers.join(' ').contains("needs at least 2"));
        QVERIFY(add("tank", "more storage (data)", "mirror", {"ada4", "ada4"}).blockers.join(' ').contains("listed twice"));
        QVERIFY(add("tank", "more storage (data)", "mirror", {"ada4", "ada0p3"}).blockers.join(' ').contains("ZFS pool 'tank'"));
        QVERIFY(add("tank", "nonsense", "mirror", {"ada4", "ada1p2"}).blockers.join(' ').contains("Choose what the devices are for"));

        // Log, cache and spare devices can be removed; data devices cannot.
        const Topology logged = buildTopology(withStatus(false, true));
        QCOMPARE(logged.node("vdev:tank/301")->str("class"), QString("logs"));
        QCOMPARE(argv(logged, "vdev.remove", "vdev:tank/301"), QStringList({"zpool", "remove", "tank", "301"}));
        QVERIFY(ops(logged, "vdev:tank/301").contains("vdev.remove"));
        QVERIFY(argv(t, "vdev.remove", half)[0].contains("remove that group as a whole"));

        // A device that holds data can be removed when ZFS can move its data elsewhere.
        auto twoTop = [](const QString &secondType, qint64 alloc, const QString &secondAshift) {
            RawInputs in = inputs();
            QJsonObject root = QJsonDocument::fromJson(in.zpoolStatusJson).object();
            QJsonObject pools = root["pools"].toObject(), tank = pools["tank"].toObject();
            QJsonObject vdevs = tank["vdevs"].toObject(), top = vdevs["tank"].toObject(), groups = top["vdevs"].toObject();
            QJsonObject first = groups["mirror-0"].toObject();
            first["alloc_space"] = QString::number(alloc);
            first["total_space"] = "1000";
            first["configured_ashift"] = "12";
            groups["mirror-0"] = first;
            groups["second"] = QJsonObject{{"name", "second"}, {"vdev_type", secondType}, {"guid", "400"}, {"class", "normal"},
                                           {"state", "ONLINE"}, {"alloc_space", "100"}, {"total_space", "1000"}, {"configured_ashift", secondAshift}};
            top["vdevs"] = groups;
            vdevs["tank"] = top;
            tank["vdevs"] = vdevs;
            pools["tank"] = tank;
            root["pools"] = pools;
            in.zpoolStatusJson = QJsonDocument(root).toJson();
            return buildTopology(in);
        };
        QVERIFY2(argv(t, "vdev.remove", "vdev:tank/100")[0].contains("only data device"), qPrintable(argv(t, "vdev.remove", "vdev:tank/100")[0]));
        QVERIFY(ops(t, "vdev:tank/100").contains("vdev.remove(advanced)!"));
        const Topology two = twoTop("disk", 500, "12");
        p = makePlan(two, "vdev.remove", "vdev:tank/100", {}, PlanContext());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "remove", "tank", "100"}));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("tank"));
        QVERIFY(!p.changes.filter("becomes smaller").isEmpty() && !p.warnings.filter("permanent table").isEmpty());
        QVERIFY(ops(two, "vdev:tank/100").contains("vdev.remove(advanced)") && ops(two, "vdev:tank/400").contains("vdev.remove(advanced)"));
        QVERIFY(argv(twoTop("disk", 950, "12"), "vdev.remove", "vdev:tank/100")[0].contains("have only 900 B free"));
        QVERIFY(argv(twoTop("raidz1", 500, "12"), "vdev.remove", "vdev:tank/100")[0].contains("raidz or draid"));
        QVERIFY(argv(twoTop("disk", 500, "9"), "vdev.remove", "vdev:tank/100")[0].contains("different sector size"));
        QVERIFY(argv(t, "vdev.rewire", half)[0].contains("Unknown operation"));
        QVERIFY(ops(t, "pool:tank").contains("vdev.add") && ops(t, "pool:tank").contains("vdev.clear"));
    }

    void poolImport()
    {
        RawInputs in = inputs();
        in.zpoolImport =
            "   pool: archive\n     id: 15451357997522795478\n  state: ONLINE\n action: The pool can be imported using its name or numeric identifier.\n"
            " config:\n\n\tarchive     ONLINE\n\t  ada9      ONLINE\n\n"
            "   pool: tank\n     id: 777\n  state: ONLINE\nstatus: The pool was last accessed by another system.\n"
            " action: The pool can be imported using its name or numeric identifier and\n\tthe '-f' flag.\n"
            "   see: https://openzfs.github.io/openzfs-docs/msg/ZFS-8000-EY\n config:\n\n\ttank        ONLINE\n\t  ada8      ONLINE\n\n"
            "   pool: broken\n     id: 888\n  state: UNAVAIL\nstatus: One or more devices are missing from the system.\n"
            " action: The pool cannot be imported. Attach the missing\n\tdevices and try again.\n config:\n\n\tbroken      UNAVAIL  insufficient replicas\n";
        in.zpoolImportDestroyed = "   pool: old\n     id: 999\n  state: ONLINE (DESTROYED)\n action: The pool can be imported using its name or numeric identifier.\n config:\n\n\told  ONLINE\n";
        const QVector<QJsonObject> parsed = parseZpoolImport(in.zpoolImport);
        QCOMPARE(parsed.size(), 3);
        QCOMPARE(parsed[0]["pool"].toString(), QString("archive"));
        QCOMPARE(parsed[0]["guid"].toString(), QString("15451357997522795478"));
        QVERIFY(parsed[0]["config"].toString().contains("ada9"));
        QVERIFY(parsed[1]["action"].toString().endsWith("and the '-f' flag."));  // continuation lines are joined
        QVERIFY(parseZpoolImport("no pools available to import\n").isEmpty());

        const Topology t = buildTopology(in);
        QCOMPARE(t.ofKind("importable").size(), 4);
        auto argv = [&](const QString &id, const QJsonObject &params) {
            const Plan p = makePlan(t, "zpool.import", "importable:" + id, params, ctx());
            return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv;
        };
        const QString archive = "15451357997522795478";
        QCOMPARE(argv(archive, {}), QStringList({"zpool", "import", archive}));
        QCOMPARE(argv(archive, {{"remember", false}}), QStringList({"zpool", "import", "-o", "cachefile=none", archive}));
        QCOMPARE(argv(archive, {{"name", "vault"}, {"altroot", "/mnt"}, {"readonly", true}}),
                 QStringList({"zpool", "import", "-o", "readonly=on", "-R", "/mnt", archive, "vault"}));
        QVERIFY(argv(archive, {{"altroot", "/nonexistent"}})[0].contains("not an existing directory"));
        QVERIFY(argv(archive, {{"name", "scratch"}})[0].contains("already imported"));

        // Same name as an imported pool, and last used elsewhere: both have to be dealt with explicitly.
        QVERIFY(argv("777", {})[0].contains("Give this one a different name"));
        QVERIFY(argv("777", {{"name", "tank2"}})[0].contains("last used by another system"));
        QCOMPARE(argv("777", {{"name", "tank2"}, {"force", true}}), QStringList({"zpool", "import", "-f", "777", "tank2"}));
        QVERIFY(!makePlan(t, "zpool.import", "importable:777", {{"name", "tank2"}, {"force", true}}, ctx()).warnings.filter("corrupts it").isEmpty());

        QVERIFY(argv("888", {})[0].contains("is UNAVAIL and cannot be imported"));
        // "ONLINE (DESTROYED)" is how zpool reports a destroyed pool; it needs -D.
        const QStringList destroyed = argv("999", {});
        QVERIFY2(destroyed.contains("BLOCKED") || destroyed == QStringList({"zpool", "import", "-D", "999"}), qPrintable(destroyed.join(' ')));
        QCOMPARE(destroyed, QStringList({"zpool", "import", "-D", "999"}));
    }

    void poolCreate()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        Action create;
        for (const Action &a : actionsFor(t, "overview:"))
            if (a.op == "zpool.create")
                create = a;
        QVERIFY(create.enabled);
        const QStringList candidates = create.params[2].choices;
        // Only whole, idle providers: not disks with a partition table, not pool or mirror members, not mounted or swap.
        QStringList names;
        for (const QString &c : candidates)
            names << c.section(" — ", 0, 0);
        names.sort();
        QCOMPARE(names, QStringList({"ada1p1", "ada1p2", "ada4", "da0s1"}));
        auto pick = [&](const QStringList &wanted) {
            QJsonArray a;
            for (const QString &w : wanted)
                for (const QString &c : candidates)
                    if (c.section(" — ", 0, 0) == w)
                        a.append(c);
            return a;
        };
        auto plan = [&](QJsonObject params) {
            if (!params.contains("name")) params["name"] = "newpool";
            if (!params.contains("layout")) params["layout"] = "mirror";
            return makePlan(t, "zpool.create", "meta:discovery", params, ctx());
        };

        // A mirror of a blank disk and a used, smaller partition: allowed, forced, and said so.
        Plan p = plan({{"devices", pick({"ada4", "da0s1"})}});
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("newpool"));
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "create", "-f", "-o", "ashift=12", "newpool", "mirror", "/dev/ada4", "/dev/da0s1"}));
        QVERIFY(!p.warnings.filter("differ in size").isEmpty());
        QCOMPARE(p.affected, QStringList({"ada4", "da0s1"}));
        QVERIFY(p.fingerprints.contains("disk:da0") && p.locks.contains("disk:ada4") && p.locks.contains("disk:da0"));
        // The devices are pinned: a different stick in the slot invalidates the reviewed plan.
        RawInputs swapped = in;
        swapped.geomXml.replace("USB123", "USB999");
        QVERIFY(!validatePlan(p, buildTopology(swapped), ctx()).isEmpty());
        QVERIFY(validatePlan(p, t, ctx()).isEmpty());

        // A single blank disk: no force needed, but no redundancy either.
        p = plan({{"layout", "single device or stripe (no redundancy)"}, {"devices", pick({"ada4"})}, {"mountpoint", "/data"}});
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "create", "-o", "ashift=12", "-m", "/data", "newpool", "/dev/ada4"}));
        QVERIFY(!p.warnings.filter("no redundancy").isEmpty());
        // A pool that should not come back by itself is kept out of the system's pool cache.
        p = plan({{"layout", "single device or stripe (no redundancy)"}, {"devices", pick({"ada4"})}, {"remember", false}});
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "create", "-o", "ashift=12", "-o", "cachefile=none", "newpool", "/dev/ada4"}));
        QVERIFY(!p.changes.filter("has to be imported by hand").isEmpty());
        p = plan({{"layout", "single device or stripe (no redundancy)"}, {"devices", pick({"ada4"})}, {"ashift", "automatic"}});
        QCOMPARE(p.steps[0].argv, QStringList({"zpool", "create", "newpool", "/dev/ada4"}));
        QVERIFY(!p.warnings.filter("cannot be changed after the pool is created").isEmpty());

        // Two halves of a mirror on one physical disk protect against nothing.
        p = plan({{"devices", pick({"ada1p1", "ada1p2"})}});
        QVERIFY(p.executable() && !p.warnings.filter("on the physical disk ada1").isEmpty());

        p = plan({{"layout", "striped mirrors (pairs)"}, {"devices", pick({"ada4", "da0s1", "ada1p1", "ada1p2"})}});
        QCOMPARE(p.steps[0].argv.mid(5), QStringList({"newpool", "mirror", "/dev/ada4", "/dev/da0s1", "mirror", "/dev/ada1p1", "/dev/ada1p2"}));
        p = plan({{"layout", "raidz2"}, {"devices", pick({"ada4", "da0s1", "ada1p1", "ada1p2"})}});
        QCOMPARE(p.steps[0].argv.mid(5), QStringList({"newpool", "raidz2", "/dev/ada4", "/dev/da0s1", "/dev/ada1p1", "/dev/ada1p2"}));

        auto why = [&](const QJsonObject &params) {
            const Plan q = plan(params);
            return q.steps.isEmpty() ? q.blockers.join(' ') : QString("<executable>");
        };
        QVERIFY(why({{"layout", "raidz1"}, {"devices", pick({"ada4", "da0s1"})}}).contains("needs at least 3 devices; 2 selected"));
        QVERIFY(why({{"layout", "striped mirrors (pairs)"}, {"devices", pick({"ada4", "da0s1", "ada1p1"})}}).contains("at least 4"));
        QVERIFY(why({{"devices", pick({"ada4"})}}).contains("needs at least 2"));
        QVERIFY(why({{"devices", QJsonArray{"ada4 — x", "ada4 — y"}}}).contains("listed twice"));
        QVERIFY(why({{"devices", QJsonArray{"ada4", "ada0p3"}}}).contains("ZFS pool 'tank'"));      // already a pool member
        QVERIFY(why({{"devices", QJsonArray{"ada4", "ada0"}}}).contains("not a device a pool can be created on"));  // has a partition table
        QVERIFY(why({{"devices", QJsonArray{"ada4", "nope"}}}).contains("not a device"));
        QVERIFY(why({{"devices", pick({"ada4", "da0s1"})}, {"name", "tank"}}).contains("already imported"));
        QVERIFY(why({{"devices", pick({"ada4", "da0s1"})}, {"name", "mirror"}}).contains("reserved"));
        QVERIFY(why({{"devices", pick({"ada4", "da0s1"})}, {"layout", "raid5"}}).contains("Choose a layout"));
        QVERIFY(why({{"devices", pick({"ada4", "da0s1"})}, {"mountpoint", "relative"}}).contains("absolute path"));
        QVERIFY(why({{"devices", pick({"ada4", "da0s1"})}, {"ashift", "99"}}).contains("sector size"));

        // From a device, the builder opens with that device already ticked.
        for (const Action &a : actionsFor(t, "disk:ada4"))
            if (a.op == "zpool.create")
                QCOMPARE(a.params[2].def.toArray(), pick({"ada4"}));
        for (const Action &a : actionsFor(t, "partition:ada0p3"))
            QVERIFY(a.op != "zpool.create");
    }

    void growTuneAndRelabel()
    {
        auto plan = [&](const QString &fs, const QString &op, const QJsonObject &params, bool mounted = false) {
            RawInputs in = inputs();
            in.fstyp.insert("ada1p2", fs);
            if (mounted)
                in.mounts.push_back({"/dev/ada1p2", "/mnt", fs, {"rw"}, 1, 1, 0});
            return makePlan(buildTopology(in), op, "partition:ada1p2", params, ctx());
        };
        auto argv = [&](const Plan &p) { return p.steps.isEmpty() ? QStringList{"BLOCKED: " + p.blockers.join(' ')} : p.steps[0].argv; };

        // Growing UFS works on a mounted filesystem; everything else here needs it unmounted.
        QCOMPARE(argv(plan("ufs", "ufs.grow", {})), QStringList({"growfs", "-y", "/dev/ada1p2"}));
        QCOMPARE(argv(plan("ufs", "ufs.grow", {}, true)), QStringList({"growfs", "-y", "/dev/ada1p2"}));
        QVERIFY(argv(plan("ext2fs", "ufs.grow", {}))[0].contains("no UFS filesystem"));

        QCOMPARE(argv(plan("ufs", "ufs.tune", {{"journal", "enable"}, {"trim", "disable"}})),
                 QStringList({"tunefs", "-j", "enable", "-t", "disable", "/dev/ada1p2"}));
        QCOMPARE(argv(plan("ufs", "ufs.tune", {{"softupdates", "disable"}, {"journal", "disable"}})),
                 QStringList({"tunefs", "-n", "disable", "-j", "disable", "/dev/ada1p2"}));
        QVERIFY(argv(plan("ufs", "ufs.tune", {}))[0].contains("Nothing would change"));
        QVERIFY(argv(plan("ufs", "ufs.tune", {{"softupdates", "disable"}}))[0].contains("Journaling depends on soft updates"));
        QVERIFY(argv(plan("ufs", "ufs.tune", {{"trim", "maybe"}}))[0].contains("Choose leave, enable or disable"));
        QVERIFY(argv(plan("ufs", "ufs.tune", {{"trim", "enable"}}, true))[0].contains("Unmount /mnt first"));

        // Each filesystem has its own relabelling tool and its own argument order.
        QCOMPARE(argv(plan("ufs", "fs.label", {{"label", "data"}})), QStringList({"tunefs", "-L", "data", "/dev/ada1p2"}));
        QCOMPARE(argv(plan("ext2fs", "fs.label", {{"label", "data"}})), QStringList({"e2label", "/dev/ada1p2", "data"}));
        QCOMPARE(argv(plan("ntfs", "fs.label", {{"label", "data"}})), QStringList({"ntfslabel", "/dev/ada1p2", "data"}));
        QCOMPARE(argv(plan("exfat", "fs.label", {{"label", "data"}})), QStringList({"exfatlabel", "/dev/ada1p2", "data"}));
        QVERIFY(argv(plan("msdosfs", "fs.label", {{"label", "DATA"}}))[0].contains("no filesystem on this device whose label"));
        QVERIFY(argv(plan("ufs", "fs.label", {{"label", "has space"}}))[0].contains("UFS labels here may contain"));
        QVERIFY(argv(plan("ufs", "fs.label", {{"label", ""}}))[0].contains("BLOCKED"));
        QVERIFY(argv(plan("ufs", "fs.label", {{"label", "data"}}, true))[0].contains("Unmount /mnt first"));

        // A filesystem that fstab finds by its label cannot be relabelled from under it.
        RawInputs in = inputs();
        in.geomXml.replace("msdosfs/STICK", "ufs/STICK");
        Topology t = buildTopology(in);
        QCOMPARE(contentOf(t, "partition:da0s1"), QString("ufs"));
        Action relabel;
        for (const Action &a : actionsFor(t, "partition:da0s1"))
            if (a.op == "fs.label")
                relabel = a;
        QCOMPARE(relabel.params[0].def.toString(), QString("STICK"));  // offered pre-filled with the current label
        Plan p = makePlan(t, "fs.label", "partition:da0s1", {{"label", "archive"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QVERIFY(!p.changes.filter("/dev/ufs/STICK no longer exists").isEmpty());
        QVERIFY(makePlan(t, "fs.label", "partition:da0s1", {{"label", "STICK"}}, ctx()).blockers.join(' ').contains("already the label"));
        in.fstab += "/dev/ufs/STICK\t/media/stick\tufs\trw\t2\t2\n";
        t = buildTopology(in);
        QVERIFY(makePlan(t, "fs.label", "partition:da0s1", {{"label", "archive"}}, ctx()).blockers.join(' ').contains("/etc/fstab refers to this filesystem as /dev/ufs/STICK"));

        QStringList ops;
        for (const Action &a : actionsFor(buildTopology(inputs()), "partition:da0s1"))  // FAT
            ops << a.op;
        QVERIFY(!ops.contains("fs.label") && !ops.contains("ufs.grow") && ops.contains("fs.check"));
    }

    void acceptedExitCodes()
    {
        QTemporaryDir dir;
        Journal journal(dir.filePath("audit.jsonl"));
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        auto run = [&](int exitCode) {
            Plan p;
            p.title = "t";
            p.steps = {{"Repair", {"sh", "-c", QStringLiteral("exit %1").arg(exitCode)}, false, {}, {}, {}, {1, 2}}, {"Next", {"echo", "next"}, true}};
            QString err;
            const QString id = jobs.submit(p, "u", 1, &err);
            [&] { QTRY_VERIFY(jobs.job(id)->done()); }();
            return *jobs.job(id);
        };
        Job j = run(1);
        QCOMPARE(j.state, QString("succeeded"));
        QCOMPARE(j.steps[0].exitCode, 1);  // recorded as it happened
        QVERIFY(j.steps[1].ran);
        j = run(4);
        QCOMPARE(j.state, QString("failed"));
        QVERIFY(!j.steps[1].ran);
    }

    void swapOnAndOff()
    {
        const Topology t = buildTopology(inputs());
        Plan p = makePlan(t, "swap.on", "partition:ada1p2", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);  // whatever is there gets overwritten
        QCOMPARE(p.confirmToken, QString("ada1"));
        QCOMPARE(p.steps.size(), 2);
        QCOMPARE(p.steps[0].argv, QStringList({"swapon", "/dev/ada1p2"}));
        QCOMPARE(p.steps[1].edit["line"].toString(), QString("/dev/ada1p2\tnone\tswap\tsw\t0\t0"));
        QCOMPARE(makePlan(t, "swap.on", "partition:ada1p2", {{"fstab", false}}, ctx()).steps.size(), 1);
        QVERIFY(!makePlan(t, "swap.on", "partition:ada1p1", {}, ctx()).warnings.filter("freebsd-swap").isEmpty());
        QVERIFY(makePlan(t, "swap.on", "partition:ada0p2", {}, ctx()).blockers.join(' ').contains("already in use as swap"));
        QVERIFY(makePlan(t, "swap.on", "partition:ada0p3", {}, ctx()).blockers.join(' ').contains("ZFS pool"));

        p = makePlan(t, "swap.off", "partition:ada0p2", {}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Caution);
        QCOMPARE(p.steps[0].argv, QStringList({"swapoff", "/dev/ada0p2"}));
        QVERIFY(!p.warnings.filter("only swap device").isEmpty());
        QVERIFY(!makePlan(t, "swap.off", "partition:ada1p2", {}, ctx()).executable());

        QStringList on, off;
        for (const Action &a : actionsFor(t, "partition:ada0p2")) on << a.op;
        for (const Action &a : actionsFor(t, "partition:ada1p2")) off << a.op;
        QVERIFY(on.contains("swap.off") && !on.contains("swap.on"));
        QVERIFY(off.contains("swap.on") && !off.contains("swap.off"));
    }

    void partitionTableBackupAndRestore()
    {
        const RawInputs in = inputs();
        const Topology t = buildTopology(in);
        const QString newest = "20261201-101500-abcdef12-gpart-backup-da0.txt";

        Plan p = makePlan(t, "gpart.backup", "disk:da0", {}, ctx());
        QVERIFY(p.executable());
        QCOMPARE(p.danger, Danger::Routine);
        QVERIFY(p.confirmToken.isEmpty());
        QCOMPARE(p.steps[0].capture, QString("gpart-backup-da0"));
        QVERIFY(!makePlan(t, "gpart.backup", "disk:ada4", {}, ctx()).executable());

        // Only tables saved from a device of this name are offered, newest first.
        Action restore;
        for (const Action &a : actionsFor(t, "disk:da0"))
            if (a.op == "gpart.restore")
                restore = a;
        QVERIFY(restore.enabled);
        QCOMPARE(restore.params[0].choices.size(), 4);
        QCOMPARE(restore.params[0].choices.first(), newest);
        for (const Action &a : actionsFor(t, "disk:ada4"))
            QVERIFY(a.op != "gpart.restore");

        p = makePlan(t, "gpart.restore", "disk:da0", {{"backup", newest}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.danger, Danger::Destructive);
        QCOMPARE(p.confirmToken, QString("B123"));
        QCOMPARE(p.affected, QStringList{"da0s1"});
        QCOMPARE(p.steps.size(), 2);  // the current table is saved before it is replaced
        QCOMPARE(p.steps[0].capture, QString("gpart-backup-da0"));
        QCOMPARE(p.steps[1].argv, QStringList({"gpart", "restore", "-F", "-l", "da0"}));
        QCOMPARE(p.steps[1].stdinBackup, newest);
        QVERIFY(!p.steps[1].cancelSafe);
        QVERIFY(p.preview.contains("1 fat32 63 60125121"));
        QCOMPARE(Plan::fromJson(p.toJson()).steps[1].stdinBackup, newest);
        QVERIFY(validatePlan(p, t, ctx()).isEmpty());

        // The file changing between review and execution invalidates the plan.
        RawInputs edited = in;
        edited.backups[0].second = "MBR 4\n1 fat32 63 2048 \n";
        QVERIFY(validatePlan(p, buildTopology(edited), ctx()).contains("different from the one that was reviewed"));

        auto blocked = [&](const QString &node, const QString &file) {
            const Plan q = makePlan(t, "gpart.restore", node, {{"backup", file}}, ctx());
            return q.steps.isEmpty() ? q.blockers.join(' ') : QString();
        };
        QVERIFY(blocked("disk:da0", "20261001-080000-0000aaaa-gpart-backup-da0.txt").contains("larger device"));
        QVERIFY(blocked("disk:da0", "20260901-080000-0000bbbb-gpart-backup-da0.txt").contains("not a valid gpart backup"));
        QVERIFY(blocked("disk:da0", "20261201-101500-abcdef12-gpart-backup-ada2.txt").contains("no saved partition table"));
        QVERIFY(blocked("disk:da0", "../../etc/passwd").contains("no saved partition table"));
        QVERIFY(blocked("disk:da0", "").contains("no saved partition table"));
        QVERIFY(!t.contains("backup:notes-gpart-backup-da0.txt"));  // not written by stormd: ignored
    }

    void restoreReadsOnlyFromTheBackupDirectory()
    {
        QTemporaryDir dir;
        Journal journal(dir.filePath("audit.jsonl"));
        QVERIFY(QDir().mkpath(journal.backupDir()));
        {
            QFile f(journal.backupDir() + "/saved.txt");
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("GPT 128\n1 efi 40 1024 \n");
        }
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        auto run = [&](const QString &file) {
            Plan p;
            p.title = "t";
            p.steps = {{"Write the saved table", {"cat"}, false, {}, {}, file}};
            QString err;
            const QString id = jobs.submit(p, "u", 1, &err);
            [&] { QTRY_VERIFY(jobs.job(id)->done()); }();
            return *jobs.job(id);
        };
        const Job ok = run("saved.txt");
        QCOMPARE(ok.state, QString("succeeded"));
        QCOMPARE(ok.steps[0].out, QString("GPT 128\n1 efi 40 1024 \n"));  // the command received the file on stdin
        for (const char *bad : {"../audit.jsonl", "/etc/passwd", "missing.txt", ".", ".hidden"}) {
            const Job j = run(bad);
            QVERIFY2(j.state == "failed" && !j.steps[0].ran, bad);
        }
    }

    // ---- /etc/fstab ----

    void fstabIsPreservedByteForByte()
    {
        const QString text = inputs().fstab;
        Fstab f = Fstab::parse(text);
        QCOMPARE(f.text(), text);
        QCOMPARE(Fstab::parse("a b c").text(), QString("a b c"));  // no final newline stays that way
        QCOMPARE(Fstab::parse("").text(), QString(""));
        int entries = 0;
        for (const Fstab::Line &l : f.lines())
            entries += l.isEntry;
        QCOMPARE(entries, 4);
        QCOMPARE(f.lines()[2].entry.device, QString("/dev/ada0p2"));
        QVERIFY(f.lines()[2].entry.isSwap());

        // Adding touches nothing else; removing the same line restores the original exactly.
        FstabEntry e{"/dev/gpt/data", "/mnt/my disk", "ufs", "rw,noatime", 2, 2};
        QString err;
        QVERIFY(f.add(e, &err));
        const QString line = "/dev/gpt/data\t/mnt/my\\040disk\tufs\trw,noatime\t2\t2";
        QCOMPARE(f.text(), text + line + "\n");
        QCOMPARE(Fstab::parse(line).lines()[0].entry.mountpoint, QString("/mnt/my disk"));
        QVERIFY(!f.add(e, &err));
        QVERIFY(err.contains("already has an entry"));
        QVERIFY(f.removeLine(line, &err));
        QCOMPARE(f.text(), text);
        QVERIFY(!f.removeLine(line, &err));
        QVERIFY(!f.removeLine("/dev/ada0p2 none swap sw 0 0", &err));  // spacing differs from the file: not the same line
    }

    void fstabEntriesJoinTheTopology()
    {
        const Topology t = buildTopology(inputs());
        QCOMPARE(fstabOf(t, "partition:ada0p1"), QStringList{"fstab:/boot/efi"});  // through its GPT label
        QCOMPARE(t.below("fstab:swap on /dev/ada0p2"), QStringList{"partition:ada0p2"});
        QVERIFY(t.node("fstab:/data")->attrs["missing"].toBool());
        QVERIFY(!t.node("fstab:/var/run/user")->attrs["missing"].toBool());  // tmpfs has no device to miss
        QVERIFY(t.node("mount:/boot/efi")->str("persistent").startsWith("yes"));
        bool warned = false;
        for (const Warning &w : topologyWarnings(t))
            warned = warned || (w.text.contains("refers to /dev/ada9p1") && w.text.contains("single-user"));
        QVERIFY(warned);
        // Destroying a disk that fstab still points at says so.
        QVERIFY(!makePlan(t, "gpart.destroy", "disk:ada0", {}, ctx()).warnings.filter("/etc/fstab still lists").isEmpty());
    }

    void fstabPlans()
    {
        const Topology t = buildTopology(inputs());
        Plan p = makePlan(t, "fstab.add", "partition:da0s1", {{"mountpoint", "/media/stick"}, {"options", "rw"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        const QString line = "/dev/msdosfs/STICK\t/media/stick\tmsdosfs\trw\t2\t2";  // the label, not da0s1
        QCOMPARE(p.steps.size(), 1);
        QVERIFY(p.steps[0].argv.isEmpty());
        QCOMPARE(p.steps[0].edit, (QJsonObject{{"action", "add"}, {"line", line}}));
        QCOMPARE(p.preview, "/etc/fstab\n+ " + line);
        QVERIFY(p.locks.contains("file:/etc/fstab"));
        QVERIFY(!p.warnings.filter("USB device").isEmpty());
        QVERIFY(validatePlan(p, t, ctx()).isEmpty());
        QCOMPARE(Plan::fromJson(p.toJson()).steps[0].edit, p.steps[0].edit);
        QCOMPARE(Plan::fromJson(p.toJson()).preview, p.preview);

        p = makePlan(t, "fstab.add", "partition:da0s1", {{"mountpoint", "/media/stick"}, {"options", "rw,noauto"}}, ctx());
        QVERIFY(p.executable() && p.warnings.filter("USB device").isEmpty());
        for (const char *bad : {"rw;reboot", "rw noauto", "", "rw,,ro", "rw\t0\t0\n/dev/x"})
            QVERIFY2(!makePlan(t, "fstab.add", "partition:da0s1", {{"mountpoint", "/media/stick"}, {"options", bad}}, ctx()).executable(), bad);
        for (const char *bad : {"", "relative", "/nonexistent", "/mnt #x", "/boot/efi"})
            QVERIFY2(!makePlan(t, "fstab.add", "partition:da0s1", {{"mountpoint", bad}}, ctx()).executable(), bad);

        // No label: the raw name is used, with a warning.
        p = makePlan(t, "fstab.add", "partition:ada1p1", {{"mountpoint", "/mnt"}}, ctx());
        QVERIFY(p.executable());
        QVERIFY(p.steps[0].edit["line"].toString().startsWith("/dev/ada1p1\t/mnt\tmsdosfs\trw\t"));
        QVERIFY(!p.warnings.filter("raw device name").isEmpty());

        p = makePlan(t, "fstab.add", "partition:ada1p2", {}, ctx());
        QCOMPARE(p.steps[0].edit["line"].toString(), QString("/dev/ada1p2\tnone\tswap\tsw\t0\t0"));

        QVERIFY(makePlan(t, "fstab.add", "partition:ada0p1", {{"mountpoint", "/mnt"}}, ctx()).blockers.join(' ').contains("Already listed"));
        QVERIFY(!makePlan(t, "fstab.add", "partition:ada0p3", {{"mountpoint", "/mnt"}}, ctx()).executable());

        p = makePlan(t, "fstab.remove", "fstab:/data", {}, ctx());
        QVERIFY(p.executable());
        QCOMPARE(p.steps[0].edit, (QJsonObject{{"action", "remove"}, {"line", "/dev/ada9p1 /data ufs rw 2 2"}}));
        QCOMPARE(p.danger, Danger::Caution);
        QVERIFY(!makePlan(t, "fstab.remove", "fstab:/boot/efi", {}, ctx()).warnings.filter("running system").isEmpty());
        RawInputs root = inputs();
        root.fstab += "/dev/ada0p9\t/\tufs\trw\t1\t1\n";
        QVERIFY(!makePlan(buildTopology(root), "fstab.remove", "fstab:/", {}, ctx()).executable());

        auto ops = [&](const QString &node) {
            QStringList l;
            for (const Action &a : actionsFor(t, node))
                l << a.op + (a.enabled ? "" : "!");
            return l;
        };
        QVERIFY(ops("partition:ada0p1").contains("fstab.remove"));
        QVERIFY(ops("partition:da0s1").contains("fstab.add"));
        QVERIFY(ops("partition:ada1p2").contains("fstab.add"));
        QVERIFY(ops("partition:ada0p3").contains("fstab.add!"));
        QVERIFY(!ops("disk:ada0").contains("fstab.add") && !ops("disk:ada0").contains("fstab.add!"));
        QCOMPARE(ops("fstab:/data"), (QStringList{"fstab.change", "fstab.remove"}));

        // Changing an entry rewrites that one line in place; device, type, dump and pass are kept.
        p = makePlan(t, "fstab.change", "fstab:/data", {{"mountpoint", "/mnt"}, {"options", "rw,noatime"}}, ctx());
        QVERIFY2(p.executable(), qPrintable(p.blockers.join(' ')));
        QCOMPARE(p.steps[0].edit, (QJsonObject{{"action", "replace"}, {"line", "/dev/ada9p1 /data ufs rw 2 2"},
                                               {"newLine", "/dev/ada9p1\t/mnt\tufs\trw,noatime\t2\t2"}}));
        QVERIFY(p.preview.contains("- /dev/ada9p1 /data ufs rw 2 2") && p.preview.contains("+ /dev/ada9p1\t/mnt"));
        QVERIFY(p.locks.contains("file:/etc/fstab"));
        QVERIFY(validatePlan(p, t, ctx()).isEmpty());
        QVERIFY(makePlan(t, "fstab.change", "fstab:/data", {}, ctx()).blockers.join(' ').contains("Nothing would change"));
        QVERIFY(makePlan(t, "fstab.change", "fstab:/data", {{"mountpoint", "/boot/efi"}}, ctx()).blockers.join(' ').contains("already has an entry"));
        QVERIFY(!makePlan(t, "fstab.change", "fstab:/data", {{"mountpoint", "relative"}}, ctx()).executable());
        QVERIFY(!makePlan(t, "fstab.change", "fstab:/data", {{"options", "rw noatime"}}, ctx()).executable());
        QVERIFY(!makePlan(t, "fstab.change", "fstab:/data", {{"options", "rw\n/dev/x"}}, ctx()).executable());
        QVERIFY(!makePlan(buildTopology(root), "fstab.change", "fstab:/", {{"mountpoint", "/mnt"}}, ctx()).executable());
        QVERIFY(makePlan(buildTopology(root), "fstab.change", "fstab:/", {{"options", "rw,noatime"}}, ctx()).executable());
    }

    void commandsCanWriteAndReadSavedFilesThemselves()
    {
        QTemporaryDir dir;
        const QString source = dir.filePath("source.bin");
        {
            QFile f(source);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(QByteArray("\x00\xff\x80 binary \x01", 12));
        }
        Journal journal(dir.filePath("audit.jsonl"));
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        auto run = [&](const Step &step) {
            Plan p;
            p.title = "t";
            p.steps = {step};
            QString err;
            const QString id = jobs.submit(p, "u", 1, &err);
            [&] { QTRY_VERIFY(jobs.job(id)->done()); }();
            return *jobs.job(id);
        };
        // The marker becomes a new file in the backup directory, private to the daemon's user.
        const Job saved = run({"Save", {"cp", source, kSaveMarker}, true, "geli-backup-md9.eli"});
        QCOMPARE(saved.state, QString("succeeded"));
        const QFileInfo file(saved.steps[0].savedTo);
        QCOMPARE(file.absolutePath(), journal.backupDir());
        QVERIFY2(QRegularExpression("^\\d{8}-\\d{6}-[0-9a-f]{8}-geli-backup-md9\\.eli$").match(file.fileName()).hasMatch(), qPrintable(file.fileName()));
        QCOMPARE(file.size(), qint64(12));
        QCOMPARE(QFile(file.filePath()).permissions() & (QFile::ReadGroup | QFile::ReadOther | QFile::WriteGroup | QFile::WriteOther), QFile::Permissions());
        QCOMPARE(saved.steps[0].argv, QStringList({"cp", source, file.filePath()}));  // the record shows what really ran
        // The other marker becomes the path of a saved file named by the plan, and only by its bare name.
        QCOMPARE(run({"Compare", {"cmp", source, kSavedMarker}, true, {}, {}, file.fileName()}).state, QString("succeeded"));
        QCOMPARE(run({"Compare", {"cmp", source, kSavedMarker}, true, {}, {}, "../source.bin"}).state, QString("failed"));
        QCOMPARE(run({"Compare", {"cmp", source, kSavedMarker}, true, {}, {}, "no-such-file.eli"}).state, QString("failed"));
        QCOMPARE(run({"Compare", {"cmp", source, kSavedMarker}, true}).state, QString("failed"));
        // A step that does not name its file, or a command that writes nothing, is a failure and leaves nothing behind.
        QCOMPARE(run({"Save", {"cp", source, kSaveMarker}, true}).state, QString("failed"));
        const int before = QDir(journal.backupDir()).entryList(QDir::Files).size();
        QCOMPARE(run({"Save", {"true", kSaveMarker}, true, "geli-backup-md9.eli"}).state, QString("failed"));
        QCOMPARE(run({"Save", {"cp", dir.filePath("missing"), kSaveMarker}, true, "geli-backup-md9.eli"}).state, QString("failed"));
        QCOMPARE(QDir(journal.backupDir()).entryList(QDir::Files).size(), before);
    }

    void runningJobsReportTheirStepAndOutput()
    {
        QTemporaryDir dir;
        Journal journal(dir.filePath("audit.jsonl"));
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        // What a client would have seen at each announcement.
        QStringList seen;
        QString id;
        connect(&jobs, &JobManager::changed, this, [&] {
            if (const Job *j = jobs.job(id)) {
                const QJsonObject o = j->toJson();
                const QJsonObject second = o["steps"].toArray()[1].toObject();
                seen << o["state"].toString() + '/' + (second["started"].toString().isEmpty() ? "-" : second["finished"].toString().isEmpty() ? "running" : "done")
                            + '/' + second["stdout"].toString().simplified();
            }
        });
        Plan p;
        p.title = "t";
        p.steps = {{"First", {"true"}, true}, {"Second", {"sh", "-c", "echo one; sleep 2; echo two"}, true}};
        QString err;
        id = jobs.submit(p, "u", 1, &err);
        QTRY_VERIFY_WITH_TIMEOUT(jobs.job(id)->done(), 10000);
        QCOMPARE(jobs.job(id)->state, QString("succeeded"));
        QVERIFY2(seen.contains("running/running/"), qPrintable(seen.join(" | ")));     // the step was announced as it started
        QVERIFY2(seen.contains("running/running/one"), qPrintable(seen.join(" | ")));  // and its output while it ran
        QCOMPARE(seen.last(), QString("succeeded/done/one two"));
    }

    void fstabEditsAreAppliedByTheDaemonWithABackup()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath("fstab");
        const QByteArray original = inputs().fstab.toUtf8();
        {
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(original);
            f.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther);
        }
        auto read = [&] {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<unreadable>");
        };
        Journal journal(dir.filePath("audit.jsonl"));
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        jobs.setFstabPath(path);
        auto run = [&](const QString &action, const QString &line) {
            Plan p;
            p.title = "t";
            p.steps = {{"Edit fstab", {}, true, {}, QJsonObject{{"action", action}, {"line", line}}}};
            QString err;
            const QString id = jobs.submit(p, "u", 1, &err);
            [&] { QTRY_VERIFY(jobs.job(id)->done()); }();
            return *jobs.job(id);
        };
        const QString line = "/dev/msdosfs/STICK\t/media/stick\tmsdosfs\trw,noauto\t2\t2";

        Job added = run("add", line);
        QCOMPARE(added.state, QString("succeeded"));
        QCOMPARE(read(), original + line.toUtf8() + "\n");
        QFile backup(added.steps[0].savedTo);
        QVERIFY(backup.open(QIODevice::ReadOnly));
        QCOMPARE(backup.readAll(), original);
        QVERIFY(QFile(path).permissions() & QFile::ReadOther);  // still world-readable, as before

        // A second identical add, a malformed line and an unknown action change nothing.
        const QByteArray withEntry = read();
        for (const auto &bad : {qMakePair(QString("add"), line), qMakePair(QString("add"), QString("garbage")),
                                qMakePair(QString("add"), line + "\n/dev/evil\t/x\tufs\trw\t0\t0"),
                                qMakePair(QString("truncate"), QString())}) {
            const Job j = run(bad.first, bad.second);
            QCOMPARE(j.state, QString("failed"));
            QVERIFY2(j.error.contains("was not changed"), qPrintable(j.error));
            QCOMPARE(read(), withEntry);
        }

        // Replace: the line changes where it stands, and nothing else does.
        auto replace = [&](const QString &from, const QString &to) {
            Plan p;
            p.title = "t";
            p.steps = {{"Edit fstab", {}, true, {}, QJsonObject{{"action", "replace"}, {"line", from}, {"newLine", to}}}};
            QString err;
            const QString id = jobs.submit(p, "u", 1, &err);
            [&] { QTRY_VERIFY(jobs.job(id)->done()); }();
            return *jobs.job(id);
        };
        const QString changed = "/dev/msdosfs/STICK\t/media/other\tmsdosfs\tro,noauto\t2\t2";
        QCOMPARE(replace(line, "garbage").state, QString("failed"));
        QCOMPARE(replace(line, changed + "\n/dev/evil\t/x\tufs\trw\t0\t0").state, QString("failed"));
        QCOMPARE(replace(line, "/dev/msdosfs/STICK\t/boot/efi\tmsdosfs\trw\t2\t2").state, QString("failed"));  // taken
        QCOMPARE(read(), withEntry);
        const Job rep = replace(line, changed);
        QCOMPARE(rep.state, QString("succeeded"));
        QCOMPARE(read(), original + changed.toUtf8() + "\n");
        QVERIFY(!rep.steps[0].savedTo.isEmpty());
        QCOMPARE(replace(line, changed).state, QString("failed"));  // the old line is gone
        QCOMPARE(replace(changed, line).state, QString("succeeded"));
        QCOMPARE(read(), withEntry);

        QCOMPARE(run("remove", line).state, QString("succeeded"));
        QCOMPARE(read(), original);
        QCOMPARE(run("remove", line).state, QString("failed"));  // already gone: someone else changed the file
        QCOMPARE(read(), original);
    }

    void backupStepMustReachDiskBeforeAnythingElseRuns()
    {
        QTemporaryDir dir;
        Journal journal(dir.filePath("audit.jsonl"));
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        auto plan = [](const QStringList &backupArgv) {
            Plan p;
            p.title = "t";
            p.steps = {{"Save the table", backupArgv, true, "gpart-backup-da0/../x"}, {"Destroy", {"echo", "destroyed"}, false, {}}};
            return p;
        };
        QString err;
        const QString ok = jobs.submit(plan({"echo", "GPT 128"}), "u", 1, &err);
        QTRY_COMPARE(jobs.job(ok)->state, QString("succeeded"));
        const QString saved = jobs.job(ok)->steps[0].savedTo;
        QVERIFY2(saved.startsWith(dir.filePath("backups/")), qPrintable(saved));
        QVERIFY(!saved.mid(dir.filePath("backups/").size()).contains('/'));  // the label cannot escape the directory
        QFile f(saved);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("GPT 128\n"));
        QVERIFY(!(f.permissions() & (QFile::ReadGroup | QFile::ReadOther)));

        // No backup output: the destructive step never starts.
        const QString bad = jobs.submit(plan({"true"}), "u", 1, &err);
        QTRY_COMPARE(jobs.job(bad)->state, QString("failed"));
        QVERIFY(jobs.job(bad)->error.contains("Nothing has been changed"));
        QVERIFY(!jobs.job(bad)->steps[1].ran);
    }

    // ---- Socket service ----

    void serviceProtocolAndRequestLimits()
    {
        ServiceFixture f;
        QString err;
        QVERIFY2(f.service.listen(&err), qPrintable(err));
        QLocalSocket socket;
        socket.connectToServer(f.dir.filePath("stormd.sock"));
        QTRY_COMPARE(socket.state(), QLocalSocket::ConnectedState);

        QJsonObject response = QJsonDocument::fromJson(exchange(socket, "{not json}\n")).object();
        QCOMPARE(response["error"].toObject()["code"].toString(), QString("protocol"));
        QCOMPARE(response["error"].toObject()["message"].toString(), QString("request is not a valid JSON object"));
        response = QJsonDocument::fromJson(exchange(socket, "[]\n")).object();
        QCOMPARE(response["error"].toObject()["message"].toString(), QString("request is not a valid JSON object"));

        response = QJsonDocument::fromJson(exchange(socket, helloRequest(1, 2) + '\n')).object();
        QCOMPARE(response["error"].toObject()["code"].toString(), QString("protocol"));
        QVERIFY(response["error"].toObject()["message"].toString().contains("speaks v1"));

        response = QJsonDocument::fromJson(exchange(socket, helloRequest(2) + '\n')).object();
        QCOMPARE(response["id"].toInt(), 2);
        const QJsonObject hello = response["result"].toObject();
        QCOMPARE(hello["protocol"].toInt(), kProtocolVersion);
        QVERIFY(!hello["user"].toString().isEmpty());
        QVERIFY(hello["canMutate"].toBool());  // the peer is the daemon's own user

        const QByteArray fragmented = helloRequest(3) + '\n';
        socket.write(fragmented.left(7));
        QTest::qWait(20);
        socket.write(fragmented.mid(7));
        response = QJsonDocument::fromJson(readLine(socket)).object();
        QCOMPARE(response["id"].toInt(), 3);

        const QByteArray prefix = "{\"v\":1,\"id\":4,\"method\":\"hello\",\"params\":{\"padding\":\"";
        const QByteArray suffix = "\"}}\n";
        const qsizetype padding = kMaxRequestBytes + 1 - prefix.size() - suffix.size();
        const QByteArray exact = prefix + QByteArray(padding, 'x') + suffix;
        QCOMPARE(exact.size(), static_cast<qsizetype>(kMaxRequestBytes + 1));
        response = QJsonDocument::fromJson(exchange(socket, exact)).object();
        QCOMPARE(response["id"].toInt(), 4);
        QVERIFY(response.contains("result"));

        socket.write(QByteArray(kMaxRequestBytes + 1, 'x') + '\n');
        QTRY_VERIFY_WITH_TIMEOUT(socket.state() == QLocalSocket::UnconnectedState, 2000);
    }

    void servicePlansExpireAndAreSingleUse()
    {
        ServiceFixture singleUse;
        singleUse.engine.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(singleUse.engine.ready(), 10000);
        QString err;
        QVERIFY2(singleUse.service.listen(&err), qPrintable(err));
        QLocalSocket socket;
        socket.connectToServer(singleUse.dir.filePath("stormd.sock"));
        QTRY_COMPARE(socket.state(), QLocalSocket::ConnectedState);

        const QJsonObject create{{"op", "test.invalid"}, {"target", "disk:missing"}, {"params", QJsonObject{}}};
        QJsonObject response = QJsonDocument::fromJson(exchange(socket, rpcRequest(1, "plan.create", create) + '\n')).object();
        const QString planId = response["result"].toObject()["plan"].toObject()["id"].toString();
        QVERIFY(!planId.isEmpty());

        response = QJsonDocument::fromJson(exchange(socket, rpcRequest(2, "plan.execute", {{"plan", planId}}) + '\n')).object();
        QCOMPARE(response["error"].toObject()["code"].toString(), QString("blocked"));
        response = QJsonDocument::fromJson(exchange(socket, rpcRequest(3, "plan.execute", {{"plan", planId}}) + '\n')).object();
        QCOMPARE(response["error"].toObject()["code"].toString(), QString("expired"));

        ServiceFixture expired(0);
        expired.engine.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(expired.engine.ready(), 10000);
        QVERIFY2(expired.service.listen(&err), qPrintable(err));
        QLocalSocket expiringSocket;
        expiringSocket.connectToServer(expired.dir.filePath("stormd.sock"));
        QTRY_COMPARE(expiringSocket.state(), QLocalSocket::ConnectedState);
        response = QJsonDocument::fromJson(exchange(expiringSocket, rpcRequest(1, "plan.create", create) + '\n')).object();
        const QString expiringId = response["result"].toObject()["plan"].toObject()["id"].toString();
        QVERIFY(!expiringId.isEmpty());
        QTest::qWait(1100);
        response = QJsonDocument::fromJson(exchange(expiringSocket, rpcRequest(2, "plan.execute", {{"plan", expiringId}}) + '\n')).object();
        QCOMPARE(response["error"].toObject()["code"].toString(), QString("expired"));
    }

    void servicePropertyQueriesAreAsyncAndBounded()
    {
        QSemaphore started, release;
        const auto releaseOnExit = qScopeGuard([&] { release.release(); });
        Engine::PropertyQuery slow = [&](const Topology &, const QString &) {
            started.release();
            release.acquire();
            return Engine::PropertyResult{QJsonArray{QJsonObject{
                {"property", "compression"}, {"value", "lz4"}, {"source", "local"}}}, {}};
        };
        ServiceFixture f(600, slow);
        f.engine.start(false);
        QTRY_VERIFY_WITH_TIMEOUT(f.engine.ready(), 10000);
        QString err;
        QVERIFY2(f.service.listen(&err), qPrintable(err));
        QLocalSocket socket;
        socket.connectToServer(f.dir.filePath("stormd.sock"));
        QTRY_COMPARE(socket.state(), QLocalSocket::ConnectedState);
        const QJsonObject params{{"dataset", "test/slow"}};

        socket.write(rpcRequest(1, "zfs.properties", params) + '\n');
        const bool began = QTest::qWaitFor([&] { return started.tryAcquire(); }, 2000);
        if (!began) {
            qDebug() << "Property query response:" << socket.readAll();
            release.release();
        }
        QVERIFY(began);
        QJsonObject response = QJsonDocument::fromJson(
            exchange(socket, rpcRequest(2, "zfs.properties", params) + '\n')).object();
        QCOMPARE(response["id"].toInt(), 2);
        QCOMPARE(response["error"].toObject()["code"].toString(), QString("busy"));

        response = QJsonDocument::fromJson(exchange(socket, helloRequest(3) + '\n')).object();
        QCOMPARE(response["id"].toInt(), 3);
        QVERIFY(response.contains("result"));
        release.release();
        response = QJsonDocument::fromJson(readLine(socket)).object();
        QCOMPARE(response["id"].toInt(), 1);
        QCOMPARE(response["result"].toObject()["properties"].toArray().size(), 1);

        socket.write(rpcRequest(4, "zfs.properties", params) + '\n');
        const bool restarted = QTest::qWaitFor([&] { return started.tryAcquire(); }, 2000);
        if (!restarted)
            release.release();
        QVERIFY(restarted);
        socket.abort();
        QTest::qWait(50);
        release.release();

        QLocalSocket other;
        other.connectToServer(f.dir.filePath("stormd.sock"));
        QTRY_COMPARE(other.state(), QLocalSocket::ConnectedState);
        response = QJsonDocument::fromJson(exchange(other, helloRequest(5) + '\n')).object();
        QCOMPARE(response["id"].toInt(), 5);
        QVERIFY(response.contains("result"));
    }

    // ---- Job runner ----

    void jobsRunStepsAndJournal()
    {
        QTemporaryDir dir;
        Journal journal(dir.filePath("audit/audit.jsonl"));
        Topology topo;
        QString verdict;
        JobManager jobs([&](std::function<void(const Topology &)> cb) { cb(topo); },
                        [&](const Plan &, const Topology &) { return verdict; }, &journal);
        auto plan = [](const QString &lock, QVector<Step> steps) {
            Plan p;
            p.id = "plan-" + lock;
            p.op = "test";
            p.title = "test " + lock;
            p.locks = QStringList{lock};
            p.steps = std::move(steps);
            return p;
        };
        QSignalSpy finished(&jobs, &JobManager::jobFinished);
        QString err;

        // Arguments are passed verbatim: no shell ever sees them.
        const QString ok = jobs.submit(plan("a", {{"say", {"echo", "hello; $(id) `id` > /dev/null"}, true}, {"again", {"echo", "two"}, true}}), "alice", 1001, &err);
        QVERIFY2(!ok.isEmpty(), qPrintable(err));
        QTRY_COMPARE(jobs.job(ok)->state, QString("succeeded"));
        QCOMPARE(jobs.job(ok)->steps[0].out, QString("hello; $(id) `id` > /dev/null\n"));
        QCOMPARE(jobs.job(ok)->steps[1].exitCode, 0);

        // A failing step stops the job; later steps never run.
        const QString bad = jobs.submit(plan("a", {{"fail", {"false"}, true}, {"never", {"echo", "x"}, true}}), "alice", 1001, &err);
        QTRY_COMPARE(jobs.job(bad)->state, QString("failed"));
        QVERIFY(!jobs.job(bad)->steps[1].ran);

        // Validation failure refuses the job before anything runs.
        verdict = "disk:da0 changed";
        const QString stale = jobs.submit(plan("a", {{"say", {"echo", "x"}, true}}), "alice", 1001, &err);
        QTRY_COMPARE(jobs.job(stale)->state, QString("refused"));
        QVERIFY(!jobs.job(stale)->steps[0].ran);
        verdict.clear();

        QVERIFY(jobs.submit(plan("a", {{"missing", {"no-such-storm-tool"}, true}}), "alice", 1001, &err).size() > 0);
        QTRY_COMPARE(finished.count(), 4);
        QCOMPARE(jobs.toJson().last().toObject()["state"].toString(), QString("failed"));

        QFile f(journal.path());
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QList<QByteArray> lines = f.readAll().trimmed().split('\n');
        QCOMPARE(lines.size(), 8);  // submitted + finished for each of the four jobs

        // The history is the finished jobs only, oldest first, limited to the most recent.
        QCOMPARE(journal.history(100).size(), 4);
        const QJsonArray recent = journal.history(2);
        QCOMPARE(recent.size(), 2);
        QCOMPARE(recent[0].toObject()["state"].toString(), QString("refused"));
        QCOMPARE(recent[1].toObject()["state"].toString(), QString("failed"));
        QCOMPARE(recent[1].toObject()["steps"].toArray()[0].toObject()["argv"].toArray()[0].toString(), QString("no-such-storm-tool"));
        QVERIFY(Journal(dir.filePath("absent.jsonl")).history(10).isEmpty());
        const QJsonObject last = QJsonDocument::fromJson(lines[1]).object();
        QCOMPARE(last["event"].toString(), QString("job.finished"));
        QCOMPARE(last["user"].toString(), QString("alice"));
        QCOMPARE(last["steps"].toArray()[0].toObject()["exitCode"].toInt(), 0);
        QVERIFY(!(f.permissions() & (QFile::ReadGroup | QFile::ReadOther)));
    }

    void conflictingJobsAreSerialisedAndCancellable()
    {
        QTemporaryDir dir;
        Journal journal(dir.filePath("audit.jsonl"));
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &journal);
        auto plan = [](const QStringList &locks, const QStringList &argv, bool cancelSafe = true) {
            Plan p;
            p.id = "p";
            p.title = "t";
            p.locks = locks;
            p.steps = {{"step", argv, cancelSafe}};
            return p;
        };
        QString err;
        const QString slow = jobs.submit(plan({"disk:ada0"}, {"sleep", "30"}), "u", 1, &err);
        const QString waiting = jobs.submit(plan({"dataset:x", "disk:ada0"}, {"echo", "after"}), "u", 1, &err);
        const QString other = jobs.submit(plan({"disk:ada1"}, {"echo", "independent"}), "u", 1, &err);
        QTRY_COMPARE(jobs.job(other)->state, QString("succeeded"));
        QCOMPARE(jobs.job(slow)->state, QString("running"));
        QCOMPARE(jobs.job(waiting)->state, QString("queued"));

        QVERIFY(jobs.cancel(slow, &err));
        QTRY_COMPARE(jobs.job(slow)->state, QString("cancelled"));
        QTRY_COMPARE(jobs.job(waiting)->state, QString("succeeded"));

        // A step marked as unsafe to interrupt is left to finish.
        const QString unsafe = jobs.submit(plan({"disk:ada2"}, {"sleep", "1"}, false), "u", 1, &err);
        QTRY_COMPARE(jobs.job(unsafe)->state, QString("running"));
        QVERIFY(!jobs.cancel(unsafe, &err));
        QVERIFY(err.contains("cannot be interrupted"));
        QTRY_COMPARE_WITH_TIMEOUT(jobs.job(unsafe)->state, QString("cancelled"), 5000);
        QVERIFY(jobs.job(unsafe)->steps[0].ran);
        QCOMPARE(jobs.job(unsafe)->steps[0].exitCode, 0);
    }

    void noJournalNoExecution()
    {
        Journal blocked("/dev/null/audit.jsonl");
        JobManager jobs([](std::function<void(const Topology &)> cb) { cb(Topology()); },
                        [](const Plan &, const Topology &) { return QString(); }, &blocked);
        Plan p;
        p.steps = {{"step", {"echo", "x"}, true}};
        QString err;
        QVERIFY(jobs.submit(p, "u", 1, &err).isEmpty());
        QVERIFY(err.contains("audit journal"));
        QVERIFY(jobs.toJson().isEmpty());
    }
};

QTEST_GUILESS_MAIN(TestCore)
#include "tst_core.moc"
