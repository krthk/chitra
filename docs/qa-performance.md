# CI performance evidence (#58)

The owner confirmed hosted CI with evidence-based timing gates (#84). CI runs correctness, sanitizers and
both bench parts. No dedicated hardware or desktop resource coordinator is added. What the
bench measures and what fails a pull request is in [benchmarking.md](benchmarking.md).

## CI caches

PRs restore caches only, apart from a PR-scoped compiler cache and a one-line record of each
gate that passed; `master` saves the packages and one compiler cache per profile group
(`ccache-master-`, so PR-local entries can't shadow it). `CCACHE_MAXSIZE` is 600 MiB: a
sanitizer build at `-g2` overflowed 400 MiB, so it builds with `-g1`. `master` saves a per-run
key after evicting entries older than the run's own start, so each entry holds only that build's
objects (day and 3-hour keys went stale during merge bursts, #787). `trim-caches` deletes all but
the most recently used entries of each kind after every `master` run (only that job has
`actions: write`; it checks out no code and never runs for a PR). The commit hash is compiled into
`src/buildinfo.cpp` only: as a define on every file, it defeated ccache's direct lookup on every
commit.

Valgrind is a CI development dependency for instruction counts, not an app runtime
dependency. The hot-path executable is not installed; no package dependency or
startup module is added to the installed application.

## Thresholds

Thresholds use max(policy floor, 4σ measured noise). A timing can gate only with
at least ten calibration comparisons, three measured pairs, and a 4σ envelope no
larger than the 20% regression target. This is an empirical policy, not a claimed
statistical confidence interval or proof from three slower rounds. Unsupported
timings stay REPORT even when very slow. Existing absolute limits still catch
catastrophic album call blocking and idle activity.

The initial cumulative anchor is the first first-parent master commit introducing
`bench/noise.json`: the commit landing the calibrated harness, which already has
its structural instrumentation. This survives squash merges and deletion of the
feature branch. A pre-feature parent lacks those metrics; comparing successive
parents loses cumulative drift. Release or owner-created `perf-anchor/*` tags
supersede the bootstrap anchor.

## Calibration on 4-vCPU public runners

Hosted runners for public repositories have 4 vCPUs. On 2026-12-13, four A/A batches (10 jobs per part each) compared
the code of `fb93db6` with itself:

| Batch | Use | Result |
|---|---|---|
| [49103045946](https://github.com/krthk/chitra/actions/runs/49103045946) | Calibration | 19/20 under the old limits: `album_sort_instructions` +2.33% on identical code |
| [49103825244](https://github.com/krthk/chitra/actions/runs/49103825244) | Calibration | 20/20 under the old limits |
| [49104539995](https://github.com/krthk/chitra/actions/runs/49104539995) | Validated limits from batches 1-2 | 19/20: `resize_to_frame_p50_ms` +36.6%. Those limits were dropped, and this batch joined the calibration |
| [49105229874](https://github.com/krthk/chitra/actions/runs/49105229874) | Validated limits from batches 1-3 (the committed file) | 19/20: `rss_steady_mb` +21.7% |

The last failure is not threshold noise. Steady RSS has two levels, ~172 MB and (in 7 of
240 scenarios) ~211 MB, because freed memory sometimes stays in the heap
([#138](https://github.com/krthk/chitra/issues/138)). The old limits fail it too, and the
memory limits were not raised for it. The cause was the catalog loader's pool thread
retiring while the bench browsed for 33 s: its replacement could get another malloc arena,
so the next library snapshot grew the heap while the old one's ~38 MB stayed held. The
loader now keeps its thread, and `malloc_free_held_mb` is a head limit.

A new noise file requires recalibration and owner review, never a change made just to turn a
failing PR green. Timings that gate, and how many of the 30 calibration comparisons catch an
injected +25% slowdown:

| Timing | Gating | Caught |
|---|---|---|
| `cold_start_first_grid_ms` | gate | 28/30 |
| `fling_frame_interval_p99_ms` | gate | 30/30 |
| `viewer_next_p50_ms` | gate | 29/30 |
| `viewer_next_p95_ms` | report | |
| `layout_recompute_p50_ms` | report; `layout_recompute_instructions` still gates | |
| `album_sort_call_p50_ms` | report; `album_sort_instructions` still gates | |
