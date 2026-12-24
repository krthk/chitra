// `chitra mcp` (#434): the command line's catalog commands as an MCP server on stdin and
// stdout, with the photo files as resources (#486), started by an agent and gone when it closes
// stdin. Also registers itself with agents.

#pragma once

#include <QStringList>

namespace cli {

// args is the whole argument list (args[1] is "mcp"). Returns the exit code.
int runMcp(const QStringList &args);

// The agents setupAgents() found, by name, and what those that failed said.
struct AgentSetup {
    QStringList connected, failed, errors;
};

// What `chitra mcp --setup` does for every agent on PATH, for the application menu. Runs the
// agents' commands and waits for them: not for the GUI thread.
AgentSetup setupAgents();

} // namespace cli
