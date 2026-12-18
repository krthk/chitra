// Which build this is, for --version, About and the diagnostics.

#pragma once

#include <QString>

namespace chitra {

// The short commit the build was configured at; empty outside a git checkout.
QString buildCommit();

} // namespace chitra
