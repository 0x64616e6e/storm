// ext2/3/4 as FreeBSD's native ext2fs driver sees it. The driver implements a
// subset of ext4, so whether a given filesystem can be mounted depends on its
// feature flags, not on what it is called.
#pragma once

#include <QJsonObject>
#include <QStringList>

namespace storm {

// Parsed `dumpe2fs -h` output: {features: "a b c", state, label, uuid}. Empty
// object when the text is not a superblock listing.
QJsonObject parseDumpe2fs(const QString &text);

struct ExtVerdict {
    QString native;       // "read-write", "read-only" or "none"
    QString reason;       // why it is not read-write; empty otherwise
};

// What the native driver will do with a filesystem carrying these features.
ExtVerdict extCompatibility(const QStringList &features, const QString &state);

// Feature list handed to mke2fs so the result is mountable read-write by the
// native driver whatever mke2fs.conf says. Empty for an unknown version.
QString extCreateFeatures(const QString &version);  // "ext2" | "ext3" | "ext4"

}  // namespace storm
