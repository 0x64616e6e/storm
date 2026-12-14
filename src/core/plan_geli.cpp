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
        p.secrets.push_back({"passphrase", QStringLiteral("New passphrase for %1").arg(n.name), true});
        p.changes << QStringLiteral("Set up %1 for encryption with AES-XTS and a 256-bit key; everything on it now becomes unreadable").arg(n.name);
        p.changes << QStringLiteral("Unlock it, so that it appears as /dev/%1.eli, ready for a filesystem or a pool").arg(n.name);
        p.changes << QStringLiteral("geli saves a copy of the encryption metadata as /var/backups/%1.eli").arg(QString(n.name).replace('/', '_'));
        p.warnings << "Without the passphrase the data cannot be recovered by anyone, by any means. STORM does not store it.";
        p.warnings << "The device is not unlocked automatically at boot. That is set up separately (geli_devices in /etc/rc.conf), "
                      "and means typing the passphrase on the console at every start.";
        p.warnings << "Keep a copy of the metadata backup somewhere else: if the last sector of the device is damaged, it is the only way back in.";
        p.steps.push_back({"Set up encryption", {"geli", "init", "-s", sector, "-e", "AES-XTS", "-l", "256", "-J", "-", n.name},
                           false, {}, {}, {}, {}, "passphrase"});
        p.steps.push_back({"Unlock the new device", {"geli", "attach", "-j", "-", n.name}, true, {}, {}, {}, {}, "passphrase"});
    } else if (op == "geli.attach") {
        p.title = QStringLiteral("Unlock %1").arg(n.name);
        if (attached(t, n))
            p.blockers << QStringLiteral("%1 is already unlocked as %2.").arg(n.name, attached(t, n)->name);
        else if (contentOf(t, n.id) != "geli")
            p.blockers << QStringLiteral("%1 does not look like a GELI device.").arg(n.name);
        describeBacking(t, n.id, p);
        if (!p.blockers.isEmpty())
            return;
        p.secrets.push_back({"passphrase", QStringLiteral("Passphrase for %1").arg(n.name), false});
        p.changes << QStringLiteral("Unlock %1; its contents appear as /dev/%1.eli until it is locked or the system restarts").arg(n.name);
        p.warnings << "A wrong passphrase makes the job fail; nothing is changed and you can try again.";
        p.steps.push_back({"Unlock the device", {"geli", "attach", "-j", "-", n.name}, true, {}, {}, {}, {}, "passphrase"});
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
    if (contentOf(t, n.id) == "geli" || attached(t, n)) {
        if (!attached(t, n))
            out.push_back({"geli.attach", n.id, "Unlock with passphrase", cap.isEmpty(), cap, {}});
        Action kill{"geli.kill", n.id, "Destroy encryption keys", cap.isEmpty(), cap, {}};
        kill.advanced = true;
        out.push_back(kill);
    } else if (!hasTable(n)) {
        const QString why = initObstacle(t, n);
        Action init{"geli.init", n.id, "Encrypt with GELI", why.isEmpty(), why,
                    {{"sectorsize", "Sector size of the encrypted device", "choice", "4096", {"4096", "512"}}}};
        init.advanced = true;
        out.push_back(init);
    }
}

}  // namespace planning
}  // namespace storm
