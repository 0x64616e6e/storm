#pragma once

#include "rawinputs.h"
#include "topology.h"

#include <QMap>

namespace storm {

struct GeomProvider {
    QString id, name, mode;
    QStringList aliases;
    qint64 mediasize = 0, sectorsize = 0, stripesize = 0, stripeoffset = 0;
    QMap<QString, QString> config;
};
struct GeomConsumer {
    QString providerRef, mode;
    QMap<QString, QString> config;  // per-component state, e.g. a mirror member's State and Synchronized
};
struct GeomGeom {
    QString name;
    QMap<QString, QString> config;
    QVector<GeomConsumer> consumers;
    QVector<GeomProvider> providers;
};
struct GeomClass {
    QString name;
    QVector<GeomGeom> geoms;
};

QVector<GeomClass> parseGeomXml(const QString &xml, QString *error = nullptr);

// Pools listed by `zpool import`: [{pool, guid, state, status, action, config}].
QVector<QJsonObject> parseZpoolImport(const QString &text);

// device name -> transport ("SATA", "USB", ...), from `camcontrol devlist -v`.
QHash<QString, QString> parseCamDevlist(const QString &text);
// NVMe namespace device name -> controller device name, from the same data.
QHash<QString, QString> parseCamNvmeControllers(const QString &text);
// Best guess from the driver name alone; clearly weaker than CAM data.
QString guessTransport(const QString &diskName, const QString &descr);

// Health objects: {status: ok|warning|failing|unknown, source, reason, ...metrics}
QJsonObject unknownHealth(const QString &reason);
QJsonObject parseSmartctlJson(const QByteArray &json);
QJsonObject parseNvmeHealthLog(const QString &text);  // nvmecontrol logpage -p 2

Topology buildTopology(const RawInputs &in);

}  // namespace storm
