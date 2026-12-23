// How the image index worker (share/index/chitra_index.py) is started, for the command line
// (cliindex.cpp) and the search field (SearchController). Its contract is in docs/architecture.md, "Image index".

#pragma once

#include <QString>
#include <QStringList>

class QProcess;

namespace chitra::indexworker {

struct Command {
    enum class Problem { None, NoScript, NoUv };
    Problem problem = Problem::None;
    QString program;
    QStringList arguments;
};

// `arguments` (the worker's command and its options) for the library in these folders. offline: uv
// never downloads, not even a runtime that was cleaned from its cache.
Command command(const QStringList &arguments, const QString &dataDir, const QString &cacheDir, bool offline);

// Sets the program and everything else about the process but its output. The worker gets a
// session of its own, and SIGTERM when the thread that starts it ends.
void prepare(QProcess &worker, const Command &command);

// False when nothing was ever indexed: there is no point in starting the worker to ask.
bool hasIndex(const QString &dataDir);

} // namespace chitra::indexworker
