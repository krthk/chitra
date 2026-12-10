// Bench instrumentation for bin/bench (F0.1): scripted grid fling, viewer
// stepping, window resizes and idle windows, measured from inside the app and
// written out as JSON.
//
// main() calls install() only when CHITRA_BENCH is set, so a normal run pays
// one environment lookup and nothing else: no timers, no signal hooks.

#pragma once

class QQmlApplicationEngine;

namespace chitra {

class Backend;

namespace bench {

// CHITRA_BENCH=startup  stop after the first grid frame with thumbnails
// CHITRA_BENCH=full     run every scenario, then quit
// CHITRA_BENCH_OUT      where to write the JSON (stdout when unset)
// CHITRA_BENCH_T0_NS    CLOCK_MONOTONIC time the launcher spawned the process
// CHITRA_BENCH_IDLE_MS  length of each idle window (default 30000)
// CHITRA_BENCH_TRIM_PROBE  also report RSS after malloc_trim(0) in the steady
//                          memory breakdown (diagnostic; changes later numbers)
void install(QQmlApplicationEngine &engine, Backend &backend);

} // namespace bench
} // namespace chitra
