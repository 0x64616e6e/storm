// Everything discovery reads from the system, kept as raw data so that
// topology construction is a pure, testable function of it.
#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QMap>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

namespace storm {

struct RawMount {
    QString source, path, fstype;
    QStringList options;
    qint64 total = 0, used = 0, avail = 0;  // bytes
};

struct RawInputs {
    QString geomXml;            // sysctl kern.geom.confxml
    QVector<RawMount> mounts;   // getmntinfo(3)
    // zpool list -Hp -o name,size,alloc,free,frag,cap,dedup,health,guid,autotrim,bootfs
    QString zpoolList;
    QByteArray zpoolStatusJson; // zpool status -j -p
    // zfs list -Hp -t all -o name,type,used,avail,refer,mountpoint,mounted,origin,
    //                        compression,compressratio,encryption,canmount,readonly,guid
    QString zfsList;
    QString camDevlist;                   // camcontrol devlist -v (empty if not permitted)
    QHash<QString, QString> fstyp;        // provider name -> fstyp(8) result
    QHash<QString, QString> dumpe2fs;     // provider name -> `dumpe2fs -h` output, for ext filesystems
    QHash<QString, QJsonObject> health;   // disk name -> health object
    QString fstab;                        // contents of /etc/fstab
    QString zpoolImport;                  // `zpool import`: pools that could be imported
    QString zpoolImportDestroyed;         // `zpool import -D`: destroyed pools that could be recovered
    QVector<QPair<QString, QString>> backups;  // saved partition tables: file name, contents
    QStringList geliBackups;                   // saved GELI metadata: file names (the contents are binary)
    QJsonArray capabilities;              // detectCapabilities(); empty in tests means "assume present"
    bool privileged = false;
    qint64 now = 0;  // seconds since the epoch when the inputs were collected; 0 = not known
    bool fusefsLoaded = false;            // the FUSE kernel module is present
    QMap<QString, bool> labelKinds;       // kern.geom.label.<kind>.enable
    QHash<QString, QString> deleteMethod; // disk name -> kern.cam.<driver>.<unit>.delete_method
    QStringList errors;
};

}  // namespace storm
