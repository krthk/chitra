// The commands that read the catalog: parses the arguments and prints what catalogquery
// returns. Output is plain English, like the rest of the command line. `export`, `show` and
// `import` are in cliexport.cpp, `status` and `stop` in clistatus.cpp, `sync` in clisync.cpp, `index` and what `search` asks the image index in cliindex.cpp.

#pragma once

#include <QByteArray>
#include <QCommandLineParser>
#include <QJsonArray>
#include <QJsonObject>
#include <QStringList>

#include <functional>
#include <initializer_list>
#include <optional>

#include "bestmatches.h"
#include "catalogquery.h"
#include "indexreader.h"

namespace chitra {
class CheckHelper;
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
int runImport(const QStringList &args);
int runPropose(const QStringList &args); // clipropose.cpp; 3 when the user cancelled, 4 when --timeout ran out
int runStatus(const QStringList &args); // `status` and `stop`, clistatus.cpp
int runIndex(const QStringList &args); // returns the worker's exit code when it ran

// What the image index worker answers, as JSON: its `embed` or `text` command with its arguments. Empty when it can't answer, with the reason in *error.
QByteArray askIndex(const QStringList &arguments, QString *error);
// The vector of a description, as `embed` prints it. Starts the worker for each one, unless there is a helper to keep.
QByteArray describe(const QString &text, QString *error);
// How likely each of these photos, as "source:id", fits the description, in their order: asks the reader (#994).
// False, with what to do about it in *error, when that can't answer.
bool checkPhotos(const QString &text, const QStringList &photos, QList<chitra::Likely> *likely, QString *error);
// The helpers describe() and checkPhotos() ask, of the caller, for as long as it answers commands; null: none.
void keepHelpers(chitra::DescriptionHelper *describer, chitra::CheckHelper *checker);
// Why IndexReader has no answer, and what to do about it.
QString indexError(const chitra::IndexFailure &failure);

// Has `fetcher` download `wanted`, a few at a time, and calls `ended` as each one ends: with an empty
// error, or why it failed. Do what needs the file there and then, before the cache limit can remove
// it. Gives up when nothing has ended for `timeoutSec`, or when `ended` returns false or `stopFd`
// (if any) becomes readable; then `ended` isn't called again.
enum class Downloads { Ended, TimedOut, Stopped };
Downloads downloadFiles(Fetcher &fetcher, const QVector<chitra::query::CachedFile> &wanted, chitra::CacheTier tier,
                        int timeoutSec,
                        const std::function<bool(const chitra::query::CachedFile &, const QString &error)> &ended,
                        int stopFd = -1);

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

// A command's options, and what else it was given.
class CommandLine {
public:
    // Every command also takes --help.
    CommandLine(const QStringList &args, std::initializer_list<const char *> flags, std::initializer_list<const char *> options = {});
    // What to exit with now: after the help, or for an option that isn't known.
    std::optional<int> parse(const QString &help);
    bool given(const char *name) const { return m_parser.isSet(QLatin1String(name)); }
    QString value(const char *name) const { return m_parser.value(QLatin1String(name)); }
    QStringList values(const char *name) const { return m_parser.values(QLatin1String(name)); }
    QStringList words() const { return m_parser.positionalArguments(); }
    // Reads a whole number into *into if it was given; false when that isn't one from least to most.
    bool number(const char *name, int least, int most, int *into) const;

private:
    QStringList m_args;
    QCommandLineParser m_parser;
};

void out(const QString &line);
void note(const QString &message);                               // stderr
int usageError(const QString &command, const QString &message);  // returns 2
int runtimeError(const QString &message);                        // returns 1
// Catalog text without the characters that move a terminal's cursor or reorder the line.
QString clean(const QString &text);

} // namespace cli
