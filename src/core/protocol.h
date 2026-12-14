// storm <-> stormd wire protocol: one compact JSON object per line over a
// Unix-domain stream socket.
//
//   request   {"v":1,"id":7,"method":"topology.get","params":{}}
//   response  {"v":1,"id":7,"result":{...}}  |  {"v":1,"id":7,"error":{"code":"...","message":"..."}}
//   event     {"v":1,"event":"topology.changed","data":{...}}
//
// Methods: hello, topology.get, capabilities.get, zfs.properties,
//          plan.create, plan.execute, jobs.list, jobs.cancel, audit.list
// Events:  topology.changed, jobs.changed
#pragma once

#include <QString>

namespace storm {

constexpr int kProtocolVersion = 1;
constexpr int kMaxRequestBytes = 1 << 20;
inline QString defaultSocketPath() { return QStringLiteral("/var/run/stormd.sock"); }
inline QString defaultJournalPath() { return QStringLiteral("/var/log/storm/audit.jsonl"); }

}  // namespace storm
