// Headless CLI dispatch for commands that run without a window (probe, help, version).

#pragma once

#include <QString>
#include <QStringList>

namespace cli {

// Returns true when argv invokes a headless CLI command rather than the GUI window.
bool isCliInvocation(int argc, char *argv[]);

// Locates the chitra-sync sidecar executable near appDir or on PATH.
QString findSyncExecutable(const QString &appDir);

// Runs the CLI command and returns its process exit code.
int run(int argc, char *argv[]);

} // namespace cli
