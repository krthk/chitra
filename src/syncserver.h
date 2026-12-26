// The library's running `chitra-sync` server (docs/sync-protocol.md), asked without being its
// client: what goes on, and to end. Never starts one. Blocks; not for a running window's GUI thread.

#pragma once

#include <QJsonObject>
#include <QProcessEnvironment>
#include <QString>

#include <optional>

#include "processfd.h"

namespace chitra::syncserver {

// Connected to the library's server, which is this user's process; -1 when none listens (or another
// user's process does). *process, if given, gets a pidfd of it. nonBlocking: also the connect, which
// then fails when the server has more clients waiting than it takes.
Fd connect(const QString &dataDir, Fd *process = nullptr, bool nonBlocking = false);

// What the server of the library in dataDir answers; nullopt when none runs. Empty when it gave
// no answer, as one from before an update might.
std::optional<QJsonObject> report(const QString &dataDir);

// Whether a sync reads the photos' changes or is about to, or a server is being started, as for one. Not
// during the passes that follow: a read then has to ask. Waits for neither.
bool isSyncing(const QString &dataDir);

// Whether one has the library, also as it starts or ends.
bool isRunning(const QString &dataDir);

// Whether one answers, has the library or is being started: of any version, also one from before an update.
bool isAtWork(const QString &dataDir);

// What `chitra-sync start` and `sync` run with: this one's, and CHITRA_COMMIT, the commit of this build,
// which the server's recording names it by (the app and the server it starts are of one build).
QProcessEnvironment environment();

enum class Stop {
    NotRunning,
    Stopped, // the process has gone, or at least let go of the library's lock
    AppOpen, // it serves the Chitra window: nothing was changed
    Failed,  // it is still there
};
// insist: also with SIGTERM, for a server that doesn't know the request (from before an update). Not
// when a user asks: such a server can't say whether it serves an open window.
Stop stop(const QString &dataDir, bool insist = false);

} // namespace chitra::syncserver
