// GELI disk encryption: set up a provider, unlock it, lock it, and destroy
// its keys. The passphrase is a plan secret: asked for at execution, written
// to geli's standard input, and stored nowhere.
#include "plan_p.h"

namespace storm {
namespace planning {

namespace {

// The unlocked (.eli) device on top of a provider, if it is attached.
const Node *attached(const Topology &t, const Node &n)
{
    for (const QString &a : t.above(n.id))
        if (t.node(a)->kind == "geom" && t.node(a)->str("class") == "ELI")
            return t.node(a);
    return nullptr;
}

bool isEli(const Node &n) { return n.kind == "geom" && n.str("class") == "ELI"; }

QString capability(const Topology &t)
{
    const QString missing = missingCapability(t, "geom.eli");
    return missing.isEmpty() ? QString() : "Not available on this system. " + missing;
}

QString initObstacle(const Topology &t, const Node &n)
{
    if (hasTable(n))
        return QStringLiteral("%1 holds a partition table. Encrypt one of its partitions, or destroy the table first.").arg(n.name);
    if (contentOf(t, n.id) == "geli")
        return QStringLiteral("%1 is already set up for GELI. Unlock it instead, or destroy its keys first.").arg(n.name);
    const QString cap = capability(t);
    return cap.isEmpty() ? inUseReasons(t, n).value(0) : cap;
}

// What a key is made of: a passphrase, a key file on this machine, or both.
struct KeyParts {
    bool passphrase = true;
    QString file;
    QStringList args, newArgs;  // for attach (-j/-k/-p) and for init and setkey (-J/-K/-P)
    QString secret;             // name of the secret written to stdin, when there is a passphrase
};

KeyParts keyParts(const QJsonObject &params, Plan &p)
{
    KeyParts k;
    k.passphrase = params.value("passphrase").toBool(true);
    k.file = params.value("keyfile").toString().trimmed();
    static const QRegularExpression okPath(QStringLiteral("^/[^\\x00-\\x1f]*[^/\\x00-\\x1f]$"));
    if (!k.file.isEmpty() && (!okPath.match(k.file).hasMatch() || k.file.contains("/../") || k.file == "-"))
        p.blockers << "The key file must be given as an absolute path to a file on this machine.";
    else if (!k.passphrase && k.file.isEmpty())
        p.blockers << "A key needs a passphrase, a key file, or both.";
    if (k.passphrase) {
        k.args << "-j" << "-";
        k.newArgs << "-J" << "-";
        k.secret = "passphrase";
    } else {
        k.args << "-p";
        k.newArgs << "-P";
    }
    if (!k.file.isEmpty()) {
        k.args << "-k" << k.file;
        k.newArgs << "-K" << k.file;
    }
    return k;
}

void describeKey(const KeyParts &k, Plan &p)
{
    if (k.file.isEmpty())
        return;
    p.facts.push_back({"Key file", k.file});
    p.warnings << QStringLiteral("The key file %1 is read by stormd as root. Without that exact file the device cannot be unlocked%2; STORM does not copy or store it.")
                      .arg(k.file, k.passphrase ? ", passphrase or not" : "");
    if (!k.passphrase)
        p.warnings << "With no passphrase, anyone who can read the key file can unlock the device.";
}

// Saved metadata for a device of this name, newest first.
QStringList geliBackupsFor(const Topology &t, const Node &n)
{
    QStringList out;
    for (const QString &id : t.ofKind("elibackup"))
        if (t.node(id)->str("device") == backupName(n.name))
            out << t.node(id)->name;
    std::sort(out.begin(), out.end(), std::greater<QString>());
    return out;
}

}  // namespace

void planGeli(const Topology &t, const Node &n, const QString &op, const QJsonObject &params, Plan &p)
{
    p.title = QStringLiteral("GELI on %1").arg(n.name);
    p.danger = Danger::Caution;
    const QString cap = capability(t);
    if (!cap.isEmpty()) {
        p.blockers << cap;
        return;
    }

    if (op == "geli.detach") {
        p.title = QStringLiteral("Lock %1").arg(n.name);
        if (!isEli(n)) {
            p.blockers << "Not an unlocked GELI device.";
            return;
        }
        describeBacking(t, n.id, p);
        p.blockers << inUseReasons(t, n);
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Detach %1: its contents become unreadable until it is unlocked again with the passphrase").arg(n.name);
        p.changes << "Nothing on the device is changed";
        p.steps.push_back({"Lock the device", {"geli", "detach", n.name}, true});
        return;
    }
    if (!isProvider(n) || n.kind == "label" || isEli(n)) {
        p.blockers << "Choose the disk or partition that is, or is to be, encrypted.";
        return;
    }

    if (op == "geli.init") {
        p.title = QStringLiteral("Encrypt %1 with GELI").arg(n.name);
        if (hasTable(n) || contentOf(t, n.id) == "geli") {
            p.blockers << initObstacle(t, n);
            return;
        }
        guardDestructive(t, n, p);
        const QString sector = params.value("sectorsize").toString(QStringLiteral("4096"));
        if (sector != "4096" && sector != "512")
            p.blockers << "Choose a sector size of 4096 or 512.";
        if (!p.blockers.isEmpty())
            return;
        const KeyParts key = keyParts(params, p);
        if (!p.blockers.isEmpty())
            return;
        if (key.passphrase)
            p.secrets.push_back({"passphrase", QStringLiteral("New passphrase for %1").arg(n.name), true});
        describeKey(key, p);
        p.changes << QStringLiteral("Set up %1 for encryption with AES-XTS and a 256-bit key; everything on it now becomes unreadable").arg(n.name);
        p.changes << QStringLiteral("Unlock it, so that it appears as /dev/%1.eli, ready for a filesystem or a pool").arg(n.name);
        p.changes << QStringLiteral("geli saves a copy of the encryption metadata as /var/backups/%1.eli").arg(QString(n.name).replace('/', '_'));
        p.warnings << "Without the passphrase the data cannot be recovered by anyone, by any means. STORM does not store it.";
        p.warnings << "The device is not unlocked automatically at boot. That is set up separately (geli_devices in /etc/rc.conf), "
                      "and means typing the passphrase on the console at every start.";
        p.warnings << "Keep a copy of the metadata backup somewhere else: if the last sector of the device is damaged, it is the only way back in.";
        p.steps.push_back({"Set up encryption", QStringList{"geli", "init", "-s", sector, "-e", "AES-XTS", "-l", "256"} + key.newArgs + QStringList{n.name},
                           false, {}, {}, {}, {}, key.secret});
        p.steps.push_back({"Unlock the new device", QStringList{"geli", "attach"} + key.args + QStringList{n.name}, true, {}, {}, {}, {}, key.secret});
    } else if (op == "geli.attach") {
        p.title = QStringLiteral("Unlock %1").arg(n.name);
        if (attached(t, n))
            p.blockers << QStringLiteral("%1 is already unlocked as %2.").arg(n.name, attached(t, n)->name);
        else if (contentOf(t, n.id) != "geli")
            p.blockers << QStringLiteral("%1 does not look like a GELI device.").arg(n.name);
        describeBacking(t, n.id, p);
        if (!p.blockers.isEmpty())
            return;
        const KeyParts key = keyParts(params, p);
        if (!p.blockers.isEmpty())
            return;
        if (key.passphrase)
            p.secrets.push_back({"passphrase", QStringLiteral("Passphrase for %1").arg(n.name), false});
        describeKey(key, p);
        p.changes << QStringLiteral("Unlock %1; its contents appear as /dev/%1.eli until it is locked or the system restarts").arg(n.name);
        p.warnings << "A wrong passphrase or key file makes the job fail; nothing is changed and you can try again.";
        p.steps.push_back({"Unlock the device", QStringList{"geli", "attach"} + key.args + QStringList{n.name}, true, {}, {}, {}, {}, key.secret});
    } else if (op == "geli.setkey") {
        p.title = QStringLiteral("Change the passphrase of %1").arg(n.name);
        if (!attached(t, n)) {
            p.blockers << (contentOf(t, n.id) == "geli" ? QStringLiteral("Unlock %1 first. An unlocked device proves the current passphrase is known, so only the new one is asked for.").arg(n.name)
                                                        : QStringLiteral("%1 does not look like a GELI device.").arg(n.name));
            return;
        }
        describeBacking(t, n.id, p);
        const KeyParts key = keyParts(params, p);
        if (!p.blockers.isEmpty())
            return;
        if (key.passphrase)
            p.secrets.push_back({"passphrase", QStringLiteral("New passphrase for %1").arg(n.name), true});
        describeKey(key, p);
        p.changes << QStringLiteral("Replace the key that unlocked %1 with one made from the new passphrase%2; the old one stops working").arg(n.name, key.file.isEmpty() ? "" : " and key file");
        p.changes << "The data on the device is not touched and stays unlocked";
        p.changes << QStringLiteral("geli updates its own copy of the metadata under /var/backups only when a device is set up, so that copy keeps the old passphrase");
        p.warnings << "Metadata saved before this change still opens the device with the old passphrase. If the old passphrase is "
                      "compromised, destroy those copies and save the metadata again.";
        p.warnings << "Without the new passphrase the data cannot be recovered by anyone. STORM does not store it.";
        p.steps.push_back({"Change the key", QStringList{"geli", "setkey"} + key.newArgs + QStringList{n.name}, false, {}, {}, {}, {}, key.secret});
    } else if (op == "geli.backup") {
        p.title = QStringLiteral("Save the encryption metadata of %1").arg(n.name);
        p.danger = Danger::Routine;
        if (contentOf(t, n.id) != "geli" && !attached(t, n)) {
            p.blockers << QStringLiteral("%1 does not look like a GELI device.").arg(n.name);
            return;
        }
        describeBacking(t, n.id, p);
        p.changes << QStringLiteral("Save a copy of the encryption metadata of %1 with stormd's saved files; nothing on the device is changed").arg(n.name);
        p.changes << "The metadata holds the keys, themselves encrypted with the passphrase. It is what gets the data back if the end of the device is damaged";
        p.warnings << "The copy opens the device with the passphrase in force now, even after the passphrase is changed or the keys are destroyed. Keep it as safe as the passphrase.";
        p.warnings << "A copy on this same machine does not help if the machine is lost. Keep another somewhere else.";
        p.steps.push_back({"Save the metadata", {"geli", "backup", n.name, kSaveMarker}, true, "geli-backup-" + backupName(n.name) + ".eli"});
    } else if (op == "geli.restore") {
        p.title = QStringLiteral("Restore the encryption metadata of %1").arg(n.name);
        const QStringList saved = geliBackupsFor(t, n);
        const QString file = params.value("backup").toString(saved.value(0));
        if (saved.isEmpty())
            p.blockers << QStringLiteral("No saved metadata for a device called %1.").arg(n.name);
        else if (!saved.contains(file))
            p.blockers << "Choose one of the saved copies.";
        else if (attached(t, n))
            p.blockers << QStringLiteral("%1 is unlocked as %2. Lock it first.").arg(n.name, attached(t, n)->name);
        if (!p.blockers.isEmpty())
            return;
        guardDestructive(t, n, p);
        if (!p.blockers.isEmpty())
            return;
        p.facts.push_back({"Saved copy", QStringLiteral("%1, taken %2").arg(file, t.node("elibackup:" + file)->str("taken"))});
        p.changes << QStringLiteral("Write the saved metadata over the last sector of %1").arg(n.name);
        p.changes << "The device then opens with the passphrase that was in force when the copy was taken; the present one, if different, stops working";
        p.changes << "geli refuses if the device is not the size recorded in the copy";
        p.warnings << QStringLiteral("The copy is matched to this device by its name (%1) only. If it was taken from a different device that had this name, "
                                     "the result cannot be unlocked and whatever is in the last sector is lost.").arg(n.name);
        if (contentOf(t, n.id) != "geli")
            p.warnings << QStringLiteral("%1 does not look like a GELI device now. If it holds something else, its last sector is overwritten.").arg(n.name);
        p.steps.push_back({"Restore the metadata", {"geli", "restore", kSavedMarker, n.name}, false, {}, {}, file});
    } else if (op == "geli.boot") {
        static const QStringList modes{"ask for the passphrase early, before the system starts", "unlock during startup (rc.conf)", "do not unlock at boot"};
        const QString mode = params.value("when").toString();
        p.title = QStringLiteral("Unlocking %1 at boot").arg(n.name);
        if (contentOf(t, n.id) != "geli" && !attached(t, n))
            p.blockers << QStringLiteral("%1 does not look like a GELI device.").arg(n.name);
        else if (!modes.contains(mode))
            p.blockers << "Choose when the device is to be unlocked.";
        if (!p.blockers.isEmpty())
            return;
        describeBacking(t, n.id, p);
        const QString rcName = n.name;  // rc.d/geli takes device names relative to /dev
        if (mode == modes[0]) {
            p.preview = QStringLiteral("%1 metadata\n+ BOOT flag\n\n/boot/loader.conf\n+ geom_eli_load=\"YES\"").arg(n.name);
            p.changes << QStringLiteral("Mark %1 to be unlocked by the kernel while it starts; the passphrase is asked for on the console at every boot").arg(n.name);
            p.changes << "Set geom_eli_load=\"YES\" in /boot/loader.conf so that the kernel can do this";
            p.warnings << "This only works with a passphrase typed on the console. A device that needs a key file cannot be unlocked this way.";
            p.warnings << "Until someone types the passphrase the machine waits. On a machine without a reachable console, do not use this.";
            p.steps.push_back({"Set the boot flag", {"geli", "configure", "-b", n.name}, false});
            p.steps.push_back({"Load GELI at every boot", {"sysrc", "-f", "/boot/loader.conf", "geom_eli_load=YES"}, true});
        } else if (mode == modes[1]) {
            p.preview = QStringLiteral("/etc/rc.conf\n+ geli_devices+=\"%1\"").arg(rcName);
            p.changes << QStringLiteral("Add %1 to geli_devices in /etc/rc.conf; the startup scripts unlock it and ask for the passphrase on the console").arg(rcName);
            p.changes << "The device's own metadata is not changed";
            p.warnings << "This happens after the root filesystem is mounted, so it is for data disks, not for the disk the system starts from.";
            p.warnings << "Until someone types the passphrase, startup waits at the console.";
            p.steps.push_back({"Unlock it during startup", {"sysrc", "geli_devices+=" + rcName}, true});
        } else {
            p.preview = QStringLiteral("%1 metadata\n- BOOT flag\n\n/etc/rc.conf\n- geli_devices-=\"%1\"").arg(n.name);
            p.changes << QStringLiteral("Clear the boot flag of %1 and take it out of geli_devices in /etc/rc.conf").arg(n.name);
            p.changes << "After a restart the device stays locked until it is unlocked by hand";
            p.warnings << "If the system needs this device to start (it holds the root filesystem, or /etc/fstab mounts it), the next boot will stop.";
            p.steps.push_back({"Clear the boot flag", {"geli", "configure", "-B", n.name}, false});
            p.steps.push_back({"Stop unlocking it during startup", {"sysrc", "geli_devices-=" + rcName}, true});
        }
    } else if (op == "geli.kill") {
        p.title = QStringLiteral("Destroy the encryption keys of %1").arg(n.name);
        if (contentOf(t, n.id) != "geli" && !attached(t, n)) {
            p.blockers << QStringLiteral("%1 does not look like a GELI device.").arg(n.name);
            return;
        }
        guardDestructive(t, n, p);
        // inUseReasons counts the unlocked device itself as a user; only what is on top of that matters here.
        p.blockers.clear();
        if (const Node *eli = attached(t, n))
            p.blockers << inUseReasons(t, *eli);
        if (!p.blockers.isEmpty())
            return;
        p.changes << QStringLiteral("Erase every copy of the keys from %1 and lock it").arg(n.name);
        p.changes << "The encrypted data stays on the device but can never be read again, with or without the passphrase";
        p.warnings << "The only way back is a metadata backup made earlier (geli saves one under /var/backups when a device is set up). "
                      "If you want the data gone for certain, destroy those copies too.";
        p.steps.push_back({"Destroy the keys", {"geli", "kill", n.name}, false});
    } else {
        p.blockers << QStringLiteral("Unknown operation '%1'.").arg(op);
    }
}

void geliActions(const Topology &t, const Node &n, QVector<Action> &out)
{
    if (isEli(n)) {
        const QString why = inUseReasons(t, n).value(0);
        out.push_back({"geli.detach", n.id, "Lock (detach)", why.isEmpty(), why, {}});
        return;
    }
    if (!isProvider(n) || n.kind == "label")
        return;
    const QString cap = capability(t);
    const QVector<ParamSpec> key{{"passphrase", "Use a passphrase", "bool", true},
                                 {"keyfile", "Key file on this machine (optional, absolute path)", "string", ""}};
    const QStringList saved = geliBackupsFor(t, n);
    auto restore = [&] {
        if (saved.isEmpty())
            return;
        const QString why = !cap.isEmpty() ? cap : attached(t, n) ? QStringLiteral("%1 is unlocked. Lock it first.").arg(n.name) : inUseReasons(t, n).value(0);
        Action a{"geli.restore", n.id, "Restore saved encryption metadata", why.isEmpty(), why,
                 {{"backup", "Saved copy (newest first)", "choice", saved.first(), saved}}};
        a.advanced = true;
        out.push_back(a);
    };
    if (contentOf(t, n.id) == "geli" || attached(t, n)) {
        if (!attached(t, n))
            out.push_back({"geli.attach", n.id, "Unlock", cap.isEmpty(), cap, key});
        const QString locked = !cap.isEmpty() ? cap : attached(t, n) ? QString() : QStringLiteral("Unlock %1 first.").arg(n.name);
        out.push_back({"geli.setkey", n.id, "Change the passphrase or key file", locked.isEmpty(), locked, key});
        out.push_back({"geli.backup", n.id, "Save the encryption metadata", cap.isEmpty(), cap, {}});
        Action boot{"geli.boot", n.id, "Unlock at boot…", cap.isEmpty(), cap,
                    {{"when", "When", "choice", "unlock during startup (rc.conf)",
                      {"ask for the passphrase early, before the system starts", "unlock during startup (rc.conf)", "do not unlock at boot"}}}};
        boot.advanced = true;
        out.push_back(boot);
        restore();
        Action kill{"geli.kill", n.id, "Destroy encryption keys", cap.isEmpty(), cap, {}};
        kill.advanced = true;
        out.push_back(kill);
    } else if (!hasTable(n)) {
        const QString why = initObstacle(t, n);
        QVector<ParamSpec> params{{"sectorsize", "Sector size of the encrypted device", "choice", "4096", {"4096", "512"}}};
        params += key;
        Action init{"geli.init", n.id, "Encrypt with GELI", why.isEmpty(), why, params};
        init.advanced = true;
        out.push_back(init);
        restore();
    }
}

}  // namespace planning
}  // namespace storm
