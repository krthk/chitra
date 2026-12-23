// `chitra search|info|albums|stats`: parses the arguments and prints what catalogquery
// returns. Output is plain English, like the rest of the command line.

#pragma once

#include <QStringList>

namespace cli {

bool isCatalogCommand(const QString &command);

// args is the whole argument list (args[1] is the command). Returns the exit code:
// 0, 1 for a runtime error, 2 for a usage error.
int runCatalogCommand(const QStringList &args);

} // namespace cli
