#pragma once

namespace chitra {

// SIGTERM (a logout, an update, `pkill chitra`) and SIGINT quit the app in order, so what runs as it quits
// still runs (#774). Unlike closing the window, they don't wait for an export. A second one, of either kind,
// ends it at once. Call once, with the application made.
void quitOnSignals();

} // namespace chitra
