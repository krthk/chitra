// What the recording (recorder.h) hears from the app: input on the window, frames, long
// passes of the event loop, Backend's views, notices, logs and sync, and Qt's warnings.
// Nothing here is set up unless the recording runs.

#pragma once

class QQmlApplicationEngine;

namespace chitra {

class Backend;

namespace rec {

// Starts recording when diagnostics.record is on, never in the demo, and hooks Qt's
// messages. After Backend is built and before the QML loads, so backend.recording is right
// from the start and what loading the QML says is recorded.
bool startIfWanted(Backend &backend);
// Hooks the engine's window, the event loop and Backend to the recorder.
// Right after the QML loaded; does nothing unless on().
void install(QQmlApplicationEngine &engine, Backend &backend);
// Unhooks everything and stops the recorder. Safe to call when nothing runs.
void finish();

} // namespace rec
} // namespace chitra
