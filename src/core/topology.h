// The unified storage topology: one graph for disks, GEOM providers, ZFS
// objects, mounts and swap. Every edge means "`to` is built on `from`", so
// following edges upward from a disk reaches everything that depends on it.
#pragma once

#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

namespace storm {

struct Node {
    QString id;    // "<kind>:<name>", stable across refreshes
    QString kind;  // disk, partition, label, geom, pool, vdev, dataset, snapshot, mount, swap
    QString name;
    QJsonObject attrs;

    QString str(const QString &key) const;
    qint64 num(const QString &key) const;
};

struct Edge {
    QString from;  // lower layer
    QString to;    // upper layer, depends on `from`
    QString rel;
};

class Topology {
public:
    QString add(const QString &kind, const QString &name, const QJsonObject &attrs = {});
    void setAttr(const QString &id, const QString &key, const QJsonValue &value);
    void link(const QString &from, const QString &to, const QString &rel);

    bool contains(const QString &id) const { return index_.contains(id); }
    const Node *node(const QString &id) const;
    const QVector<Node> &nodes() const { return nodes_; }
    const QVector<Edge> &edges() const { return edges_; }
    QStringList ofKind(const QString &kind) const;

    QStringList above(const QString &id) const;     // direct dependents
    QStringList below(const QString &id) const;     // direct backing objects
    QStringList allAbove(const QString &id) const;  // transitive, excludes id
    QStringList allBelow(const QString &id) const;
    QString relation(const QString &from, const QString &to) const;

    // Hash of the identity-relevant state of a node, everything it is built
    // on, and its direct dependents. Used to detect stale plans.
    QString fingerprint(const QString &id) const;
    QByteArray digest() const;

    QJsonObject toJson() const;
    static Topology fromJson(const QJsonObject &o);

private:
    QVector<Node> nodes_;
    QVector<Edge> edges_;
    QHash<QString, int> index_;
    QMultiHash<QString, int> up_, down_;
};

// Filesystem / usage detected on a provider ("ufs", "zfs-member", "swap", ...),
// looking through GEOM labels. Empty when unknown.
QString contentOf(const Topology &t, const QString &id);
// Mount nodes that directly use this provider (through its labels) or dataset.
QStringList mountsOf(const Topology &t, const QString &id);
// /etc/fstab entries that refer to this provider (through its labels) or dataset.
QStringList fstabOf(const Topology &t, const QString &id);
// Physical roots (kind "disk") underneath a node.
QStringList rootDisks(const Topology &t, const QString &id);

}  // namespace storm
