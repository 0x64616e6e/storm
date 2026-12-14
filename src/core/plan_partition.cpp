// Partition table and partition plans.
#include "plan_p.h"

namespace storm {
namespace planning {

QString tableObstacle(const Topology &t, const Node &n)
{
    if (!n.attrs.value("table").isObject())
        return "There is no partition table on this device.";
    return inUseReasons(t, n).value(0);
}

void planDestroyTable(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Destroy the partition table on %1").arg(n.name);
    if (!n.attrs.value("table").isObject()) {
        p.blockers << "There is no partition table on this device.";
        return;
    }
    guardDestructive(t, n, p);
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "partition")
            p.affected << t.node(a)->name;
    p.facts.push_back({"Partition table", QStringLiteral("%1, %2 partition(s)")
                           .arg(n.attrs.value("table").toObject().value("scheme").toString()).arg(p.affected.size())});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Remove the partition table and all %1 partition entries from %2").arg(p.affected.size()).arg(n.name);
    p.changes << "The data inside the partitions is not overwritten, but becomes unreachable";
    p.changes << "A copy of the current table is saved by stormd first; if that fails, nothing is changed";
    p.warnings << "Getting the partitions back afterwards means restoring the saved table by hand with gpart restore.";
    p.steps.push_back({"Save the current partition table", {"gpart", "backup", n.name}, true, "gpart-backup-" + n.name});
    p.steps.push_back({"Destroy the partition table", {"gpart", "destroy", "-F", n.name}, false, {}});
}

// Saved tables taken from a device of this name, newest first.
QStringList backupsFor(const Topology &t, const Node &n)
{
    QStringList out;
    for (const QString &id : t.ofKind("backup"))
        if (t.node(id)->str("device") == backupName(n.name))
            out << t.node(id)->name;
    std::sort(out.begin(), out.end(), std::greater<QString>());
    return out;
}

QString tableCreateObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 already has a %2 partition table; destroy it first.")
            .arg(n.name, n.attrs.value("table").toObject().value("scheme").toString());
    return inUseReasons(t, n).value(0);
}

void planCreateTable(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString scheme = params.value("scheme").toString().toUpper();
    p.title = QStringLiteral("Create a %1 partition table on %2").arg(scheme.isEmpty() ? QStringLiteral("…") : scheme, n.name);
    if (!isProvider(n)) {
        p.blockers << "Partition tables can only be created on disks and GEOM providers.";
        return;
    }
    if (hasTable(n)) {
        p.blockers << tableCreateObstacle(t, n);
        return;
    }
    if (scheme != "GPT" && scheme != "MBR" && scheme != "BSD") {
        p.blockers << "Choose GPT, MBR or BSD.";
        return;
    }
    guardDestructive(t, n, p);
    const qint64 sectors = n.num("size") / qMax<qint64>(n.num("sectorsize"), 1);
    if (scheme != "GPT" && sectors > 0xFFFFFFFFLL)
        p.blockers << QStringLiteral("%1 cannot address a device of %2; use GPT.").arg(scheme, humanSize(n.num("size")));
    if (scheme == "MBR")
        p.warnings << "MBR is a legacy scheme: four primary partitions and at most 2 TiB. Use GPT unless something requires MBR.";
    if (scheme == "BSD" && n.kind != "partition")
        p.warnings << "BSD disklabels are normally created inside an MBR slice, not on a whole disk.";
    if (!p.blockers.isEmpty())
        return;
    const QString content = contentOf(t, n.id);
    if (!content.isEmpty())
        p.changes << QStringLiteral("Overwrite the start of the %1 data on %2, which makes it unusable").arg(content, n.name);
    p.changes << QStringLiteral("Write an empty %1 partition table to %2").arg(scheme, n.name);
    p.changes << "The device has no partitions afterwards, and nothing is formatted";
    p.steps.push_back({"Create the partition table", {"gpart", "create", "-s", scheme.toLower(), n.name}, false});
}

void planBackupTable(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Save the partition table of %1").arg(n.name);
    if (!hasTable(n)) {
        p.blockers << "There is no partition table on this device.";
        return;
    }
    p.facts.push_back({"Partition table", n.attrs.value("table").toObject().value("scheme").toString()});
    p.changes << "Nothing on the device is changed";
    p.changes << "A copy of the partition table is saved in stormd's backup directory, readable by root only";
    p.steps.push_back({"Save the current partition table", {"gpart", "backup", n.name}, true, "gpart-backup-" + n.name});
}

void planRestoreTable(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString file = params.value("backup").toString();
    p.title = QStringLiteral("Restore a saved partition table onto %1").arg(n.name);
    const Node *b = t.node("backup:" + file);
    if (!isProvider(n) || !b || b->str("device") != backupName(n.name)) {
        p.blockers << QStringLiteral("There is no saved partition table with that name taken from a device called %1.").arg(n.name);
        return;
    }
    guardDestructive(t, n, p);

    // gpart backup format: "<SCHEME> <entries>" then "<index> <type> <start> <size> [label] [attributes]".
    const QStringList rows = b->str("contents").split('\n', Qt::SkipEmptyParts);
    static const QRegularExpression space(QStringLiteral("\\s+"));
    qint64 needed = 0;
    bool wellFormed = rows.size() >= 1 && rows[0].split(space, Qt::SkipEmptyParts).size() == 2;
    for (int i = 1; i < rows.size() && wellFormed; ++i) {
        const QStringList f = rows[i].split(space, Qt::SkipEmptyParts);
        bool a = false, c = false;
        const qint64 start = f.value(2).toLongLong(&a), size = f.value(3).toLongLong(&c);
        wellFormed = f.size() >= 4 && a && c && start >= 0 && size > 0;
        needed = qMax(needed, start + size);
    }
    const qint64 sectors = n.num("size") / qMax<qint64>(n.num("sectorsize"), 1);
    if (!wellFormed)
        p.blockers << "The saved file is not a valid gpart backup.";
    else if (needed > sectors)
        p.blockers << QStringLiteral("The saved table needs %1 sectors but %2 has %3; it was taken from a different, larger device.")
                          .arg(needed).arg(n.name).arg(sectors);
    p.facts.push_back({"Saved table", QStringLiteral("%1, %2 partition(s), saved %3").arg(b->str("scheme")).arg(qMax(rows.size() - 1, 0)).arg(b->str("taken"))});
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "partition")
            p.affected << t.node(a)->name;
    p.warnings << "A device name is not an identity: make sure this is the same physical device the table was saved from.";
    if (!p.blockers.isEmpty())
        return;
    p.preview = QStringLiteral("Partition table to be written to %1\n%2").arg(n.name, b->str("contents").trimmed());
    if (hasTable(n)) {
        p.changes << QStringLiteral("Replace the current partition table on %1 (%2 partitions) with the saved one").arg(n.name).arg(p.affected.size());
        p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
        p.steps.push_back({"Save the current partition table", {"gpart", "backup", n.name}, true, "gpart-backup-" + n.name});
    } else {
        p.changes << QStringLiteral("Write the saved partition table to %1").arg(n.name);
    }
    p.changes << "Only the table is written. Partitions are usable again only if their data is still where the table says it is";
    p.steps.push_back({"Write the saved partition table", {"gpart", "restore", "-F", "-l", n.name}, false, {}, {}, file});
}

void planRecoverTable(const Node &n, Plan &p)
{
    p.title = QStringLiteral("Repair the partition table on %1").arg(n.name);
    p.danger = Danger::Caution;
    const QString state = n.attrs.value("table").toObject().value("state").toString();
    if (!hasTable(n) || state != "CORRUPT") {
        p.blockers << (hasTable(n) ? QStringLiteral("The partition table is not reported as corrupt (state: %1).").arg(state)
                                   : QStringLiteral("There is no partition table on this device."));
        return;
    }
    p.facts.push_back({"Partition table", QStringLiteral("%1, state %2").arg(n.attrs.value("table").toObject().value("scheme").toString(), state)});
    p.changes << "Rebuild the damaged copy of the partition table from the intact one";
    p.changes << "Partition entries and the data inside them are not changed";
    p.warnings << "A table usually becomes corrupt because the device changed size or something overwrote its start or end. "
                  "If you do not know why, find out before repairing.";
    p.steps.push_back({"Repair the partition table", {"gpart", "recover", n.name}, false});
}

// ---- Partitions ------------------------------------------------------------

const Node *tableOwner(const Topology &t, const Node &part)
{
    for (const QString &b : t.below(part.id))
        if (hasTable(*t.node(b)))
            return t.node(b);
    return nullptr;
}

QStringList partitionTypes(const QString &scheme)
{
    if (scheme == "GPT")
        return {"freebsd-ufs", "freebsd-zfs", "freebsd-swap", "efi", "freebsd-boot", "ms-basic-data", "linux-data", "linux-swap"};
    if (scheme == "MBR")
        return {"freebsd", "fat32", "fat32lba", "ntfs", "linux-data", "efi"};
    if (scheme == "BSD")
        return {"freebsd-ufs", "freebsd-swap", "freebsd-zfs"};
    return {};  // schemes STORM shows but does not edit
}

QString regionChoice(const Region &r)
{
    return QStringLiteral("%1 — %2 free (sectors %1 to %3)").arg(r.start).arg(humanSize(r.bytes)).arg(r.end);
}

QString scheme(const Node &owner)
{
    return owner.attrs.value("table").toObject().value("scheme").toString();
}

QString tableEditObstacle(const Node &owner)
{
    const QString state = owner.attrs.value("table").toObject().value("state").toString();
    if (!state.isEmpty() && state != "OK")
        return QStringLiteral("The partition table on %1 is %2; repair it first.").arg(owner.name, state);
    if (partitionTypes(scheme(owner)).isEmpty())
        return QStringLiteral("STORM cannot edit %1 partition tables.").arg(scheme(owner));
    return {};
}

Step saveTableStep(const Node &owner)
{
    return {"Save the current partition table", {"gpart", "backup", owner.name}, true, "gpart-backup-" + owner.name};
}

// A GPT label must be valid and must not collide with one already exposed as /dev/gpt/<label>.
QString labelObstacle(const Topology &t, const Node &owner, const QString &label)
{
    static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,36}$"));
    if (scheme(owner) != "GPT")
        return "Only GPT partitions have labels.";
    if (!ok.match(label).hasMatch())
        return "Labels may contain letters, digits and _ . - and be at most 36 characters.";
    if (t.contains("label:gpt/" + label))
        return QStringLiteral("The label '%1' is already in use; /dev/gpt/%1 would be ambiguous.").arg(label);
    return {};
}

void planAddPartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Add a partition to %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!hasTable(n)) {
        p.blockers << "There is no partition table on this device; create one first.";
        return;
    }
    const QString why = tableEditObstacle(n);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    const Layout layout = partitionLayout(t, n.id);
    const qint64 wanted = params.value("region").toString().section(' ', 0, 0).toLongLong();
    Region region;
    int used = 0;
    for (const Region &r : layout.regions) {
        used += !r.free;
        if (r.free && r.start == wanted)
            region = r;
    }
    if (!region.free) {
        p.blockers << "That free region no longer exists.";
        return;
    }
    const int entries = n.attrs.value("table").toObject().value("entries").toInt();
    if (entries > 0 && used >= entries)
        p.blockers << QStringLiteral("The %1 table on %2 is full (%3 entries).").arg(scheme(n), n.name).arg(entries);
    const QString type = params.value("type").toString();
    if (!partitionTypes(scheme(n)).contains(type))
        p.blockers << QStringLiteral("'%1' is not a partition type STORM offers for %2.").arg(type, scheme(n));
    const QString label = params.value("label").toString();
    if (!label.isEmpty()) {
        const QString bad = labelObstacle(t, n, label);
        if (!bad.isEmpty())
            p.blockers << bad;
    }

    // Start on a 1 MiB boundary when the region allows it, otherwise 4 KiB; sizes in 4 KiB steps.
    const qint64 ss = layout.sectorSize, k4 = qMax<qint64>(4096 / ss, 1), m1 = qMax<qint64>(1048576 / ss, 1);
    auto roundUp = [](qint64 v, qint64 to) { return (v + to - 1) / to * to; };
    qint64 start = roundUp(region.start, m1);
    if (region.end + 1 - start < m1)
        start = roundUp(region.start, k4);
    const qint64 available = (region.end + 1 - start) / k4 * k4;
    qint64 sectors = available;
    const QString sizeText = params.value("size").toString().trimmed();
    if (!sizeText.isEmpty()) {
        const qint64 bytes = parseSize(sizeText);
        sectors = bytes < 0 ? 0 : bytes / ss / k4 * k4;
        if (bytes < 0)
            p.blockers << "Give the size as a number with a unit, such as 512M or 20G, or leave it empty to use the whole region.";
        else if (sectors <= 0 || sectors > available)
            p.blockers << QStringLiteral("The region can hold a partition of at most %1.").arg(humanSize(available * ss));
    }
    if (available <= 0)
        p.blockers << "The free region is too small for an aligned partition.";

    describeBacking(t, n.id, p);
    p.facts.push_back({"Partition table", QStringLiteral("%1, %2 partition(s)").arg(scheme(n)).arg(used)});
    p.facts.push_back({"Free region", QStringLiteral("sectors %1 to %2, %3").arg(region.start).arg(region.end).arg(humanSize(region.bytes))});
    if (start != region.start)
        p.facts.push_back({"Alignment", QStringLiteral("starts at sector %1, the next %2 boundary").arg(start)
                                            .arg(start % m1 == 0 ? QStringLiteral("1 MiB") : QStringLiteral("4 KiB"))});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Create a %1 partition of %2 at sectors %3 to %4 of %5%6")
                     .arg(type, humanSize(sectors * ss)).arg(start).arg(start + sectors - 1)
                     .arg(n.name, label.isEmpty() ? QString() : QStringLiteral(", labelled \"%1\"").arg(label));
    p.changes << "The new partition is empty: no filesystem is created";
    p.changes << "Existing partitions and their data are not touched";
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    QStringList argv{"gpart", "add", "-t", type, "-b", QString::number(start), "-s", QString::number(sectors)};
    if (!label.isEmpty())
        argv << "-l" << label;
    argv << n.name;
    p.steps.push_back(saveTableStep(n));
    p.steps.push_back({"Add the partition", argv, false});
}

QString partitionDeleteObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 contains its own partition table; destroy that first.").arg(n.name);
    return inUseReasons(t, n).value(0);
}

void planDeletePartition(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Delete partition %1").arg(n.name);
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner) {
        p.blockers << "Not a partition.";
        return;
    }
    if (hasTable(n)) {
        p.blockers << partitionDeleteObstacle(t, n);
        return;
    }
    guardDestructive(t, n, p);
    const QString why = tableEditObstacle(*owner);
    if (!why.isEmpty())
        p.blockers << why;
    p.affected << n.name;
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Remove %1 (%2, %3) from the %4 table on %5")
                     .arg(n.name, n.str("type"), humanSize(n.num("size")), scheme(*owner), owner->name);
    p.changes << "The data inside is not overwritten, but becomes unreachable";
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    p.steps.push_back(saveTableStep(*owner));
    p.steps.push_back({"Delete the partition", {"gpart", "delete", "-i", n.str("index"), owner->name}, false});
}

void planResizePartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Resize partition %1").arg(n.name);
    p.danger = Danger::Caution;
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner) {
        p.blockers << "Not a partition.";
        return;
    }
    const QString why = tableEditObstacle(*owner);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    // The partition can extend up to the next partition, or the end of the table.
    const Layout layout = partitionLayout(t, owner->id);
    const qint64 ss = layout.sectorSize, k4 = qMax<qint64>(4096 / ss, 1);
    const qint64 start = n.num("start"), current = n.num("end") - start + 1;
    qint64 limit = layout.last;
    for (const Region &r : layout.regions)
        if (!r.free && r.start > start)
            limit = qMin(limit, r.start - 1);
    const qint64 most = (limit + 1 - start) / k4 * k4;
    const QString sizeText = params.value("size").toString().trimmed();
    // With no size given this only ever grows: a partition already at the limit
    // (or ending off a 4 KiB boundary just short of it) is left alone.
    qint64 target = qMax(most, current);
    if (!sizeText.isEmpty()) {
        const qint64 bytes = parseSize(sizeText);
        if (bytes < 0) {
            p.blockers << "Give the size as a number with a unit, such as 512M or 20G, or leave it empty to grow into the free space after the partition.";
            return;
        }
        target = bytes / ss / k4 * k4;
    }
    if (target <= 0)
        p.blockers << "The new size is too small.";
    else if (target == current)
        p.blockers << (sizeText.isEmpty() ? QStringLiteral("There is no free space directly after %1 to grow into.").arg(n.name)
                                          : QStringLiteral("%1 already has that size.").arg(n.name));
    else if (target > most)
        p.blockers << QStringLiteral("%1 can grow to at most %2; the next partition or the end of the table is in the way. "
                                     "Partitions cannot be moved.").arg(n.name, humanSize(most * ss));
    if (target > 0 && target < current) {
        guardDestructive(t, n, p);  // also blocks while in use
        p.warnings << "Shrink the filesystem inside first. Anything stored beyond the new end of the partition is lost.";
    } else {
        describeBacking(t, n.id, p);
        p.warnings << "Only the partition grows. The filesystem or pool inside keeps its size until it is grown separately "
                      "(growfs for UFS, zpool online -e for ZFS).";
    }
    p.facts.push_back({"Current size", humanSize(current * ss)});
    p.facts.push_back({"New size", humanSize(target * ss)});
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("%1 %2 from %3 to %4; its start does not move")
                     .arg(target < current ? "Shrink" : "Grow", n.name, humanSize(current * ss), humanSize(target * ss));
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    p.steps.push_back(saveTableStep(*owner));
    p.steps.push_back({"Resize the partition", {"gpart", "resize", "-i", n.str("index"), "-s", QString::number(target), owner->name}, false});
}

void planModifyPartition(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Change the type or label of %1").arg(n.name);
    p.danger = Danger::Caution;
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner) {
        p.blockers << "Not a partition.";
        return;
    }
    const QString why = tableEditObstacle(*owner);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    describeBacking(t, n.id, p);
    QStringList args;
    const QString type = params.value("type").toString(), label = params.value("label").toString();
    if (!type.isEmpty() && type != n.str("type")) {
        if (!partitionTypes(scheme(*owner)).contains(type))
            p.blockers << QStringLiteral("'%1' is not a partition type STORM offers for %2.").arg(type, scheme(*owner));
        args << "-t" << type;
        p.changes << QStringLiteral("Change the type of %1 from %2 to %3").arg(n.name, n.str("type"), type);
        p.warnings << QStringLiteral("The type only says how the partition is meant to be used. It does not convert what is inside%1.")
                          .arg(contentOf(t, n.id).isEmpty() ? QString() : QStringLiteral(" (currently %1)").arg(contentOf(t, n.id)));
    }
    if (params.contains("label") && label != n.str("label")) {
        const QString bad = label.isEmpty() ? (scheme(*owner) == "GPT" ? QString() : QStringLiteral("Only GPT partitions have labels."))
                                            : labelObstacle(t, *owner, label);
        if (!bad.isEmpty())
            p.blockers << bad;
        // Whatever refers to /dev/gpt/<old label> stops working when the label goes away.
        const QString old = "label:gpt/" + n.str("label");
        QStringList users;
        for (const QString &u : t.above(old))
            users << (t.node(u)->kind == "mount" ? "mounted at " : t.node(u)->kind == "fstab" ? "/etc/fstab entry " : t.node(u)->kind + " ") + t.node(u)->name;
        if (!n.str("label").isEmpty() && !users.isEmpty())
            p.blockers << QStringLiteral("%1 is in use under the name /dev/gpt/%2 (%3); changing the label would break that.")
                              .arg(n.name, n.str("label"), users.join(", "));
        args << "-l" << label;
        p.changes << (label.isEmpty() ? QStringLiteral("Remove the label \"%1\" from %2").arg(n.str("label"), n.name)
                                      : QStringLiteral("Label %1 as \"%2\"%3").arg(n.name, label,
                                            n.str("label").isEmpty() ? QString() : QStringLiteral(" instead of \"%1\"").arg(n.str("label"))));
    }
    if (args.isEmpty())
        p.blockers << "Nothing would change.";
    if (!p.blockers.isEmpty()) {
        p.changes.clear();
        return;
    }
    p.changes << "The data inside the partition is not touched";
    p.changes << "The current table is saved by stormd first; if that fails, nothing is changed";
    p.steps.push_back(saveTableStep(*owner));
    p.steps.push_back({"Change the partition entry", QStringList{"gpart", "modify", "-i", n.str("index")} + args + QStringList{owner->name}, false});
}

// Actions offered on a partition table and on a partition; declared here, used by actionsFor.
void partitionActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (hasTable(n)) {
        QString why = tableEditObstacle(n);
        QStringList regions;
        QString largest;
        qint64 best = 0;
        for (const Region &r : partitionLayout(t, n.id).regions) {
            if (!r.free)
                continue;
            regions << regionChoice(r);
            if (r.bytes > best) {
                best = r.bytes;
                largest = regions.last();
            }
        }
        if (why.isEmpty() && regions.isEmpty())
            why = "There is no free space of at least 1 MiB in this partition table.";
        const QStringList types = partitionTypes(scheme(n));
        QVector<ParamSpec> params{{"region", "Free region", "choice", largest, regions},
                                  {"size", "Size (e.g. 20G; empty = whole region)", "string", ""},
                                  {"type", "Partition type", "choice", types.value(0), types}};
        if (scheme(n) == "GPT")
            params.push_back({"label", "Label (optional)", "string", ""});
        out.push_back({"gpart.add", n.id, "Add partition", why.isEmpty(), why, params});
    }
    const Node *owner = n.kind == "partition" ? tableOwner(t, n) : nullptr;
    if (!owner)
        return;
    const QString editWhy = tableEditObstacle(*owner);
    QString why = partitionDeleteObstacle(t, n);
    if (why.isEmpty())
        why = editWhy;
    out.push_back({"gpart.delete", n.id, "Delete partition", why.isEmpty(), why, {}});
    out.push_back({"gpart.resize", n.id, "Resize partition", editWhy.isEmpty(), editWhy,
                   {{"size", "New size (e.g. 20G; empty = grow into the free space after it)", "string", ""}}});
    QStringList types = partitionTypes(scheme(*owner));
    if (!types.contains(n.str("type")))
        types.prepend(n.str("type"));
    QVector<ParamSpec> params{{"type", "Partition type", "choice", n.str("type"), types}};
    if (scheme(*owner) == "GPT")
        params.push_back({"label", "Label (empty = none)", "string", n.str("label")});
    out.push_back({"gpart.modify", n.id, "Change type or label", editWhy.isEmpty(), editWhy, params});
}

}  // namespace planning
}  // namespace storm
