// Formatting, checking, resizing filesystems, and swap.
#include "plan_p.h"

namespace storm {
namespace planning {

static const Format kFormats[] = {
    {"format.ufs", "ufs", "UFS", "fs.ufs"},
    {"format.msdosfs", "msdosfs", "FAT", "fs.msdosfs"},
    {"format.ext", "ext2fs", "ext2/3/4", "fs.ext.tools"},
    {"format.ntfs", "ntfs", "NTFS", "fs.ntfs"},
    {"format.exfat", "exfat", "exFAT", "fs.exfat.tools"},
};

const Format *formatFor(const QString &op)
{
    for (const Format &f : kFormats)
        if (op == f.op)
            return &f;
    return nullptr;
}

QString formatObstacle(const Topology &t, const Node &n, const QString &capability)
{
    if (hasTable(n))
        return QStringLiteral("%1 holds a partition table. Format one of its partitions, or destroy the table first.").arg(n.name);
    const QString missing = missingCapability(t, capability);
    if (!missing.isEmpty())
        return "Not available on this system. " + missing;
    return inUseReasons(t, n).value(0);
}

// How fstab should name the device once it has been reformatted: an existing
// GPT label survives formatting; an old filesystem label does not.
QString deviceAfterFormat(const Topology &t, const Node &n, const QString &newLabelPath, QString *how)
{
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "label" && t.node(a)->name.startsWith("gpt/")) {
            *how = "GPT partition label";
            return "/dev/" + t.node(a)->name;
        }
    if (!newLabelPath.isEmpty()) {
        *how = "the new filesystem label";
        return newLabelPath;
    }
    how->clear();
    return "/dev/" + n.name;
}

// Adds the "at every boot" part of a plan: one fstab line, written last.
void appendFstabStep(const Node &n, const FstabEntry &e, const QString &how, Plan &p)
{
    const QString line = Fstab::format(e);
    p.locks << "file:/etc/fstab";
    p.facts.push_back({"Named in fstab as", how.isEmpty() ? e.device + " (raw device name)" : QStringLiteral("%1 (%2)").arg(e.device, how)});
    if (how.isEmpty())
        p.warnings << QStringLiteral("%1 has no label, so /etc/fstab will use its raw device name, which can change when disks "
                                     "are added, removed or reordered. Give it a label to avoid that.").arg(n.name);
    p.preview = "/etc/fstab\n+ " + line;
    p.changes << "Add one line to /etc/fstab, as the last step; a copy of the current file is saved first";
    p.steps.push_back({"Add the entry to /etc/fstab", {}, true, {}, QJsonObject{{"action", "add"}, {"line", line}}});
}

void planFormat(const Topology &t, const Node &n, const Format &f, const QJsonObject &params, const PlanContext &ctx, Plan &p)
{
    const QString fs = f.fs, label = params.value("label").toString();
    const QString mp = params.value("mountpoint").toString().trimmed();
    const bool atBoot = params.value("fstab").toBool();
    p.title = QStringLiteral("Format %1 as %2%3").arg(n.name, f.title, mp.isEmpty() ? QString() : " and mount it at " + mp);
    if (!isProvider(n) || n.kind == "label") {
        p.blockers << "Choose the disk or partition itself, not a label or another kind of object.";
        return;
    }
    if (hasTable(n)) {
        p.blockers << formatObstacle(t, n, f.capability);
        return;
    }
    guardDestructive(t, n, p);
    const QString missing = missingCapability(t, f.capability);
    if (!missing.isEmpty())
        p.blockers << "Not available on this system. " + missing;

    QStringList argv, summary;
    QString labelPath;
    if (fs == "ufs") {
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_-]{1,32}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "UFS labels may contain letters, digits, _ and - and be at most 32 characters.";
        argv << "newfs";
        if (params.value("journal").toBool(true)) {
            argv << "-j";  // implies soft updates
            summary << "soft updates with journaling";
        } else if (params.value("softupdates").toBool(true)) {
            argv << "-U";
            summary << "soft updates";
        }
        if (params.value("trim").toBool()) {
            argv << "-t";
            summary << "TRIM enabled";
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/ufs/" + label;
        }
        if (n.kind == "partition" && n.str("type") != "freebsd-ufs" && n.str("type") != "freebsd")
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to freebsd-ufs afterwards so other tools recognise it.").arg(n.name, n.str("type"));
    } else if (fs == "msdosfs") {
        static const QRegularExpression ok(QStringLiteral("^[A-Z0-9_-]{1,11}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "FAT labels may contain capital letters, digits, _ and - and be at most 11 characters.";
        const QString width = params.value("fattype").toString(QStringLiteral("auto"));
        if (width != "auto" && width != "12" && width != "16" && width != "32")
            p.blockers << "Choose FAT12, FAT16, FAT32 or automatic.";
        argv << "newfs_msdos";
        if (width != "auto") {
            argv << "-F" << width;
            summary << "FAT" + width;
        }
        if (width == "32") {
            // FAT32 needs at least 65525 clusters, and newfs_msdos's default cluster size is often too
            // large for that on small devices (the FreeBSD installer passes -c 1 for the same reason).
            // Pick the largest cluster size, up to 32 KiB, that leaves a comfortable margin.
            const qint64 sectors = n.num("size") / qMax<qint64>(n.num("sectorsize"), 1);
            qint64 cluster = 0;
            for (qint64 c = 1; c <= 64 && sectors / c >= 68000; c *= 2)
                cluster = c;
            if (cluster == 0)
                p.blockers << QStringLiteral("%1 is too small for FAT32 (%2); choose automatic or FAT16.").arg(n.name, humanSize(n.num("size")));
            else
                argv << "-c" << QString::number(cluster);
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/msdosfs/" + label;
        }
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2, which does not say FAT. Change it afterwards (efi for an EFI "
                                         "system partition, ms-basic-data otherwise).").arg(n.name, n.str("type"));
    } else if (fs == "ntfs") {
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,32}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "NTFS labels here may contain letters, digits, _ . - and be at most 32 characters.";
        // -F: mkntfs would otherwise refuse whole disks and stop to ask about things this plan has established.
        argv << "mkntfs" << "-F";
        if (params.value("quick").toBool(true)) {
            argv << "-Q";
            summary << "quick format";
        } else {
            summary << "full format";
            p.warnings << "A full format writes zeroes to the whole device and checks it for bad sectors. On a large device this takes a long time.";
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/ntfs/" + label;
        }
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to ms-basic-data (GPT) or ntfs (MBR) afterwards so Windows recognises it.").arg(n.name, n.str("type"));
    } else if (fs == "exfat") {
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,15}$"));
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "exFAT labels here may contain letters, digits, _ . - and be at most 15 characters.";
        argv << "mkexfatfs";
        if (!label.isEmpty())
            argv << "-n" << label;  // FreeBSD exposes no /dev node for exFAT labels, so fstab cannot use it
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to ms-basic-data afterwards so other systems recognise it.").arg(n.name, n.str("type"));
    } else {
        const QString version = params.value("version").toString(QStringLiteral("ext4"));
        const QString features = extCreateFeatures(version);
        static const QRegularExpression ok(QStringLiteral("^[A-Za-z0-9_.-]{1,16}$"));
        if (features.isEmpty())
            p.blockers << "Choose ext2, ext3 or ext4.";
        if (!label.isEmpty() && !ok.match(label).hasMatch())
            p.blockers << "ext labels may contain letters, digits, _ . - and be at most 16 characters.";
        p.title.replace("ext2/3/4", features.isEmpty() ? QStringLiteral("ext") : version);
        // -F: mke2fs would otherwise stop to ask about things this plan has already established.
        argv << "mke2fs" << "-q" << "-F" << "-t" << version;
        if (params.value("compatible").toBool(true)) {
            argv << "-O" << features;
            summary << version + ", limited to features FreeBSD mounts read-write";
        } else {
            summary << version + " with mke2fs's own default features";
            p.warnings << "With mke2fs's own defaults the result can use features FreeBSD's ext2fs driver will only mount "
                          "read-only, or not at all. STORM shows what the driver accepts once the filesystem exists.";
        }
        if (!label.isEmpty()) {
            argv << "-L" << label;
            labelPath = "/dev/ext2fs/" + label;
        }
        if (version != "ext2")
            p.warnings << "FreeBSD does not use the ext journal. After a crash or power loss, check the filesystem before mounting it again.";
        if (n.kind == "partition" && n.str("type").startsWith("freebsd"))
            p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to linux-data afterwards so other systems recognise it.").arg(n.name, n.str("type"));
    }
    argv << "/dev/" + n.name;
    if (!label.isEmpty() && t.contains("label:" + labelPath.mid(5)) && !t.above(n.id).contains("label:" + labelPath.mid(5)))
        p.blockers << QStringLiteral("The label '%1' is already used by another filesystem; %2 would be ambiguous.").arg(label, labelPath);

    static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f#]*$"));
    if (atBoot && mp.isEmpty())
        p.blockers << "Give a mount point to mount the filesystem at every boot.";
    if (!mp.isEmpty()) {
        if (!okPath.match(mp).hasMatch() || mp.contains("/../") || mp.endsWith("/.."))
            p.blockers << "The mount point must be an absolute path.";
        else if (t.contains("mount:" + mp))
            p.blockers << QStringLiteral("Something is already mounted at %1.").arg(mp);
        else if (ctx.dirExists && !ctx.dirExists(mp))
            p.blockers << QStringLiteral("%1 is not an existing directory. STORM does not create mount points.").arg(mp);
    }
    if (atBoot) {
        if (t.contains("fstab:" + mp))
            p.blockers << QStringLiteral("/etc/fstab already has an entry for %1.").arg(mp);
        const QStringList have = fstabOf(t, n.id);
        if (!have.isEmpty())
            p.blockers << QStringLiteral("%1 is already listed in /etc/fstab (%2); remove that entry first.").arg(n.name, names(t, have).join(", "));
    }
    if (!p.blockers.isEmpty())
        return;

    p.changes << QStringLiteral("Create a new %1 filesystem on %2, replacing everything on it%3")
                     .arg(f.title, n.name, summary.isEmpty() ? QString() : " (" + summary.join(", ") + ")");
    if (!label.isEmpty())
        p.changes << QStringLiteral("Label it \"%1\", which makes it available as %2").arg(label, labelPath);
    p.steps.push_back({"Create the filesystem", argv, false});
    if (!mp.isEmpty()) {
        p.changes << QStringLiteral("Mount it at %1").arg(mp);
        appendMountSteps(t, fs, "/dev/" + n.name, mp, false, "Mount the new filesystem", p);
    }
    if (atBoot) {
        QString how;
        const QString device = deviceAfterFormat(t, n, labelPath, &how);
        appendFstabStep(n, bootEntry(fs, device, mp, QStringLiteral("rw"), p), how, p);
    } else {
        p.changes << "/etc/fstab is not changed";
    }
}

QString fsToolObstacle(const Topology &t, const Node &n, const QString &capability)
{
    const QString missing = missingCapability(t, capability);
    if (!missing.isEmpty())
        return "Not available on this system. " + missing;
    const QStringList mounted = mountsOf(t, n.id);
    if (!mounted.isEmpty())
        return QStringLiteral("Unmount %1 first; a mounted filesystem cannot be checked or resized safely.").arg(names(t, mounted).join(", "));
    return {};
}

// How each filesystem is checked and repaired. An empty command means that
// mode does not exist for that filesystem.
struct Checker {
    const char *fs, *capability, *title;
    QStringList check, safe, all;
    QVector<int> ok;   // exit statuses, besides 0, that mean the repair worked
    const char *note;  // shown with any repair
};
static const Checker *checkerFor(const QString &fs)
{
    static const QVector<Checker> table{
        {"ufs", "fs.ufs", "UFS", {"fsck_ffs", "-n"}, {"fsck_ffs", "-f", "-p"}, {"fsck_ffs", "-f", "-y"}, {}, ""},
        {"msdosfs", "fs.msdosfs", "FAT", {"fsck_msdosfs", "-n"}, {"fsck_msdosfs", "-p"}, {"fsck_msdosfs", "-y"}, {}, ""},
        {"ext2fs", "fs.ext.tools", "ext", {"e2fsck", "-f", "-n"}, {"e2fsck", "-f", "-p"}, {"e2fsck", "-f", "-y"}, {1, 2}, ""},
        {"ntfs", "fs.ntfs", "NTFS", {"ntfsfix", "-n"}, {"ntfsfix"}, {}, {},
         "ntfsfix is not chkdsk. It repairs a few common inconsistencies and marks the volume so that Windows runs a full check the next time it starts."},
        {"exfat", "fs.exfat.tools", "exFAT", {"exfatfsck", "-n"}, {"exfatfsck", "-p"}, {"exfatfsck", "-y"}, {}, ""},
    };
    for (const Checker &c : table)
        if (fs == c.fs)
            return &c;
    return nullptr;
}

void planFsCheck(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    const QString mode = params.value("mode").toString(QStringLiteral("check only"));
    const Checker *c = isProvider(n) ? checkerFor(contentOf(t, n.id)) : nullptr;
    p.title = QStringLiteral("%1 the %2filesystem on %3").arg(mode == "check only" ? "Check" : "Repair", c ? QString(c->title) + " " : QString(), n.name);
    if (!c) {
        p.blockers << "There is no filesystem STORM can check on this device.";
        return;
    }
    const QString why = fsToolObstacle(t, n, c->capability);
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    const QString dev = "/dev/" + n.name;
    const QStringList command = mode == "check only" ? c->check : mode == "repair safely" ? c->safe : mode == "repair everything" ? c->all : QStringList();
    if (command.isEmpty() && (mode == "repair safely" || mode == "repair everything")) {
        p.blockers << QStringLiteral("'%1' is not available for %2 filesystems.").arg(mode, c->title);
        return;
    }
    if (mode != "check only" && *c->note)
        p.warnings << c->note;
    if (mode == "check only") {
        describeBacking(t, n.id, p);
        p.changes << "Nothing is changed";
        p.changes << "If problems are found, the job is reported as failed and its output lists them";
        p.steps.push_back({"Check the filesystem without changing it", command + QStringList{dev}, true});
    } else if (mode == "repair safely") {
        p.danger = Danger::Caution;
        describeBacking(t, n.id, p);
        p.blockers << inUseReasons(t, n);
        p.changes << "Fix the problems that can be fixed without any risk to data";
        p.changes << "Stop without changing anything further if a problem needs a decision";
        p.steps.push_back({"Repair the filesystem (safe fixes only)", command + QStringList{dev}, false, {}, {}, {}, c->ok});
    } else if (mode == "repair everything") {
        guardDestructive(t, n, p);
        p.warnings << "This answers yes to every repair the checker proposes. Damaged files and directories can be removed or moved to lost+found.";
        p.changes << "Repair every problem found, discarding data where that is the only way to make the filesystem consistent";
        p.steps.push_back({"Repair the filesystem (all fixes)", command + QStringList{dev}, false, {}, {}, {}, c->ok});
    } else {
        p.blockers << "Choose check only, repair safely or repair everything.";
    }
    if (!p.blockers.isEmpty()) {
        p.steps.clear();
        p.changes.clear();
    }
}

void planExtResize(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Resize the ext filesystem on %1").arg(n.name);
    p.danger = Danger::Caution;
    if (!isProvider(n) || contentOf(t, n.id) != "ext2fs") {
        p.blockers << "There is no ext2/3/4 filesystem on this device.";
        return;
    }
    const QString why = fsToolObstacle(t, n, "fs.ext.tools");
    if (!why.isEmpty()) {
        p.blockers << why;
        return;
    }
    describeBacking(t, n.id, p);
    p.blockers << inUseReasons(t, n);
    p.facts.push_back({"Size of " + n.name, humanSize(n.num("size"))});
    const QString sizeText = params.value("size").toString().trimmed();
    QStringList argv{"resize2fs", "/dev/" + n.name};
    if (sizeText.isEmpty()) {
        p.changes << QStringLiteral("Grow the filesystem to fill %1 (%2)").arg(n.name, humanSize(n.num("size")));
    } else {
        const qint64 bytes = parseSize(sizeText);
        if (bytes < 0)
            p.blockers << QStringLiteral("Give the size as a number with a unit, such as 512M or 20G, or leave it empty to fill %1.").arg(n.name);
        else if (bytes > n.num("size"))
            p.blockers << QStringLiteral("%1 is only %2. Grow the partition first.").arg(n.name, humanSize(n.num("size")));
        argv << QStringLiteral("%1K").arg(bytes / 1024);
        p.changes << QStringLiteral("Resize the filesystem to %1").arg(humanSize(bytes));
        p.warnings << "If this makes the filesystem smaller, resize2fs moves data out of the way first and refuses if it does not fit. "
                      "The partition itself is not resized.";
    }
    if (!p.blockers.isEmpty()) {
        p.changes.clear();
        return;
    }
    p.changes << "The filesystem is checked first; if it has problems that cannot be fixed safely, it is not resized";
    p.steps.push_back({"Check the filesystem first", {"e2fsck", "-f", "-p", "/dev/" + n.name}, false, {}, {}, {}, {1, 2}});
    p.steps.push_back({"Resize the filesystem", argv, false});
}

QStringList activeSwap(const Topology &t, const Node &n)
{
    QStringList out;
    QStringList all = t.allAbove(n.id);
    for (const QString &id : all)
        if (t.node(id)->kind == "swap")
            out << id;
    return out;
}

QString swapOnObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 holds a partition table. Use one of its partitions.").arg(n.name);
    if (!activeSwap(t, n).isEmpty())
        return QStringLiteral("%1 is already in use as swap.").arg(n.name);
    return inUseReasons(t, n).value(0);
}

void planSwapOn(const Topology &t, const Node &n, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("Use %1 as swap").arg(n.name);
    if (!isProvider(n) || n.kind == "label") {
        p.blockers << "Choose the disk or partition itself.";
        return;
    }
    if (hasTable(n) || !activeSwap(t, n).isEmpty()) {
        p.blockers << swapOnObstacle(t, n);
        return;
    }
    guardDestructive(t, n, p);
    if (n.kind == "partition" && n.str("type") != "freebsd-swap")
        p.warnings << QStringLiteral("The partition type of %1 is %2. Change it to freebsd-swap so other tools recognise it.").arg(n.name, n.str("type"));
    const QStringList have = fstabOf(t, n.id);
    const bool listedAsSwap = !have.isEmpty() && t.node(have.first())->str("fstype") == "swap";
    const bool atBoot = params.value("fstab").toBool(true) && !listedAsSwap;
    if (atBoot && !have.isEmpty())
        p.blockers << QStringLiteral("%1 is already listed in /etc/fstab (%2); remove that entry first.").arg(n.name, names(t, have).join(", "));
    if (!p.blockers.isEmpty())
        return;
    p.changes << QStringLiteral("Start swapping to %1. Whatever is stored on it now is overwritten as the system uses it").arg(n.name);
    p.steps.push_back({"Turn swap on", {"swapon", "/dev/" + n.name}, true});
    if (atBoot) {
        QString how;
        FstabEntry e;
        e.device = deviceAfterFormat(t, n, {}, &how);
        e.mountpoint = "none";
        e.fstype = "swap";
        e.options = "sw";
        appendFstabStep(n, e, how, p);
    } else {
        p.changes << (listedAsSwap ? "/etc/fstab already lists it as swap and is not changed" : "/etc/fstab is not changed: this lasts until the next restart");
    }
}

void planSwapOff(const Topology &t, const Node &n, Plan &p)
{
    p.title = QStringLiteral("Stop using %1 as swap").arg(n.name);
    p.danger = Danger::Caution;
    const QStringList active = n.kind == "swap" ? QStringList{n.id} : activeSwap(t, n);
    if (active.isEmpty()) {
        p.blockers << QStringLiteral("%1 is not in use as swap.").arg(n.name);
        return;
    }
    describeBacking(t, n.id, p);
    p.warnings << "Everything swapped out to this device has to fit back into memory. If it does not, the command fails and swap stays on.";
    if (t.ofKind("swap").size() == 1)
        p.warnings << "This is the only swap device. Without swap the system cannot save a crash dump and may kill processes when memory runs out.";
    p.changes << QStringLiteral("Stop swapping to %1").arg(t.node(active.first())->name);
    p.changes << "/etc/fstab is not changed: if the device is listed there, swap comes back at the next restart";
    for (const QString &s : active)
        p.steps.push_back({"Turn swap off", {"swapoff", "/dev/" + t.node(s)->name}, true});
}

void formatActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (!isProvider(n) || n.kind == "label")
        return;
    const QStringList swapping = activeSwap(t, n);
    if (!swapping.isEmpty())
        out.push_back({"swap.off", n.id, "Turn swap off", true, {}, {}});
    if (const Checker *c = checkerFor(contentOf(t, n.id))) {
        const QString why = fsToolObstacle(t, n, c->capability);
        QStringList modes{"check only"};
        if (!c->safe.isEmpty()) modes << "repair safely";
        if (!c->all.isEmpty()) modes << "repair everything";
        out.push_back({"fs.check", n.id, QStringLiteral("Check or repair %1 filesystem").arg(c->title), why.isEmpty(), why,
                       {{"mode", "What to do", "choice", "check only", modes}}});
    }
    if (contentOf(t, n.id) == "ext2fs") {
        const QString why = fsToolObstacle(t, n, "fs.ext.tools");
        out.push_back({"ext.resize", n.id, "Resize ext filesystem", why.isEmpty(), why,
                       {{"size", QStringLiteral("New size (e.g. 20G; empty = fill %1)").arg(n.name), "string", ""}}});
    }
    if (hasTable(n))
        return;  // format the partitions, not the device holding them
    bool solidState = false;
    for (const QString &d : rootDisks(t, n.id))
        solidState = solidState || t.node(d)->str("rotationrate") == "0";
    const ParamSpec mountpoint{"mountpoint", "Mount it now at (optional, existing directory)", "string", ""};
    const ParamSpec atBoot{"fstab", "Also mount it there at every boot (adds to /etc/fstab)", "bool", false};
    for (const Format &f : kFormats) {
        const QString why = formatObstacle(t, n, f.capability);
        QVector<ParamSpec> params;
        if (QString(f.fs) == "ufs")
            params = {{"label", "Label (optional)", "string", ""},
                      {"journal", "Soft updates journaling (recommended)", "bool", true},
                      {"softupdates", "Soft updates", "bool", true},
                      {"trim", "Enable TRIM (for SSDs)", "bool", solidState}};
        else if (QString(f.fs) == "msdosfs")
            params = {{"label", "Label (optional, capitals and digits, up to 11)", "string", ""},
                      {"fattype", "FAT size", "choice", n.str("type") == "efi" && n.num("size") >= (qint64(64) << 20) ? "32" : "auto",
                       {"auto", "12", "16", "32"}}};
        else if (QString(f.fs) == "ntfs")
            params = {{"label", "Label (optional, up to 32 characters)", "string", ""},
                      {"quick", "Quick format (do not zero the device or scan for bad sectors)", "bool", true}};
        else if (QString(f.fs) == "exfat")
            params = {{"label", "Label (optional, up to 15 characters)", "string", ""}};
        else
            params = {{"label", "Label (optional, up to 16 characters)", "string", ""},
                      {"version", "Version", "choice", "ext4", {"ext2", "ext3", "ext4"}},
                      {"compatible", "Only use features FreeBSD can mount read-write (recommended)", "bool", true}};
        params << mountpoint << atBoot;
        out.push_back({f.op, n.id, QStringLiteral("Format as %1").arg(f.title), why.isEmpty(), why, params});
    }
    if (swapping.isEmpty()) {
        const QString why = swapOnObstacle(t, n);
        out.push_back({"swap.on", n.id, "Use as swap", why.isEmpty(), why,
                       {{"fstab", "Also use it as swap at every boot (adds to /etc/fstab)", "bool", true}}});
    }
}

}  // namespace planning
}  // namespace storm
