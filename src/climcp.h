// `chitra mcp` (#434): the command line's catalog commands as an MCP server on stdin and
// stdout, started by an agent and gone when it closes stdin. Also registers itself with agents.

#pragma once

#include <QStringList>

namespace cli {

// args is the whole argument list (args[1] is "mcp"). Returns the exit code.
int runMcp(const QStringList &args);

} // namespace cli
