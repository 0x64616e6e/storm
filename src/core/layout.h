#pragma once

#include "topology.h"

namespace storm {

struct Region {
    bool free = false;
    qint64 start = 0, end = 0;  // sectors, inclusive
    qint64 bytes = 0;
    QString nodeId;             // partition node; empty for free space
    bool aligned = true;        // starts on a 4 KiB boundary
};

struct Layout {
    bool valid = false;
    QString scheme;
    qint64 sectorSize = 0, first = 0, last = 0;
    QVector<Region> regions;
};

// Partition table of a provider, with free regions of at least 1 MiB.
Layout partitionLayout(const Topology &t, const QString &providerId);

struct Warning {
    QString nodeId;
    QString severity;  // "info", "warning", "critical"
    QString text;
};

QVector<Warning> topologyWarnings(const Topology &t);

}  // namespace storm
