// The image index goes on after the window has closed (#641): `chitra index-after-close`, a process of
// its own that the app starts as it quits when photos wait. It runs AutoIndex, as the app does, until
// that rests, and is gone. The app ends it as it starts, and goes on itself.
//
// It holds a lock on index-after-close.lock beside the catalog while it runs, and says there how far
// it is. The kernel knows who holds the lock, so nobody has to believe a process id in a file.

#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <optional>

#include "backendoptions.h"
#include "config.h"

namespace chitra::indexafterclose {

// The user's settings as they are on disk now, if they and the state of the library let it.
std::optional<config::Values> allowed(const BackendOptions &options);
// Starts it, detached, and waits until it holds the lock: then whoever comes next sees it. `program`: this one.
void start(const QStringList &program);
// The same after a command's sync, unless the window is open or nothing waits that it may do something about.
void startAfterSync(const BackendOptions &options);
// The same for a sync that a command leaves running (#759): it waits for that to end (cli::waitForSync()), then looks
// as startAfterSync() does, the window too. Started only when the settings allow a run, which blocks on nothing, and
// not waited for: a second one finds the lock taken and ends. starter: the `chitra-sync sync` that asks for the sync, or 0.
void startWhenSynced(const BackendOptions &options, qint64 starter);
// Is it: returns the exit code once nothing is left that it may do. args: its command line, with
// `--after-sync <starter>` as startWhenSynced() starts it.
int run(const QStringList &args);

// How far it is ("phase", "done", "total", as IndexJob::progress()); nullopt when none runs. Its "phase" is
// "sync" while it waits for that (#759).
std::optional<QJsonObject> report(const QString &dataDir);

enum class Stop { NotRunning, Stopped, Failed };
// Ends it and waits until its processes are gone; what is done is kept. Blocks for a few seconds.
Stop stop(const QString &dataDir);

} // namespace chitra::indexafterclose
