# Grid loading and medium video streaming prototype

The owner approved the recommendations in #87/#88 and requested a prototype
installed locally for real-library dogfooding. Medium quality remains the default.
This is an authorized spike, not a request to merge or release.

## Approach

Keep the existing themed grid placeholder; fade in only delayed thumbnails.
Stream regular uncached videos through an ephemeral, token-protected loopback
HTTP range endpoint owned by the sidecar. Qt never receives an Apple URL.
Use medium/rendered media first; keep Live Photos, cached files and export on
their existing paths. Unsupported streaming falls back to a complete download.
No new dependency, schema, startup module, persistent preview tier or transcode.

## Tasks

- [x] Test a range proxy against a fake CDN: bytes, suffix seeks, cancellation,
  incorrect responses, concurrency bounds, and no complete-cache registration.
- [x] Implement lazy proxy and sidecar commands/events; resolve signed URLs off
  the command thread. Expiry terminates a stream and uses the complete-download
  fallback rather than mixing representations.
- [x] Connect viewer open/close and fallback; preserve poster until video frames,
  show delayed buffering feedback, and test protocol routing and asset identity.
- [x] Add delayed-only thumbnail fade and verify cached and delayed pixels.
- [ ] Run focused tests, full suite, pinned CI, release matrix and synthetic
  Wayland video evidence. Record any gaps honestly.
- [ ] Stage an independent local installation slot, smoke-check it, preserve the
  previous slot and rollback instructions, then activate under user authorization.

## Acceptance criteria

| Outcome | Fixture/state | Automated check | Additional evidence |
|---|---|---|---|
| Thumbnail appears without layout shift or stale image | Delayed synthetic image, recycled tile, warm cache | Intermediate/final pixels and asset identity | Dark/light synthetic screenshots |
| Video starts before full download | Large synthetic clip and range CDN | Returned byte ranges; real player first frame | Isolated Wayland video frames |
| Seeking works with tail index | MP4/MOV with index at end | Suffix/middle ranges return exact bytes | Seek on synthetic clip |
| Offline/error recovers | Ignored ranges, expiry, cancellation | Fallback and no stale URL/cache success | Poster retained |
| Resources stay bounded | Repeated opens, close during read | One active token, bounded handlers/chunks, cleanup | Bench/startup modules |
| Installation can roll back | Separate release slot | Version/help and isolated smoke | Previous binaries preserved |

Real library verification is the owner's dogfood step. Automated tests use only
synthetic storage. Installation is explicitly authorized in this conversation;
no direct edits to the owner's catalog/cache/session or login prompts are needed.

## Prototype verification and owner ruling

- Full suite after rebasing onto bd6b39c: `./bin/test`, 7/7 suites passed.
- Focused Python range/protocol checks and Qt viewer/grid checks passed.
- `videoStreamsBeforeCompleteDownloadAndShowsBuffering` passed offscreen and
  on Wayland, including real green video pixels before complete transfer,
  delayed buffering feedback, seek and viewer close.
- Stalled-read cancellation regression detects an isolated mutation removing
  socket interruption. Independent review findings were fixed and re-reviewed.
- Inspected the synthetic waiting grid, loaded grid and streamed first frame.
- Pinned CI sanitizer passed. The PR profile repeatedly hit the pre-existing
  subpixel rounding assertion in #66; an earlier invalidated run also failed its
  cold-start baseline (171 ms versus a 165 ms threshold). No performance pass is
  claimed. The working tree changed during that first run, invalidating it.
- The owner explicitly waived further gates on 2026-12-10 because another agent
  is repairing them, and directed opening the PR and completing the local trial.
  Release matrix and additional gate runs are NOT_RUN under that instruction.
- Apple CDN ranges/expiry against a live account remain NOT_RUN. The owner will
  try the installed prototype; cached files and complete-download fallback remain
  available. Streamed clips are not persisted for offline reuse.
