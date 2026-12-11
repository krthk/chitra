# CI performance evidence (#58)

The owner confirmed hosted CI with evidence-based timing gates (#84). The local
requirement remains `bin/qa --container pr`; CI runs correctness, sanitizers and
both bench parts. No dedicated hardware or desktop resource coordinator is added.

## Acceptance and failure paths

| Observable outcome | Fixture/state | Automated evidence | Desktop/live evidence |
|---|---|---|---|
| PR compares with its own base on one runner | Synthetic 300k iCloud catalog; alternating base/head order | Base resolution tests; CI runtime/static artifacts | N/A |
| Noise cannot turn an insensitive timing into a gate | Repeated same-commit A/A samples; three pairs per comparison | Noise envelope vs 20% target; explicit REPORT rows; replay and fresh A/A jobs | N/A; software rendering does not certify Wayland/GPU latency |
| Known memory regression blocks a PR | #47-style +13 MiB allocation | Injected RSS test branch; unit test | N/A |
| Small regression needs its recorded reason | +4 MiB allocation in warn band | Same test SHA without and with Perf-Accepted; both results retained | N/A |
| Missing measurements/crashes cannot become green | Missing head RSS or Callgrind; failed probe | Regression tests; bench and journey failures; preserve logs, no retries | N/A |
| Several small changes cannot hide cumulative drift | Landed-harness anchor; synthetic +14% memory and +15% timing | Drift tests and perf-debt dry run; master reporter | N/A |
| PRs do not publish new compiler/binary caches | Restore-only PR steps; capped master caches | Workflow and cache-step logs | N/A |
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
Old entries are not deleted by this PR. Recheck total usage after a week (#104);
master's successive immutable cache keys still depend on eviction, so this does
not claim a hard repository-wide storage cap.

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
eight-minute target; the gate portions were below eight minutes. PRs have no new
master compiler/binary cache to restore until this change lands, so a warm-cache
comparison remains NOT_RUN. No new caches were saved by the calibration branch
or #106/#107/#108; their cache-save steps were skipped and the cache API listed no
entries for those refs. Master-hit verification and total usage after a week stay
open in #104.

Fresh-sample +25% timing injection replay:

| Metric | Detected / 10 |
|---|---|
| album_sort_call_p50_ms | 8/10 |
| fling_frame_interval_p99_ms | 9/10 |
| layout_recompute_p50_ms | 6/10 |
| viewer_next_p50_ms | 10/10 |
| viewer_next_p95_ms | 10/10 |
