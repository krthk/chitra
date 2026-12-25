// The library's running `chitra-sync` server (docs/sync-protocol.md), asked without being its
// client: what goes on, and to end. Never starts one. Blocks; not for a running window's GUI thread.

#pragma once

#include <QJsonObject>
#include <QString>

#include <optional>

namespace chitra::syncserver {

// What the server of the library in dataDir answers; nullopt when none runs. Empty when it gave
// no answer, as one from before an update might.
std::optional<QJsonObject> report(const QString &dataDir);

enum class Stop {
    NotRunning,
    Stopped, // the process has gone, and with it its lock
    AppOpen, // it serves the Chitra window: nothing was changed
    Failed,  // it is still there
};
Stop stop(const QString &dataDir);

} // namespace chitra::syncserver
