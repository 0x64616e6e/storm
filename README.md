# STORM

A storage manager for FreeBSD: explore the storage topology, plan an
operation, inspect its consequences, then execute it through a privileged
backend.

Two programs share one core library:

- **`stormd`** — the privileged service. Discovers storage, builds the
  topology graph, plans and validates operations, runs jobs, writes the audit
  journal.
- **`storm`** — the Qt 6 Widgets GUI. Unprivileged; it never runs a storage
  command itself. Without `stormd` it falls back to a read-only local view.

## Build

Needs Qt 6 (`pkg install qt6-base`) and the base compiler.

    mkdir build && cd build
    qmake6 ../storm.pro && make -j$(sysctl -n hw.ncpu)
    ./tests/tst_core

## Run

    # as root
    build/src/stormd/stormd [--read-group operator] [--admin-group <group>]
    # as your user
    build/src/storm/storm

By default only root may execute plans; members of `--read-group` may connect
and look. `--admin-group` names a group that may also execute. Authorisation is
decided by `stormd` from the socket's peer credentials.

For development, both run unprivileged against a private socket (discovery is
then limited and commands fail with permission errors):

    stormd --socket /tmp/s.sock --journal /tmp/audit.jsonl &
    storm --socket /tmp/s.sock

`etc/rc.d/stormd` is an rc script that expects the binary in
`/usr/local/sbin`.

## Layout

| Path | Contents |
| --- | --- |
| `src/core/topology.*` | The graph: nodes, "built on" edges, fingerprints |
| `src/core/build.*` | Pure construction of the graph from raw inputs (GEOM XML, mounts, ZFS, CAM, health) |
| `src/core/collect.*` | Reads those raw inputs from the running system |
| `src/core/layout.*` | Partition layout with free space, alignment, topology warnings |
| `src/core/plan.*` | Plan format, action list, dispatch, revalidation |
| `src/core/plan_*.cpp` | The operations, one file per area: mount and fstab, ZFS, partitions, filesystems, maintenance, TRIM, devices, boot, ZFS pools, their devices and upkeep, datasets, properties and snapshots, GEOM labels, GELI, GEOM arrays, multipath |
| `src/core/ext.*` | Which ext2/3/4 feature flags FreeBSD's driver accepts, from the kernel source |
| `src/core/holders.*` | What is using a mounted filesystem: processes, memory disks, jails, NFS exports |
| `src/core/fstab.*` | `/etc/fstab` as an editable document that preserves untouched lines |
| `src/core/capabilities.*` | Optional tools and drivers, with install hints |
| `src/core/engine.*`, `watcher.*` | Background discovery, devd and mount-table events |
| `src/core/protocol.h` | Wire protocol (versioned JSON lines over a Unix socket) |
| `src/stormd/` | Service, authorisation, job scheduler, audit journal |
| `src/storm/` | GUI |
| `tests/` | Tests for everything that does not need a real disk |

## Safety model

- Every mutation is a **plan** produced by `stormd`. The client executes a plan
  by id; it cannot submit commands.
- Before the first command of a job runs, `stormd` rediscovers the system and
  re-derives the plan. If device identity (serial, size, partition geometry),
  the stack underneath the target, the set of affected objects or the commands
  differ from what was reviewed, the job is refused.
- Jobs lock their target and the disks and pools under it; overlapping jobs
  run one after another.
- Commands are argument vectors run with a fixed tool search path and a clean
  environment. There is no shell.
- Secrets such as passphrases are asked for when a plan is executed, written to
  the command on standard input, and kept nowhere: not in the plan, the job
  record or the audit journal, and scrubbed from captured output.
- A job is not accepted unless its submission can be written to the audit
  journal (`/var/log/storm/audit.jsonl`), which records user, arguments, exit
  status, output and timestamps.

## What exists today

Read-only: disks, partitions and free space, GEOM labels and stacked GEOM
classes, ZFS pools / vdevs / datasets / snapshots / clones, dataset properties
with their source, mounts, swap, health (smartctl or nvmecontrol), capability
detection, warnings.

Operations:

- **Mounting:** mount and unmount, including NTFS and exFAT through FUSE.
  Unmount shows what is using the filesystem and has whole-tree and forced
  variants.
- **/etc/fstab:** add, change and remove entries, with the exact lines shown first.
- **Partition tables:** create (GPT, MBR, BSD), destroy, save, restore a saved
  one, repair a corrupt one.
- **Partitions:** add in free space, delete, resize, change type or label, set
  boot attributes, install BIOS boot code, copy the FreeBSD UEFI loader onto a
  mounted EFI system partition.
- **Filesystems:** format as UFS, FAT, ext2/3/4, NTFS or exFAT, optionally
  mounting and adding to fstab in the same plan; check and repair all five;
  resize ext; grow and tune UFS; change labels.
- **Swap:** on and off.
- **GEOM labels:** give a device a glabel label, rename it, remove it.
- **GELI encryption:** set up a device with a passphrase, a key file or both;
  unlock and lock it; change its key; save and restore its metadata; choose
  whether it is unlocked at boot; destroy its keys.
- **GEOM arrays:** create a gmirror, gstripe or gconcat and destroy it; add,
  remove and rebuild mirror members; forget missing ones. A multipath device is
  shown as one disk with its paths, which can be failed, restored and switched.
- **TRIM:** discard a whole provider, a free region of a partition table, or
  the free space inside UFS.
- **Devices:** look for new ones, re-read size, spin down and up, eject.
- **ZFS pools:** create (stripe, mirror, striped mirrors, raidz1-3), import
  (including destroyed pools), export, rename, destroy; start, pause, resume
  and stop a scrub, with an estimate of the time left; TRIM free space; change
  pool properties; enable new features; install BIOS boot code on every disk
  of the pool in one go.
- **ZFS pool devices:** take offline and bring online, clear error counters,
  replace, attach and detach mirror members, add data, log, cache, special and
  spare devices, remove log, cache and spare devices, and remove a single
  disk or mirror that holds data where ZFS can move that data elsewhere.
- **ZFS datasets:** create filesystems and volumes, rename and move, promote
  clones, destroy; change any property or reset it to its inherited value;
  create snapshots (optionally recursive); create encrypted datasets, unlock and
  lock them, change their passphrase.
- **ZFS snapshots:** roll back, clone, hold and release, destroy one, a range,
  or the same name on all datasets below, with the space ZFS says it would free.

The GUI can cancel jobs and browse the audit history. A running job shows the
step it is on, how long it has been going and the last line the tool printed;
when a long job ends, the desktop is notified.

Not implemented yet:
creating multipath devices, whole-device sanitize, firmware (UEFI) boot entries,
write-cache control and a visual builder for pool layouts.

## License

BSD 2-Clause; see [LICENSE](LICENSE).
