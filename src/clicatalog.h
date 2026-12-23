// The commands that read the catalog: parses the arguments and prints what catalogquery
// returns. Output is plain English, like the rest of the command line. `export` and `show`
// are in cliexport.cpp, `index` and what `search` asks the image index in cliindex.cpp.

#pragma once

#include <QByteArray>
#include <QStringList>

namespace cli {

bool isCatalogCommand(const QString &command);

// args is the whole argument list (args[1] is the command). Returns the exit code:
// 0, 1 for a runtime error, 2 for a usage error, 3 when `export` left something out.
int runCatalogCommand(const QStringList &args);
int runExport(const QStringList &args);
int runShow(const QStringList &args);
int runIndex(const QStringList &args); // returns the worker's exit code when it ran

// The image index's best `top` photos as JSON, for `what`: --text=<description> or
// --like=<source>:<id>. Empty when it can't answer, with the reason in *error.
QByteArray queryIndex(const QString &what, int top, QString *error);

// runCatalogCommand() with what it printed and said collected instead, for `chitra mcp`.
struct Captured {
    int code = 0;
    QByteArray out;
    QStringList messages; // also still written to stderr
};
Captured capture(const QStringList &args);

void out(const QString &line);
void note(const QString &message);                               // stderr
int usageError(const QString &command, const QString &message);  // returns 2
int runtimeError(const QString &message);                        // returns 1
// Catalog text without the characters that move a terminal's cursor or reorder the line.
QString clean(const QString &text);

} // namespace cli
