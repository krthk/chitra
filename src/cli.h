// Headless CLI dispatch for commands that run without a window (probe, help, version).

#pragma once

#include <QString>
#include <QStringList>

namespace cli {

// Returns true when argv invokes a headless CLI command rather than the GUI window.
bool isCliInvocation(int argc, char *argv[]);

// Locates the chitra-sync sidecar executable near appDir or on PATH.
QString findSyncExecutable(const QString &appDir);

// How to start this program later: the `chitra` on PATH if it is this binary, since an update moves
// the file behind that link; else the binary itself.
QString ownPath();

// Runs the CLI command and returns its process exit code.
int run(int argc, char *argv[]);

} // namespace cli
