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

- [ ] Test a range proxy against a fake CDN: bytes, suffix seeks, cancellation,
  incorrect responses, concurrency bounds, and no complete-cache registration.
- [ ] Implement lazy proxy and sidecar commands/events; resolve signed URLs off
  the command thread. Expiry terminates a stream and uses the complete-download
  fallback rather than mixing representations.
- [ ] Connect viewer open/close and fallback; preserve poster until video frames,
  show delayed buffering feedback, and test protocol routing and asset identity.
- [ ] Add delayed-only thumbnail fade and verify cached and delayed pixels.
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
