# Recognizable library previews

The owner approved implementation after comparing static placeholders, loading
animation, retaining all normal thumbnails, and retaining smaller previews.
The selected approach prepares previews throughout the library while Chitra is
open and retains them independently of larger thumbnail eviction. This supersedes
the decision to defer a preview tier in Q18. Apple supplies no verified smaller
resource through the inspected clients, so initial preparation downloads the
existing thumbnail when necessary; smaller local files save storage on revisits,
not initial network transfer.

## Behavior

- A saved, asset-specific preview appears underneath a delayed normal thumbnail,
  stays visible on failure/offline, and is replaced by the sharper image without
  changing layout. The owner approved a 180ms grace period before creating the
  preview image: fast cached loads avoid its objects and SQL entirely. This delay
  also applies to offline/error loads and does not depend on animation being
  enabled. Cached normal thumbnails retain their immediate display.
- Previews are JPEGs with a maximum edge of 192 pixels, preserving orientation,
  aspect ratio and sRGB color. Quality starts at 60; synthetic image measurements
  establish the actual size rather than promising a per-photo budget.
- Preparation reuses cached thumbnails before requesting anything. Missing ones
  use low-priority sidecar downloads in batches of at most 16; visible
  photos and viewer requests retain priority; one thumbnail worker is reserved
  from preparation so stalled background reads cannot occupy every slot. No whole-library decoded image array.
- A single worker reads the catalog and generates previews off the GUI thread.
  The pass has a bounded cursor and no retry loop: failed/cancelled items are
  eligible again on a later refresh or launch. A write failure ends the pass so
  working copies cannot accumulate across the library. Auth loss never deletes previews.
- Pause Sync and hiding the window suspend further preparation; current requests
  may finish. Closing joins the worker. No polling timer, daemon, new dependency or startup
  module. Preparation is enabled by default, configurable through
  `cache/prepare_previews` in the existing settings file.
- Preparation downloads use a transient `preview_source` tier so an uncapped
  normal-thumbnail policy does not retain every working copy. Qt saves the small
  preview and removes only that transient file/entry. Interrupted copies can be
  reused by the next preparation pass. It uses the same thumbnail resource and
  existing thumbnail worker queue, never an original or a video rendition.
- Thumbnail-cap eviction first preserves a preview of a referenced, decodable
  thumbnail. Preview bytes count toward the unified cache limit and are reserved before
  assigning larger-thumbnail and originals budgets. Reaching the limit suspends
  further preparation; existing recognizable previews are preserved.
  Corrupt/unreadable thumbnail files may still be evicted; no invented pixels are
  saved as a preview. Unreferenced cache entries need no preview.
- First-time preparation is necessarily progressive: assets with no downloaded
  pixels still use the existing honest placeholder until their first download.

## Alternatives

Retaining every existing thumbnail is simpler but costs roughly 30 GB at 300k
assets based on previous measurements. Shimmer improves activity feedback but
does not make photos recognizable. Neither meets the chosen storage/experience
combination as well as retained previews. A smaller Apple resource remains an
unverified optimization, not a prerequisite.

## Acceptance and failure paths

| Outcome | Fixture/state | Automated evidence | Additional evidence |
|---|---|---|---|
| Recognizable before sharp, no blank on failure | Known colored preview, held full thumbnail, offline and recovery | UI intermediate/final pixels and asset identity; cached behavior | Synthetic dark/light screenshots |
| Preview survives cache eviction | Real JPEGs spanning years, cap below old years | Preview pixels, dimensions, protected originals and catalog counts | Size measurement |
| Preparation reaches never-visited photos | More than 16 assets, cached/missing/shared/deleted/local mix | Bounded batches, correct identities, cached reuse, failure/cancel and restart | Mock sidecar; sync-scale |
| Work suspends and recovers safely | Paused/hidden/auth failure/shutdown during work | No new batch until enabled; preserved files; worker lifetime tests | Sanitizer |
| No performance regression | Fixed 300k workload | Existing bench/startup modules; bounded caches and queues | CI timing gate; host timing advisory |

No real-account probe, installation, root operation or iCloud write is authorized
by this feature. Implementation and tests use synthetic catalogs.
