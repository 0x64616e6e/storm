#include "collect.h"

#include "build.h"
#include "capabilities.h"
#include "runner.h"

#include <QDir>
#include <QFile>
#include <QRegularExpression>

#include <sys/param.h>
#include <sys/module.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <unistd.h>

namespace storm {

static QString readSysctl(const char *name, QStringList &errors)
{
    for (int attempt = 0; attempt < 3; ++attempt) {
        size_t len = 0;
        if (sysctlbyname(name, nullptr, &len, nullptr, 0) != 0)
            break;
        QByteArray buf(static_cast<qsizetype>(len + 65536), '\0');
        len = static_cast<size_t>(buf.size());
        if (sysctlbyname(name, buf.data(), &len, nullptr, 0) == 0)
            return QString::fromUtf8(buf.constData(), static_cast<qsizetype>(strnlen(buf.constData(), len)));
    }
    errors << QStringLiteral("cannot read sysctl %1").arg(QLatin1String(name));
    return {};
}

static QVector<RawMount> readMounts()
{
    static const struct {
        uint64_t bit;
        const char *name;
    } flags[] = {{MNT_NOEXEC, "noexec"}, {MNT_NOSUID, "nosuid"}, {MNT_NOATIME, "noatime"},
                 {MNT_SYNCHRONOUS, "sync"}, {MNT_ASYNC, "async"}, {MNT_SOFTDEP, "soft-updates"},
                 {MNT_SUJ, "journaled"}, {MNT_ACLS, "acls"}, {MNT_NFS4ACLS, "nfsv4acls"},
                 {MNT_UNION, "union"}, {MNT_AUTOMOUNTED, "automounted"}, {MNT_NOSYMFOLLOW, "nosymfollow"}};
    QVector<RawMount> out;
    struct statfs *mnt = nullptr;
    const int n = getmntinfo(&mnt, MNT_NOWAIT);
    for (int i = 0; i < n; ++i) {
        RawMount m;
        m.source = QString::fromLocal8Bit(mnt[i].f_mntfromname);
        m.path = QString::fromLocal8Bit(mnt[i].f_mntonname);
        m.fstype = QString::fromLatin1(mnt[i].f_fstypename);
        m.options << ((mnt[i].f_flags & MNT_RDONLY) ? "ro" : "rw");
        for (const auto &f : flags)
            if (mnt[i].f_flags & f.bit)
                m.options << f.name;
        const qint64 bs = static_cast<qint64>(mnt[i].f_bsize);
        m.total = static_cast<qint64>(mnt[i].f_blocks) * bs;
        m.avail = static_cast<qint64>(mnt[i].f_bavail) * bs;
        m.used = (static_cast<qint64>(mnt[i].f_blocks) - static_cast<qint64>(mnt[i].f_bfree)) * bs;
        out << m;
    }
    return out;
}

static QJsonObject probeHealth(const QString &disk, bool privileged, const QString &nvmeController)
{
    const bool nvme = disk.startsWith("nda") || disk.startsWith("nvd");
    if (!nvme && !disk.startsWith("ada") && !disk.startsWith("da"))
        return unknownHealth("No health interface is known for this device type");
    if (!privileged && access(("/dev/" + disk).toLocal8Bit().constData(), R_OK | W_OK) != 0)
        return unknownHealth("Health data can only be read by the privileged stormd service");
    QJsonObject h = unknownHealth("Install smartmontools (pkg install smartmontools) to read SMART data");
    if (!resolveTool("smartctl").isEmpty()) {
        const RunResult r = runCommand({"smartctl", "-j", "-H", "-A", "/dev/" + disk}, 20000);
        h = r.started ? parseSmartctlJson(r.out) : unknownHealth("smartctl could not be started");
        if (h.value("status").toString() != "unknown")
            return h;
    }
    if (nvme && !resolveTool("nvmecontrol").isEmpty()) {
        if (nvmeController.isEmpty())
            return unknownHealth("NVMe controller could not be determined from CAM discovery data");
        const RunResult r = runCommand({"nvmecontrol", "logpage", "-p", "2", nvmeController}, 10000);
        if (r.ok())
            return parseNvmeHealthLog(QString::fromUtf8(r.out));
        return unknownHealth("nvmecontrol: " + QString::fromUtf8(r.err).simplified());
    }
    return h;
}

void Collector::dropCaches()
{
    fstypCache_.clear();
    healthCache_.clear();
    healthAt_ = {};
    importAt_ = {};
}

RawInputs Collector::collect()
{
    RawInputs in;
    in.privileged = geteuid() == 0;
    in.now = QDateTime::currentSecsSinceEpoch();
    in.fusefsLoaded = modfind("fusefs") >= 0;
    // Which kinds of label the kernel turns into /dev nodes is a set of tunables.
    for (const char *kind : {"gpt", "gptid", "ufs", "ufsid", "msdosfs", "ext2fs", "ntfs", "iso9660", "disk_ident", "swaplinux"}) {
        int on = 0;
        size_t len = sizeof(on);
        if (sysctlbyname(QByteArray("kern.geom.label.") + kind + ".enable", &on, &len, nullptr, 0) == 0)
            in.labelKinds.insert(kind, on != 0);
    }
    in.geomXml = readSysctl("kern.geom.confxml", in.errors);
    in.mounts = readMounts();
    in.capabilities = detectCapabilities();
    {
        QFile f("/etc/fstab");
        if (f.open(QIODevice::ReadOnly))
            in.fstab = QString::fromUtf8(f.readAll());
    }
    if (!backupDir_.isEmpty()) {
        in.geliBackups = QDir(backupDir_).entryList({"*-geli-backup-*.eli"}, QDir::Files, QDir::Name | QDir::Reversed).mid(0, 200);
        const QStringList files = QDir(backupDir_).entryList({"*-gpart-backup-*.txt"}, QDir::Files, QDir::Name | QDir::Reversed);
        for (const QString &name : files.mid(0, 200)) {
            QFile f(backupDir_ + QLatin1Char('/') + name);
            if (f.size() < 256 * 1024 && f.open(QIODevice::ReadOnly))
                in.backups.push_back({name, QString::fromUtf8(f.readAll())});
        }
    }

    // Only talk to ZFS when the module is already loaded: running zpool(8) as
    // root would otherwise load it as a side effect of merely looking.
    if (modfind("zfs") >= 0 && !resolveTool("zpool").isEmpty()) {
        const RunResult list = runCommand({"zpool", "list", "-Hp", "-o",
            "name,size,alloc,free,frag,cap,dedup,health,guid,autotrim,bootfs,autoexpand,autoreplace,failmode,listsnapshots,comment"});
        const RunResult status = runCommand({"zpool", "status", "-j", "-p"});
        const RunResult sets = runCommand({"zfs", "list", "-Hp", "-t", "all", "-o",
            "name,type,used,avail,refer,mountpoint,mounted,origin,compression,compressratio,"
            "encryption,canmount,readonly,guid,creation,userrefs,keystatus,encryptionroot,written"}, 60000);
        in.zpoolList = QString::fromUtf8(list.out);
        in.zpoolStatusJson = status.out;
        in.zfsList = QString::fromUtf8(sets.out);
        // Pools that exist on attached devices but are not imported. Finding them means reading
        // labels off every device, so it needs root and is not repeated on every refresh.
        if (in.privileged) {
            const QDateTime now = QDateTime::currentDateTimeUtc();
            if (!importAt_.isValid() || importAt_.secsTo(now) > 300) {
                importable_ = QString::fromUtf8(runCommand({"zpool", "import"}, 60000).out);
                importableDestroyed_ = QString::fromUtf8(runCommand({"zpool", "import", "-D"}, 60000).out);
                importAt_ = now;
            }
            in.zpoolImport = importable_;
            in.zpoolImportDestroyed = importableDestroyed_;
        }
        for (const RunResult *r : {&list, &status, &sets})
            if (!r->ok())
                in.errors << QStringLiteral("ZFS query failed: %1").arg(
                    r->timedOut ? QStringLiteral("timed out") : QString::fromUtf8(r->err).simplified());
    }

    if (access("/dev/xpt0", R_OK | W_OK) == 0) {
        const RunResult cam = runCommand({"camcontrol", "devlist", "-v"});
        if (cam.ok())
            in.camDevlist = QString::fromUtf8(cam.out);
    }

    const bool refreshHealth = !healthAt_.isValid() || healthAt_.secsTo(QDateTime::currentDateTimeUtc()) > 300;
    if (refreshHealth) {
        healthCache_.clear();
        healthAt_ = QDateTime::currentDateTimeUtc();
    }
    const bool haveFstyp = !resolveTool("fstyp").isEmpty();
    const QHash<QString, QString> nvmeControllers = parseCamNvmeControllers(in.camDevlist);
    for (const GeomClass &c : parseGeomXml(in.geomXml)) {
        for (const GeomGeom &g : c.geoms) {
            for (const GeomProvider &p : g.providers) {
                if (c.name == "DISK") {
                    // CAM publishes how each ATA/SCSI disk discards blocks; readable without privileges.
                    static const QRegularExpression unit(QStringLiteral("^(ada|da)(\\d+)$"));
                    const auto m = unit.match(p.name);
                    if (m.hasMatch()) {
                        char buf[64] = {0};
                        size_t len = sizeof(buf) - 1;
                        const QByteArray oid = QStringLiteral("kern.cam.%1.%2.delete_method").arg(m.captured(1), m.captured(2)).toLatin1();
                        if (sysctlbyname(oid.constData(), buf, &len, nullptr, 0) == 0)
                            in.deleteMethod.insert(p.name, QString::fromLatin1(buf).trimmed());
                    }
                    if (!healthCache_.contains(p.name))
                        healthCache_.insert(p.name, probeHealth(p.name, in.privileged, nvmeControllers.value(p.name)));
                }
                const QByteArray dev = ("/dev/" + p.name).toLocal8Bit();
                if (!haveFstyp || p.mediasize == 0 || access(dev.constData(), R_OK) != 0)
                    continue;
                const QString key = QStringLiteral("%1/%2/%3").arg(p.id).arg(p.mediasize).arg(p.config.value("rawuuid"));
                Cached &slot = fstypCache_[p.name];
                if (slot.key != key) {
                    // -u: also report what mount(8) cannot mount directly, which is how GELI devices
                    // and ZFS pool members are recognised at all.
                    const RunResult r = runCommand({"fstyp", "-u", QString::fromLocal8Bit(dev)}, 5000);
                    slot = {key, r.ok() ? QString::fromUtf8(r.out).trimmed() : QString(), {}};
                    if (slot.fstyp == "ext2fs" && !resolveTool("dumpe2fs").isEmpty()) {
                        const RunResult d = runCommand({"dumpe2fs", "-h", QString::fromLocal8Bit(dev)}, 10000);
                        if (d.ok())
                            slot.dumpe2fs = QString::fromUtf8(d.out);
                    }
                }
                if (!slot.fstyp.isEmpty())
                    in.fstyp.insert(p.name, slot.fstyp);
                if (!slot.dumpe2fs.isEmpty())
                    in.dumpe2fs.insert(p.name, slot.dumpe2fs);
            }
        }
    }
    in.health = healthCache_;
    return in;
}

}  // namespace storm
