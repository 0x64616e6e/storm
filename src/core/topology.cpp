#include "topology.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSet>

namespace storm {

QString Node::str(const QString &key) const
{
    const QJsonValue v = attrs.value(key);
    if (v.isString())
        return v.toString();
    if (v.isDouble())
        return QString::number(static_cast<qint64>(v.toDouble()));
    if (v.isBool())
        return v.toBool() ? QStringLiteral("yes") : QStringLiteral("no");
    return {};
}

qint64 Node::num(const QString &key) const
{
    const QJsonValue v = attrs.value(key);
    if (v.isString())
        return v.toString().toLongLong();
    return static_cast<qint64>(v.toDouble());
}

QString Topology::add(const QString &kind, const QString &name, const QJsonObject &attrs)
{
    const QString id = kind + QLatin1Char(':') + name;
    auto it = index_.constFind(id);
    if (it != index_.constEnd()) {
        QJsonObject &a = nodes_[*it].attrs;
        for (auto i = attrs.begin(); i != attrs.end(); ++i)
            a.insert(i.key(), i.value());
        return id;
    }
    index_.insert(id, nodes_.size());
    nodes_.push_back({id, kind, name, attrs});
    return id;
}

void Topology::setAttr(const QString &id, const QString &key, const QJsonValue &value)
{
    auto it = index_.constFind(id);
    if (it != index_.constEnd())
        nodes_[*it].attrs.insert(key, value);
}

void Topology::link(const QString &from, const QString &to, const QString &rel)
{
    if (!contains(from) || !contains(to) || from == to)
        return;
    for (int i : up_.values(from))
        if (edges_[i].to == to)
            return;
    up_.insert(from, edges_.size());
    down_.insert(to, edges_.size());
    edges_.push_back({from, to, rel});
}

const Node *Topology::node(const QString &id) const
{
    auto it = index_.constFind(id);
    return it == index_.constEnd() ? nullptr : &nodes_[*it];
}

QStringList Topology::ofKind(const QString &kind) const
{
    QStringList out;
    for (const Node &n : nodes_)
        if (n.kind == kind)
            out << n.id;
    return out;
}

QStringList Topology::above(const QString &id) const
{
    QList<int> idx = up_.values(id);
    std::sort(idx.begin(), idx.end());
    QStringList out;
    for (int i : idx)
        out << edges_[i].to;
    return out;
}

QStringList Topology::below(const QString &id) const
{
    QList<int> idx = down_.values(id);
    std::sort(idx.begin(), idx.end());
    QStringList out;
    for (int i : idx)
        out << edges_[i].from;
    return out;
}

static QStringList closure(const Topology &t, const QString &id, bool up)
{
    QStringList out, todo{id};
    QSet<QString> seen{id};
    while (!todo.isEmpty()) {
        const QString cur = todo.takeFirst();
        for (const QString &n : up ? t.above(cur) : t.below(cur)) {
            if (seen.contains(n))
                continue;
            seen.insert(n);
            out << n;
            todo << n;
        }
    }
    return out;
}

QStringList Topology::allAbove(const QString &id) const { return closure(*this, id, true); }
QStringList Topology::allBelow(const QString &id) const { return closure(*this, id, false); }

QString Topology::relation(const QString &from, const QString &to) const
{
    for (int i : up_.values(from))
        if (edges_[i].to == to)
            return edges_[i].rel;
    return {};
}

QString Topology::fingerprint(const QString &id) const
{
    // Attributes that identify an object or describe how it is wired up.
    // Counters, usage and health readings are deliberately excluded.
    static const QStringList stable{
        "size", "sectorsize", "ident", "lunid", "start", "end", "type", "rawuuid",
        "label", "scheme", "guid", "fstype", "source", "state", "class", "content",
        "mountpoint", "mounted", "table", "canmount"};
    if (!contains(id))
        return {};
    QStringList ids = allBelow(id);
    ids.sort();
    ids.prepend(id);
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (const QString &i : ids) {
        const Node *n = node(i);
        h.addData(i.toUtf8());
        for (const QString &k : stable) {
            const QJsonValue v = n->attrs.value(k);
            if (v.isUndefined())
                continue;
            h.addData(k.toUtf8());
            h.addData(v.isObject() ? QJsonDocument(v.toObject()).toJson(QJsonDocument::Compact)
                                   : n->str(k).toUtf8());
            h.addData(QByteArrayView("\0", 1));
        }
        h.addData(QByteArrayView("\n", 1));
    }
    QStringList users = above(id);
    users.sort();
    h.addData(users.join(QLatin1Char('\n')).toUtf8());
    return QString::fromLatin1(h.result().toHex().left(32));
}

QJsonObject Topology::toJson() const
{
    QJsonArray ns, es;
    for (const Node &n : nodes_)
        ns.append(QJsonObject{{"id", n.id}, {"kind", n.kind}, {"name", n.name}, {"attrs", n.attrs}});
    for (const Edge &e : edges_)
        es.append(QJsonArray{e.from, e.to, e.rel});
    return {{"nodes", ns}, {"edges", es}};
}

Topology Topology::fromJson(const QJsonObject &o)
{
    Topology t;
    for (const QJsonValue &v : o.value("nodes").toArray()) {
        const QJsonObject n = v.toObject();
        t.add(n.value("kind").toString(), n.value("name").toString(), n.value("attrs").toObject());
    }
    for (const QJsonValue &v : o.value("edges").toArray()) {
        const QJsonArray e = v.toArray();
        t.link(e.at(0).toString(), e.at(1).toString(), e.at(2).toString());
    }
    return t;
}

QByteArray Topology::digest() const
{
    return QCryptographicHash::hash(QJsonDocument(toJson()).toJson(QJsonDocument::Compact),
                                    QCryptographicHash::Sha256);
}

QString contentOf(const Topology &t, const QString &id)
{
    const Node *n = t.node(id);
    if (!n)
        return {};
    QString c = n->str("content");
    if (c.isEmpty() && n->kind == "label")
        for (const QString &b : t.below(id))
            if (!(c = contentOf(t, b)).isEmpty())
                break;
    return c;
}

static QStringList attachedOf(const Topology &t, const QString &id, const QString &kind)
{
    const Node *n = t.node(id);
    if (!n)
        return {};
    QStringList group{id};
    if (n->kind == "label")
        group << t.below(id);
    if (n->kind != "dataset")
        for (const QString &g : QStringList(group))
            for (const QString &a : t.above(g))
                if (t.node(a)->kind == "label" && !group.contains(a))
                    group << a;
    QStringList out;
    for (const QString &g : group)
        for (const QString &a : t.above(g))
            if (t.node(a)->kind == kind && !out.contains(a))
                out << a;
    return out;
}

QStringList mountsOf(const Topology &t, const QString &id) { return attachedOf(t, id, "mount"); }
QStringList fstabOf(const Topology &t, const QString &id) { return attachedOf(t, id, "fstab"); }

QStringList rootDisks(const Topology &t, const QString &id)
{
    QStringList out;
    QStringList all = t.allBelow(id);
    all.prepend(id);
    for (const QString &i : all)
        if (t.node(i) && t.node(i)->kind == "disk")
            out << i;
    return out;
}

}  // namespace storm
