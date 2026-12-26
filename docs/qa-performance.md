# CI performance evidence (#58)

The owner confirmed hosted CI with evidence-based timing gates (#84). CI runs correctness, sanitizers and
both bench parts. No dedicated hardware or desktop resource coordinator is added.

## Acceptance and failure paths

| Observable outcome | Fixture/state | Automated evidence | Desktop/live evidence |
|---|---|---|---|
| PR compares with its own base on one runner | Synthetic 300k iCloud catalog; alternating base/head order | Base resolution tests; CI runtime/static artifacts | N/A |
| Noise cannot turn an insensitive timing into a gate | Repeated same-commit A/A samples; three pairs per comparison | Noise envelope vs 20% target; explicit REPORT rows; replay and fresh A/A jobs | N/A; software rendering does not certify Wayland/GPU latency |
| Known memory regression blocks a PR | #47-style +13 MiB allocation | Injected RSS test branch; unit test | N/A |
| Small regression needs its recorded reason | Controlled ~1.1% loaded binary growth in warn band | Same test SHA without and with Perf-Accepted; both results retained | N/A |
| Missing measurements/crashes cannot become green | Missing head RSS or Callgrind; failed probe | Regression tests; bench and journey failures; preserve logs, no retries | N/A |
| Several small changes cannot hide cumulative drift | Landed-harness anchor; synthetic +14% memory and +15% timing | Drift tests and perf-debt dry run; master reporter | N/A |
| PRs do not publish new compiler/binary caches | Restore-only PR steps; capped master caches. A PR saves only a one-line record of each gate that passed | Workflow and cache-step logs | N/A |
| Interrupted rebuild recovers for either build | Existing QA build roots; Ninja in CI image | Both base/head use Ninja; #98 interrupted-build evidence | N/A |

## Cost measured before changing the workflow

Sources are GitHub job start/end timestamps, gate step timestamps, cache usage,
and the workflow run usage endpoint. Times include failed attempts; they are not
filtered to successful jobs. The endpoint reports **0 billable milliseconds** for
all queried runs, so these are runner time measurements, not a dollar estimate.

| Run | Jobs | Median runtime job / gate | Median static job / gate | Combined median bench runner time |
|---|---|---|---|---|
| [48629612744](https://github.com/krthk/chitra/actions/runs/48629612744) | 10 per part | 610 / 442 s | 564 / 403 s | 19.6 min |
| [48632614568](https://github.com/krthk/chitra/actions/runs/48632614568) | 10 per part | 433.5 / 372 s | 377.5 / 321.5 s | 13.5 min |

For comparison, master's old bench job in
[48718839625](https://github.com/krthk/chitra/actions/runs/48718839625) took
193 s (136 s gate); all three jobs consumed 690 runner seconds. Repeated paired
benchmarks cost substantially more. The warmer calibration's two jobs were each
under the eight-minute target; the earlier runtime median exceeded it.

On takeover the repository had 69 cache entries totaling 11,175,811,980 bytes.
PRs now restore only; master saves one compiler cache per profile group, capped at
400 MiB, and one bench-binary cache. Runtime/static share a compiler cache with
one writer. New compiler keys use `ccache-master-` so PR-local legacy entries
cannot shadow master's cache. Package-cache saves also happen only on master.
That change deleted no old entries; the usage audits are below. Master's successive immutable cache keys still depend on eviction, so this does
not claim a hard repository-wide storage cap.

#104 follow-up: the first audit found 48 entries, 10.7 GB. Two causes. The package
cache was re-saved (417 MB) on every master run, because pacman's empty random
`download-XXXXXX` directories counted as "downloaded packages"; they are now removed
before the comparison. The compiler cache was keyed per commit; it is now keyed per
UTC day and saved only when that day's entry is missing, so each group holds one
entry per day and GitHub evicts entries unused for 7 days. Cold entries (after a
snapshot bump) are ~370 MB, steady-state ones were 14-80 MB. This needs no
`actions: write` permission.

Audit after #288 (2026-12-17): 143 entries, 10.4 GB. The package cache was no longer
re-saved, and each compiler group saved one day key. The rest were per-commit compiler
and package entries from before #288, which expire after 7 days unused, plus one
`bench-bin-` entry (~32 MB) and one CodeQL entry (~6 MB) per master push. The total was
still above GitHub's 10 GB limit at the audit, and should fall below it once the pre-#288
entries expire; that was not re-measured. The owner closed #104 on this audit
(backlog cleanup, Q38), accepting GitHub's 7-day expiry instead of a later re-measurement.
If usage stays over the limit, that is a new issue.

A daily entry went stale on busy days: PRs recompiled everything `master` had changed
since the day's first push (110-220 s builds). A 3-hour slot still went stale during
merge bursts when several PRs touched common headers in one slot (#787), and under
`-DCMAKE_BUILD_TYPE=Debug` (`-g2`) a single sanitizer build reached ~248 MB and overflowed
the old 400 MiB `CCACHE_MAXSIZE` mid-build. Sanitizer now builds with
`-DCMAKE_CXX_FLAGS_DEBUG=-g1` (~122 MB per build, nearly halving cold compile time while
keeping file:line and inlined stack traces), `CCACHE_MAXSIZE` is 600 MiB, and `master`
saves a per-run key (`...-<run_id>-<run_attempt>`) after evicting entries older than the
run's own start so each entry holds only that build's objects. `trim-caches` deletes all
but the three most recently used entries of each kind after every `master` run (only that
job has `actions: write`; it checks out no code and never runs for a PR). The commit hash
is compiled into `src/buildinfo.cpp` only: as a define on every file, it defeated
ccache's direct lookup on every commit.

Valgrind is a CI development dependency for instruction counts, not an app runtime
dependency. The hot-path executable is not installed; no package dependency or
startup module is added to the installed application.

## Original calibration and sensitivity

The original `bench/noise.json` recorded the two A/A runs above: 35 completed comparisons
(16 runtime, 19 static). Its retained noise input used 34 comparisons (16 runtime,
18 static); replaying all 35 complete documents under the calibrated policy gives
**35/35 comparison passes**. Five jobs did not produce complete measurements:
four SIGSEGVs in `DecodeRunnable::run` → `postEvent` (the response lifetime race
fixed by #70, now included after rebase), and one Callgrind setup timeout after
loading 252,000 of 297,513 assets. These remain failures, not infrastructure passes.

Thresholds use max(policy floor, 4σ measured noise). A timing can gate only with
at least ten calibration comparisons, three measured pairs, and a 4σ envelope no
larger than the 20% regression target. This is an empirical policy, not a claimed
statistical confidence interval or proof from three slower rounds. Unsupported
timings stay REPORT even when very slow. Existing absolute limits still catch
catastrophic album call blocking and idle activity.

Multiplying each retained head timing sample by 1.25, without changing its noise,
checks how often a known 25% slowdown would be caught by the final comparison:

| Timing metric | 4σ (%) | Detected / 16 complete runtime comparisons |
|---|---|---|
| Fling frame interval p99 | 4.30 | 16/16 |
| Viewer next p50 | 6.33 | 16/16 |
| Viewer next p95 | 15.16 | 14/16 |
| Album switch call median | 15.18 | 12/16 |
| Album sort call median | 17.73 | 14/16 |

This replay demonstrates sensitivity with the original noise, and also its limits;
it is not a replacement for fresh A/A jobs or a live injected allocation. Reports
for startup/render latency retain their product budgets so slower behavior remains
visible. A new noise file requires recalibration and owner review, never a change
made just to turn a failing PR green.

The initial cumulative anchor is the first first-parent master commit introducing
`bench/noise.json`: the commit landing the calibrated harness, which already has
its structural instrumentation. This survives squash merges and deletion of the
feature branch. A pre-feature parent lacks those metrics; comparing successive
parents loses cumulative drift. Release or owner-created `perf-anchor/*` tags
supersede the bootstrap anchor.

## Recalibration after rebasing onto current master

The first fresh batch, [48721736620](https://github.com/krthk/chitra/actions/runs/48721736620),
completed all 20 jobs without crashes or setup timeouts: static passed 10/10 and
runtime passed 9/10. Its failure was viewer SQL count 376 vs 375 (+0.27%); the old
calibration assumed this counter had zero noise. It remains a FAIL, not an
infrastructure verdict. The owner reviewed and approved using the full fresh
calibration and validating it with an independent batch (2026-12-10).

Fresh viewer SQL noise is σ=0.081%, giving a 0.324% warning threshold. Steady-RSS
noise is σ=0.774%, raising its warning threshold from 1.832% to 3.096%; its fail
threshold stays 5%. Startup RSS warns above 2.632% and still fails above 5%.
Album-switch call timing now reports because its 4σ envelope is 20.576%, above the
20% target. The current noise file names this fresh batch; the older results above
remain historical evidence. Replaying the recalibration batch gives 20/20 passes,
which is training evidence, not the independent validation.

This cold-cache batch's median runtime job/gate took 603/461 s and static took
522/385 s (18.75 combined median runner minutes). Full job wall time exceeded the
eight-minute target; the gate portions were below eight minutes. At that point PRs had no new
master compiler/binary cache to restore; subsequent warm-cache observations are
recorded below. No new caches were saved by the calibration branch
or #106/#107/#108; their cache-save steps were skipped and the cache API listed no
entries for those refs. Master cache restoration is verified below; total usage is
audited under #104 above.

Fresh-sample +25% timing injection replay:

| Metric | Detected / 10 |
|---|---|
| album_sort_call_p50_ms | 8/10 |
| fling_frame_interval_p99_ms | 9/10 |
| layout_recompute_p50_ms | 6/10 |
| viewer_next_p50_ms | 10/10 |
| viewer_next_p95_ms | 10/10 |

## Independent validation

The owner-approved calibration passed an independent batch:
[48725907859](https://github.com/krthk/chitra/actions/runs/48725907859), on
`6261049`, with current cache/viewer changes from master. All ten runtime and all
ten static jobs passed on their first testing attempt, with no retries or threshold
changes. These samples were not used to derive `bench/noise.json`.

Median runtime job/gate time was 629.5/455.5 s; static was 574.5/407.5 s. These
were still cold-cache runs before #106 supplied master caches. The full-job
eight-minute target was not met in this batch; both gate portions were below it.
The earlier account-blocked independent attempt
[48724162191](https://github.com/krthk/chitra/actions/runs/48724162191) ran no tests
and supplies no performance evidence. The run-usage API's zero billable values
must not be used to infer that Actions budget is available.

#106 landed as `bf1fbe3`. The first master workflow
[48731707955](https://github.com/krthk/chitra/actions/runs/48731707955) passed all
four profiles and initialized the cumulative anchor from the landed harness.
An earlier integration run still contains two unexplained correctness failures:
a Qt image-reader SIGSEGV during `infoDrawerSwitchesPhotosWithoutFlicker`
([#115](https://github.com/krthk/chitra/issues/115)) and an extra `sync_start` in
the auth-banner test ([#116](https://github.com/krthk/chitra/issues/116)). A later
green run does not explain them. They remain open follow-ups; the A/A result
establishes benchmark repeatability, not that the entire application suite is
free of intermittent failures.

## Hosted sensitivity and acceptance

The disposable RSS fixture [#107](https://github.com/krthk/chitra/pull/107)
injects 13 MiB of touched memory. Its current-policy
[hosted comparison](https://github.com/krthk/chitra/actions/runs/48753676900/job/149875522186)
failed both memory metrics in the fail band: startup 161.969 → 172.883 MiB
(+6.74%), steady 173.906 → 185.699 MiB (+6.78%). Other profiles passed. The older
timeline-only mutation added about 4.2 MiB and was replaced because it no longer
represented the intended regression size. The local 13 MiB comparison also failed
as expected; no fault fixture is merged into the application.

The warning fixture [#108](https://github.com/krthk/chitra/pull/108) adds a
128 KiB loaded data section. Its
[first static attempt](https://github.com/krthk/chitra/actions/runs/48753212113/attempts/1)
failed solely on binary size: 11,737,538 → 11,868,410 bytes (+1.11%), in the
warning band. Adding a covering `Perf-Accepted` reason to the PR body made the
[second static attempt](https://github.com/krthk/chitra/actions/runs/48753212113/attempts/2)
pass on the same source head `25e4f21` and merge-test commit `a9859df`.
Both artifacts remain retained. No code, threshold or fail-band owner label changed.
The first sanitizer job never reached tests: package DB transfer hit pacman's
10-second low-speed timeout. Its documented one-time rerun passed.

That warning run also exposed an overlapping work-count case: base viewer counts
were 1912, 1912, 1926, and head counts were 1926, 1926, 1926. A median-only
comparison failed it even though every head value was already observed on the
base. The runtime job was also rerun before this row was inspected; its later
pass is not an explanation. [#117](https://github.com/krthk/chitra/issues/117)
adds a regression from the original artifact: overlapping count increases stay
REPORT, while stable growth beyond the base range (including one extra SQL
statement) still fails. The same bound applies to count drift. No thresholds were
raised; memory, size, instruction, timing and module-set rules are unchanged.

## Warm-cache observations

The fault PRs restored the compiler cache saved on master `bf1fbe3`; cache-step
logs show `ccache-master-bench-…-bf1fbe3`. Their stacked base `5d15e08` had no binary
cache, so it was built. PR cache-save steps were skipped.

| Case | Runtime job / gate (s) | Static job / gate (s) |
|---|---|---|
| Warning, first attempt | 427 / 372 | 286 / 218 |
| Warning, accepted attempt | 439 / 374 | 440 / 374 |
| RSS fault | 402 / 347 | 501 / 439 |

These include the intentional fault results; they measure CI cost, not a claim of
unchanged application performance. Five of these six warm bench jobs were below
the eight-minute target, with one static job at 501 s. All gate portions were below
eight minutes. Hosted-runner time still varies; these observations establish no
hard upper bound. The cache-usage audit is recorded under #104 above.

## Recalibration on 4-vCPU public runners

Hosted runners for public repositories have 4 vCPUs; the previous noise file came from
2-vCPU private ones. On 2026-12-13, four A/A batches (10 jobs per part each) compared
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

The policy is unchanged (max of the floor and 4 sigma; timings gate only when 4 sigma is
within 20%). Timings that gate, and how many of the 30 calibration comparisons catch an
injected +25% slowdown:

| Timing | Before | Now |
|---|---|---|
| `cold_start_first_grid_ms` | report | gate, 28/30 |
| `fling_frame_interval_p99_ms` | gate | gate, 30/30 |
| `viewer_next_p50_ms` | gate | gate, 29/30 |
| `viewer_next_p95_ms` | gate | report |
| `layout_recompute_p50_ms` | gate | report; `layout_recompute_instructions` still gates |
| `album_sort_call_p50_ms` | gate | report; `album_sort_instructions` still gates |
