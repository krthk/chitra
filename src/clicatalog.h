// The commands that read the catalog: parses the arguments and prints what catalogquery
// returns. Output is plain English, like the rest of the command line. `export` and `show`
// are in cliexport.cpp, `index` and what `search` asks the image index in cliindex.cpp.

#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

#include <functional>
#include <optional>

#include "catalogquery.h"
#include "indexreader.h"

namespace chitra {
class DescriptionHelper;
}

namespace cli {

class Fetcher;

bool isCatalogCommand(const QString &command);

// args is the whole argument list (args[1] is the command). Returns the exit code:
// 0, 1 for a runtime error, 2 for a usage error, 3 when `export` left something out.
int runCatalogCommand(const QStringList &args);
int runExport(const QStringList &args);
int runShow(const QStringList &args);
int runPropose(const QStringList &args); // clipropose.cpp; 3 when the user cancelled, 4 when --timeout ran out
int runIndex(const QStringList &args); // returns the worker's exit code when it ran

// What the image index worker answers, as JSON: its `embed` or `text` command with its arguments. Empty when it can't answer, with the reason in *error.
QByteArray askIndex(const QStringList &arguments, QString *error);
// The vector of a description, as `embed` prints it. Starts the worker for each one, unless there is a helper to keep.
QByteArray describe(const QString &text, QString *error);
void keepDescriptionHelper(chitra::DescriptionHelper *helper); // of the caller, for as long as it answers commands; null: none
// Why IndexReader has no answer, and what to do about it.
QString indexError(const chitra::IndexFailure &failure);

// Has one photo downloaded into the cache and calls `ended` when that has ended: with an empty
// error, or why it failed. Not once `owner` is gone.
using Download = std::function<void(const chitra::query::CachedFile &file, chitra::CacheTier tier, QObject *owner,
                                    const std::function<void(const QString &error)> &ended)>;

// Has the running app do it. Never starts one.
void appDownload(const chitra::query::CachedFile &file, chitra::CacheTier tier, QObject *owner,
                 const std::function<void(const QString &error)> &ended);
// The same for the image index: display images make way before what the user opened (chitra::kIndexTier).
void appDownloadForIndex(const chitra::query::CachedFile &file, chitra::CacheTier tier, QObject *owner,
                         const std::function<void(const QString &error)> &ended);

// Asks the running app for iCloud's own download link to the photo's original: "url", "size"
// and, when known, "expires" (Unix seconds), or "error" with the reason. The link is a key to
// the file for whoever has it, for some minutes: never log it. "silent" is there when the app
// isn't or gave no answer, which takes a minute to find out and is no use asking again.
void requestLink(const chitra::query::CachedFile &file, QObject *owner,
                 const std::function<void(const QJsonObject &link)> &answer);

// Downloads `wanted` with `download`, a few at a time, and calls `ended` as each one ends. Do
// what needs the file there and then, before the cache limit can remove it. Gives up when nothing has ended for `timeoutSec`, or when
// `ended` returns false or `stopFd` (if any) becomes readable; then `ended` isn't called again.
enum class Downloads { Ended, TimedOut, Stopped };
Downloads downloadFiles(const QVector<chitra::query::CachedFile> &wanted, chitra::CacheTier tier, int timeoutSec,
                        const std::function<bool(const chitra::query::CachedFile &, const QString &error)> &ended,
                        int stopFd = -1, const Download &download = appDownload);

// The sizes `export` and the MCP server's `get` are asked for by name: thumb, preview, medium, original.
QString sizeName(chitra::CacheTier tier);
std::optional<chitra::CacheTier> sizeTier(const QString &name);
// The name `export` gives the file: the capture time, then the photo's own name, with the
// cached file's extension if there is one.
QString exportName(const chitra::query::CachedFile &file);
constexpr int kDefaultTimeoutSec = 300; // of a download

// What `export` and the MCP server's `get` do first: finds each photo's file in the cache, the
// first of `tiers` that is there, and has `fetcher` download the first tier for the rest.
// `found` gets each file while it is in the cache (do what needs it there and then), `missing`
// each photo it could not have, with the reason. Ids that are no photo that may leave the app
// are added to *notFound. False, with *error, when the catalog could not be read.
bool fetchFiles(Fetcher &fetcher, chitra::query::Catalog &catalog, const QStringList &ids,
                const QVector<chitra::CacheTier> &tiers, int timeoutSec, const std::function<void(const chitra::query::CachedFile &)> &found,
                const std::function<void(const QString &id, const QString &reason)> &missing,
                QJsonArray *notFound, QString *error);

// runCatalogCommand() with what it printed and said collected instead, for `chitra mcp`.
struct Captured {
    int code = 0;
    QByteArray out;
    QStringList messages; // also still written to stderr
};
Captured capture(const QStringList &args);

// The photo ids among the arguments, "-" standing for those on standard input; false when that
// can't be read.
bool photoIds(const QStringList &arguments, QStringList *ids);
// Starts the Chitra window, detached.
bool startApp(const QStringList &args);

void out(const QString &line);
void note(const QString &message);                               // stderr
int usageError(const QString &command, const QString &message);  // returns 2
int runtimeError(const QString &message);                        // returns 1
// Catalog text without the characters that move a terminal's cursor or reorder the line.
QString clean(const QString &text);

} // namespace cli
