#pragma once

namespace chitra {

// SIGTERM (a logout, an update, `pkill chitra`) and SIGINT quit the app the way closing its window does, so
// what runs as it quits still runs (#774). A second one ends it at once. Call once, with the application made.
void quitOnSignals();

} // namespace chitra
