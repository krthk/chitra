// How the image index worker (share/index/chitra_index.py) is started, for the command line
// (cliindex.cpp) and the search field (SearchController). Its contract is in docs/architecture.md, "Image index".

#pragma once

#include <QString>
#include <QStringList>

class QProcess;

namespace chitra::indexworker {

// What a run downloads, as `chitra index --help` says: the models, what runs them, and what runs
// them on an NVIDIA GPU. A thumbnail is about this large; screen-size images are a few MB each.
inline constexpr qint64 kModelBytes = 795'000'000;
inline constexpr qint64 kRuntimeBytes = 380'000'000;
inline constexpr qint64 kGpuRuntimeBytes = 2'400'000'000;
inline constexpr qint64 kThumbnailBytes = 100'000;
inline constexpr qint64 kLargerImageBytes = 3'000'000; // to add up many: one can be half or twice that
// How many photos --fetch and --fetch-thumbnails download in one run, unless told otherwise.
inline constexpr int kFetchLimit = 500;
inline constexpr int kFetchThumbnailsLimit = 5000;

// "795 MB", "4.3 GB", in the user's language.
QString sized(qint64 bytes);

struct Command {
    enum class Problem { None, NoScript, NoUv };
    Problem problem = Problem::None;
    QString program;
    QStringList arguments;
};

// A file of share/ (share/chitra/ once installed): beside the binary, or in the source checkout above it, at any
// build-tree depth. Empty if absent.
QString findBesideApp(const QString &file, const QString &appDir);
// share/index/chitra_index.py, there or under /usr/share/chitra. Empty if absent.
QString findScript(const QString &appDir = {});

// `arguments` (the worker's command and its options) for the library in these folders. offline: uv
// never downloads, not even a runtime that was cleaned from its cache.
Command command(const QStringList &arguments, const QString &dataDir, const QString &cacheDir, bool offline);

// Sets the program and everything else about the process but its output. The worker gets a
// session of its own, and SIGTERM when the thread that starts it ends. background: and the lowest
// CPU and disk priority, which what it starts keeps (also when this process has it).
void prepare(QProcess &worker, const Command &command, bool background = false);

// SIGTERM for a worker prepare() set up, sent once its program runs. Until then the child is
// still a copy of this process. Where it was forked and not vforked (a sanitizer build), a signal
// sent at once runs this process's handlers in it, not the worker's: a test's handler hangs there,
// and that child neither becomes the worker nor ends.
void stop(QProcess &worker);

// SIGKILL for it and what it started: SIGKILL to uv alone would leave the worker behind. For one with nothing
// to lose, that may hang. Like stop(), once its program runs.
void kill(QProcess &worker);

// False when nothing was ever indexed: there is no point in starting the worker to ask.
bool hasIndex(const QString &dataDir);

} // namespace chitra::indexworker
