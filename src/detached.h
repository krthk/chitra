// Starts a process that outlives this one, and waits until it says that it is under way.

#pragma once

#include <QStringList>

namespace chitra {

enum class Started { Yes, NotYet, Ended }; // NotYet: it said nothing in time, and is still there

// Its standard output is a socket, on which it writes a byte (sayStarted()). Nothing it writes later arrives.
Started startDetached(const QStringList &command, int timeoutMs);

// In that process. After it, standard output goes where standard error does.
void sayStarted();

} // namespace chitra
