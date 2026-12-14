#include "capabilities.h"

#include "runner.h"

#include <QFileInfo>
#include <QJsonObject>
#include <QStringList>

namespace storm {

namespace {

struct Spec {
    const char *id, *title;
    QStringList tools;    // all required
    const char *module;   // kernel module file under /boot/kernel or /boot/modules, or null
    const char *hint;     // shown when something is missing
    const char *note;     // always shown
};

bool moduleInstalled(const QString &m)
{
    return QFileInfo::exists("/boot/kernel/" + m + ".ko") || QFileInfo::exists("/boot/modules/" + m + ".ko");
}

}  // namespace

QJsonArray detectCapabilities()
{
    const QVector<Spec> specs{
        {"probe.fstyp", "Filesystem signature probing", {"fstyp"}, nullptr, "Part of the FreeBSD base system", ""},
        {"geom.gpart", "Partitioning (gpart)", {"gpart"}, nullptr, "Part of the FreeBSD base system", ""},
        {"zfs", "ZFS", {"zpool", "zfs"}, "zfs", "Part of the FreeBSD base system", ""},
        {"fs.ufs", "UFS create / tune / grow / check", {"newfs", "tunefs", "growfs", "fsck_ffs"}, nullptr,
         "Part of the FreeBSD base system", ""},
        {"fs.msdosfs", "FAT / EFI create and check", {"newfs_msdos", "fsck_msdosfs"}, "msdosfs",
         "Part of the FreeBSD base system", ""},
        {"fs.ext.mount", "ext2/3/4 native mount", {}, "ext2fs", "Kernel module ext2fs is missing",
         "The native driver has no journal support and rejects filesystems using ext4 features it does not implement."},
        {"fs.ext.tools", "ext2/3/4 create / check / resize", {"mke2fs", "e2fsck", "resize2fs"}, nullptr,
         "pkg install e2fsprogs-core", ""},
        {"fs.ntfs", "NTFS read/write mount, create and repair", {"ntfs-3g", "mkntfs", "ntfsfix"}, "fusefs",
         "pkg install fusefs-ntfs",
         "FreeBSD has no native NTFS driver; read/write access goes through ntfs-3g (FUSE)."},
        {"fs.exfat.mount", "exFAT mount", {"mount.exfat-fuse"}, "fusefs", "pkg install fusefs-exfat", ""},
        {"fs.exfat.tools", "exFAT create and check", {"mkexfatfs", "exfatfsck"}, nullptr, "pkg install exfat-utils", ""},
        {"health.smart", "SMART health (ATA/SCSI/NVMe)", {"smartctl"}, nullptr, "pkg install smartmontools", ""},
        {"health.nvme", "NVMe health log", {"nvmecontrol"}, nullptr, "Part of the FreeBSD base system", ""},
        {"geom.eli", "GELI encryption", {"geli"}, "geom_eli", "Part of the FreeBSD base system", ""},
        {"geom.mirror", "GEOM mirror", {"gmirror"}, "geom_mirror", "Part of the FreeBSD base system", ""},
        {"geom.stripe", "GEOM stripe", {"gstripe"}, "geom_stripe", "Part of the FreeBSD base system", ""},
        {"geom.concat", "GEOM concat", {"gconcat"}, "geom_concat", "Part of the FreeBSD base system", ""},
        {"geom.multipath", "GEOM multipath", {"gmultipath"}, "geom_multipath", "Part of the FreeBSD base system", ""},
        {"boot.efi", "UEFI loader", {"/boot/loader.efi"}, nullptr, "Part of the FreeBSD base system", "Copied onto the EFI system partition of machines that start through UEFI."},
        {"boot.bios", "BIOS boot code", {"/boot/pmbr", "/boot/gptboot", "/boot/gptzfsboot", "/boot/mbr", "/boot/boot0"}, nullptr,
         "Part of the FreeBSD base system", "For machines that start through BIOS; UEFI systems use a loader file on the EFI partition instead."},
    };
    QJsonArray out;
    for (const Spec &s : specs) {
        QStringList missing;
        for (const QString &t : s.tools)
            if (t.startsWith(QLatin1Char('/')) ? !QFileInfo::exists(t) : resolveTool(t).isEmpty())  // a path is a plain file, not a tool
                missing << t;
        if (s.module && !moduleInstalled(s.module))
            missing << QStringLiteral("%1.ko").arg(s.module);
        QJsonObject o{{"id", s.id}, {"title", s.title}, {"available", missing.isEmpty()}};
        QString detail = QString::fromUtf8(s.note);
        if (!missing.isEmpty()) {
            detail = QStringLiteral("Missing: %1. %2").arg(missing.join(", "), detail).trimmed();
            o["hint"] = s.hint;
        }
        o["detail"] = detail;
        out.append(o);
    }
    return out;
}

bool hasCapability(const QJsonArray &caps, const QString &id)
{
    for (const QJsonValue &v : caps)
        if (v.toObject().value("id").toString() == id)
            return v.toObject().value("available").toBool();
    return false;
}

QString capabilityHint(const QJsonArray &caps, const QString &id)
{
    for (const QJsonValue &v : caps)
        if (v.toObject().value("id").toString() == id)
            return v.toObject().value("hint").toString();
    return {};
}

}  // namespace storm
