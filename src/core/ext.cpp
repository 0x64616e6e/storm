#include "ext.h"

#include <QSet>

namespace storm {

QJsonObject parseDumpe2fs(const QString &text)
{
    QJsonObject o;
    for (const QString &line : text.split('\n')) {
        const int c = line.indexOf(':');
        if (c < 0)
            continue;
        const QString key = line.left(c), value = line.mid(c + 1).trimmed();
        if (key == "Filesystem features") o["features"] = value.simplified();
        else if (key == "Filesystem state") o["state"] = value;
        else if (key == "Filesystem volume name" && value != "<none>") o["label"] = value;
        else if (key == "Filesystem UUID") o["uuid"] = value;
    }
    return o.contains("features") ? o : QJsonObject();
}

// The lists below mirror EXT2F_INCOMPAT_SUPP and EXT2F_ROCOMPAT_SUPP in
// sys/fs/ext2fs/ext2fs.h (FreeBSD main, 2026) and the checks in
// ext2_vfsops.c: an unsupported "incompat" feature denies the mount, an
// unsupported "ro_compat" feature denies only a read-write mount, and
// "compat" features (including the journal) are ignored. Feature names are
// the ones dumpe2fs prints.
ExtVerdict extCompatibility(const QStringList &features, const QString &state)
{
    static const QSet<QString> incompatOk{"filetype", "meta_bg", "extent", "extents", "64bit", "flex_bg", "metadata_csum_seed"};
    static const QSet<QString> incompat{"compression", "needs_recovery", "journal_dev", "mmp", "ea_inode", "dirdata",
                                        "large_dir", "inline_data", "encrypt", "casefold"};
    static const QSet<QString> roCompatOk{"sparse_super", "large_file", "uninit_bg", "gdt_csum", "metadata_csum",
                                          "dir_nlink", "huge_file", "extra_isize"};
    static const QSet<QString> roCompat{"btree_dir", "snapshot", "quota", "bigalloc", "replica", "read-only", "project",
                                        "shared_blocks", "verity", "orphan_present"};
    static const QSet<QString> compat{"dir_prealloc", "imagic_inodes", "has_journal", "ext_attr", "resize_inode", "dir_index",
                                      "lazy_bg", "snapshot_bitmap", "exclude_bitmap", "sparse_super2", "fast_commit",
                                      "stable_inodes", "orphan_file"};
    QStringList denies, readOnly;
    for (const QString &f : features) {
        if (incompatOk.contains(f) || roCompatOk.contains(f) || compat.contains(f) || f.startsWith("FEATURE_C"))
            continue;
        if (roCompat.contains(f) || f.startsWith("FEATURE_R"))
            readOnly << f;
        else
            denies << f;  // known unsupported, numbered incompat (FEATURE_I*), or a name newer than this table
    }
    ExtVerdict v;
    if (!denies.isEmpty()) {
        v.native = "none";
        v.reason = QStringLiteral("FreeBSD's ext2fs driver refuses filesystems using: %1.").arg(denies.join(", "));
        if (denies.contains("needs_recovery"))
            v.reason += " needs_recovery means it was not unmounted cleanly; let Linux or e2fsck replay its journal.";
    } else if (!readOnly.isEmpty()) {
        v.native = "read-only";
        v.reason = QStringLiteral("FreeBSD's ext2fs driver mounts this read-only at most, because it uses: %1.").arg(readOnly.join(", "));
    } else if (!state.isEmpty() && state != "clean") {
        v.native = "read-only";
        v.reason = QStringLiteral("The filesystem is marked '%1'; FreeBSD refuses to mount it read-write until it has been checked.").arg(state);
    } else {
        v.native = "read-write";
    }
    return v;
}

QString extCreateFeatures(const QString &version)
{
    const QString base = "ext_attr,resize_inode,dir_index,filetype,sparse_super,large_file";
    if (version == "ext2")
        return "none," + base;
    if (version == "ext3")
        return "none,has_journal," + base;
    if (version == "ext4")
        return "none,has_journal," + base + ",extent,64bit,flex_bg,huge_file,dir_nlink,extra_isize,metadata_csum";
    return {};
}

}  // namespace storm
