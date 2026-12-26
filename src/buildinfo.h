// Which build this is, for --version, About, the diagnostics and MCP clients.

#pragma once

#include <QString>

namespace chitra {

// "0.2.2 (1a2b3c4)": the release and the short commit the build was configured at. Outside a
// git checkout, the release alone.
QString buildVersion();
// The short commit the build was configured at; empty outside a git checkout.
QString buildCommit();

} // namespace chitra
