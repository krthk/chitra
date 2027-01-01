# Chitra — Product principles

**Audience:** the owner and any coding agent working on Chitra.
This file holds the product rules that don't change from feature to feature:
vision, library model, performance budgets, the per-PR feature gate, what's
parked, non-goals and owner decisions. **The backlog lives in GitHub issues**
(`gh issue list`), labelled by priority (`P0`–`P4`, `future`) and size. Feature
IDs such as `F1.1` stay in issue titles so older commits and docs still resolve.
[architecture.md](architecture.md) covers how Chitra is built.

## Picking work

1. Take the most urgent open issue (`gh issue list --label P0`, then `P1`, …; P0 is
   most urgent, see the [priority model](issues.md#priority-p0p4-and-future))
   that isn't assigned or claimed by an open branch/worktree. Until the backlog is
   re-triaged, an older label may still show its roadmap stage (Q32), so read each
   candidate's body for impact and release-blocking status before treating a P0 or P1
   as urgent, and say so on the issue if you re-triage it.
2. Skip issues labelled `needs-decision` until the owner decides. Never build
   anything listed under [Parked & dropped](#parked--dropped) or [Non-goals](#non-goals-to-prevent-bloat).
3. Read the library model and performance constitution below before writing code.
   If an item can't meet a budget, stop and record why on its issue instead of
   shipping a regression.
4. One issue per PR. Close it from the PR/commit (`Closes #N`) and put measured
   bench numbers in the PR when the change touches performance.
5. Follow the [issue rubric](issues.md) for discoveries: required work stays in
   scope, small verified cleanups may ride along separately, and independent
   outcomes get their own issue. Never reuse feature IDs. Pick up only triaged
   issues with a Type (Bug, Feature or Task), priority, size, intent and verifiable
   acceptance criteria.

---

## Vision

> **Chitra is iCloud Photos for Linux.** It brings the experience of Photos on a Mac to Omarchy, but faster, lighter and keyboard-first.

### Who it's for
An Omarchy, Hyprland, or Linux desktop user whose photos come from an iPhone and live in iCloud Photos (tens of thousands to 300k+ items). They want to:
- see new iPhone photos on the desktop **immediately**;
- browse, find, tidy (favorite, hide, delete) and grab photos without waiting;
- see changes made on the iPhone (including deletes) reflected in Chitra, and changes made in Chitra reflected on the iPhone;
- keep their photos on disk if Apple ever cuts off web access;
- use Chitra on more than one machine.

### The six jobs Chitra must do excellently
| # | Job | Today | Target |
|---|---|---|---|
| J1 | **See it:** fast browsing and viewing | Grid, Years/Months/Days views, timeline rail, viewer zoom/pan, video & Live Photos, info panel, slideshow | Justified grid, compare edited vs original |
| J2 | **Find it:** get to any photo in seconds | Search by description, person, place, date, camera and the text in photos; People, Places, Media Types, go to date, albums, Shared Albums, Shared Library | Better ranking in large libraries |
| J3 | **Grab it:** get photos into other apps | Copy, drag, export (JPEG, PNG, TIFF, PDF, original), Open with…, command line and MCP server | — |
| J4 | **Tidy it:** changes that sync with iCloud | Favorite and delete (to Recently Deleted), one or many at a time; create, rename and delete albums, add and remove photos, post to Shared Albums; a read-only Recently Deleted view. All behind the write switch | Hide, restore from Recently Deleted |
| J5 | **Keep it:** your library survives on disk | Optimize Storage cache, mass-delete guard | Download Originals mode, export the whole library |
| J6 | **Add to it:** get files into iCloud | Drop, paste or import files into the library, an album or a Shared Album | Upload from the file manager (low priority) |

### What "excellent" means here
Chitra competes on **speed, focus and trust**, not on feature count. When choosing between a feature that's 80% as capable but costs nothing at idle and one that's 100% capable but adds a resident process, choose the first.

---

## Library model (decided)

This is the product's foundation. Every item must respect it.

1. **iCloud is the home of every photo.** Chitra is a client, like Photos on a Mac. Anything on local disk is a cache of iCloud.
2. **No Chitra-only data.** Chitra never stores anything you create (albums, tags, ratings, captions, edits) that doesn't sync to iCloud. If iCloud can't store it, Chitra doesn't offer it. Indexes derived from photos (thumbnails, search indexes) are fine because they're caches.
3. **Two storage modes per machine**, the same as Photos on a Mac:
   - **Optimize Storage** (default, as in v0.1): thumbnails are kept, and full-size images and originals are downloaded on demand into a bounded cache.
   - **Download Originals:** every original is kept on this machine, in a location you choose (for example an external disk).
4. **Deletes follow iCloud.** A photo deleted anywhere (iPhone, Mac, icloud.com or Chitra) shows up in Chitra's **Recently Deleted**. When iCloud permanently removes it (about 30 days later), Chitra removes its local copies too.
5. **Local data survives broken sync.** Local data is only removed because of an explicit deletion or expiry from iCloud, protected by a mass-delete guard (F2.14). Sign-out keeps local data unless the user explicitly chooses to remove it: **Remove it** when signing out, **Remove Library from This Computer** afterwards, or **Clear and Continue** when signing in to a different Apple Account. That removes the library from this machine, never from iCloud. An expired sign-in, a broken Apple API, a network outage or a sync bug never wipe local data. If sync stops working, Chitra keeps working read-only from what's on disk.
6. **Getting photos out:** copy, drag, export, Open with… and a full **Export Library** escape hatch (F2.13).
7. **Getting photos in:** upload to iCloud (F3.7, low priority).
8. **Multiple machines:** each machine is an independent iCloud client with its own trusted session, cache and storage mode. iCloud is the only shared state; Chitra never syncs anything between machines itself. Settings travel via dotfiles (`config.toml`).
9. **Scale:** must handle libraries of **300k+ assets** without slowing down.

---

## Performance constitution (non-negotiable)

These budgets are **product requirements**, not aspirations. They are measured by the bench harness (`bin/bench`) on a synthetic **300k-asset** library unless noted.

| Metric | Budget | Notes |
|---|---|---|
| Cold start → first painted grid (cached library) | **≤ 400 ms** | Process exec to first frame with thumbnails from disk |
| Scroll / fling | **No dropped frames** at display refresh (60/120 Hz) | p99 frame time < 1 frame interval during scripted fling |
| Viewer next/prev (cached display image) | **≤ 50 ms** | Neighbors are prefetched |
| Idle CPU (window unfocused or hidden) | **0%** (no timers, no polling) | Only event-driven wakeups. With the window closed and nothing left to do there is no process |
| RSS, browsing 300k library | **≤ 168 MB** (post-F0.8 baseline 152 MB + 10%) | Steady-state VmRSS after fling, viewer and resize, offscreen software renderer. CI gates RSS against each PR's base ([benchmarking.md](benchmarking.md)). Was 553 MB before F0.8 |
| RSS of optional modules when unused | **0 bytes** | Video player and future intelligence code load lazily and unload when done |
| Search keystroke → results updated | **≤ 50 ms** (300k) | Indexed SQL or in-RAM filtering only |
| Row layout recompute on resize | **≤ 10 ms** (300k) | Includes the justified layout |
| Binary / package size growth per feature | Flag anything **> 1 MB** | Large dependencies need an owner decision |
| Background downloads (Download Originals, upload) | **No visible jank** while browsing | Background work always yields to on-screen requests |

### Architectural rules that protect the budgets
- **Lazy everything optional.** Qt Multimedia and any future ML code load via `Loader` or plugins only when first used, and never at startup.
- **Network and auth live only in the sidecar.** `chitra-sync` only runs while it has work and exits when idle.
- **SQLite is the index; RAM holds only `GridAsset`.** New metadata goes into new tables or columns read on demand, never into the in-RAM struct unless it's needed for grid layout or filtering.
- **No background polling.** Sync starts on window focus, `R`, and explicit actions; one that is running when the window closes may finish (Q58), and a command that reads an old catalog starts one (Q60). "Eventually reflected" means "on the next focus or refresh".
- **Every new dependency needs a written justification** in its PR, covering what it costs in size, startup and idle time and why no in-tree option works.

---

## Feature gate (every PR)

- [ ] CI's `bench-runtime` and `bench-static` jobs show no unaccepted regression. For changes that target performance, also paste base/head `bin/bench --base-build-dir <base>` numbers from a quiet machine into the PR.
- [ ] No new work on the GUI thread (I/O, decoding, SQL writes); verified by the GUI-thread watchdog (F0.2).
- [ ] The [usage recording](arch/recording.md#usage-recording-q64) shows the feature's speed and failures. Clicks, keys, frames, waits, image loads, notices and Qt warnings are recorded for every feature; a feature whose slow or failing case shows in none of them records an event of its own (Q63).
- [ ] Optional subsystems are not loaded at startup (`bin/bench --startup-modules` shows an unchanged module list).
- [ ] Acceptance-criteria table written per the chitra-qa change-risk checklist, with evidence for each row.
- [ ] CI's `pr`, `sanitizer`, `bench-runtime` and `bench-static` jobs pass on the PR. Report any FAIL or NOT_RUN checks. UI changes also run `./bin/qa release` with the PNGs inspected.
- [ ] Unit/QML tests added; `bin/test` green; `qmllint` clean. iCloud writes are tested against a mocked CloudKit.
- [ ] Respects the library model: no Chitra-only user data, and no path that deletes local data except an iCloud deletion or expiry, or a confirmed change of account.
- [ ] Every new shortcut appears in the `?` overlay and the [user guide](guide/shortcuts.md#keyboard-and-mouse); all new user-visible strings use `qsTr`/`tr` and appear in every catalog in `src/i18n/*.json` (`python3 scripts/i18n.py check` and `bin/test` pass).
- [ ] Works offline; cloud-dependent UI degrades gracefully.
- [ ] Dark, light and RTL screenshots checked (`./bin/qa release`).
- [ ] Any schema change ships as a numbered migration in `share/migrations/` with its `sync/src/chitra_sync/migrations/` symlink and an updated `share/migrations/LATEST`.
- [ ] Docs updated: the relevant `docs/guide/*.md` page (linked from [guide.md](guide.md)) for user-facing changes (README only for headline features), the relevant `docs/arch/*.md` (or `architecture.md`) if a contract changed, this file if a budget or rule changed. The PR closes its issue.

---

## Parked & dropped

**Parked** items may come back later and need an owner decision first. **Dropped** items won't be built. Agents must build neither.

| ID | Item | Status | Reason |
|---|---|---|---|
| — | **Local folder support** (browsing, watching, multiple roots) | Parked | Chitra is an iCloud client for now. Local folders need their own design: identity, metadata storage, deletes. The F0.7 prototype was removed in December 2026; git history has it |
| F1.14 | Screenshots / XDG Pictures as a source | Parked | Depends on local folder support |
| F1.15 | Multiple local folders, recursive & watched | Parked | Depends on local folder support |
| F2.2 | Ratings, tags and Chitra-only albums | Parked (local only) | iCloud has no ratings or tags, and there's no Chitra-only data for iCloud photos. Might return as a **local-folders-only** feature |
| F2.11 | Date/time & location fixes | Parked | Planned for local files only; for iCloud it would need write-back that hasn't been approved |
| F3.6 | Cross-source dedup | Parked | Only matters with more than one source |
| F3.9 | Google Photos sync | Parked | **Blocker:** since March 2025 Google's Photos Library API only exposes media the app uploaded itself, and the Picker API only handles one-off selections. Revisit if Google's policy changes |
| F3.2–F3.5, F3.8 | Immich, rclone clouds, Takeout import, WebDAV, Android | Parked | Not wanted for now |
| F4.6 | Light editing (rotate, crop) | Parked | Edits must sync to iCloud, which would mean writing Apple's edit format through an unofficial API. Not feasible now. Use Open with… |
| F1.9 | Chitra as the system image viewer | **Dropped** | Owner decision (Q8): `imv` or another viewer stays the default |
| F2.5 | Import from cameras, SD cards and phones | **Dropped** | No non-iPhone photos; the iPhone syncs through iCloud. Getting files in is handled by upload (F3.7) |
| F3.1 | Unified multi-source timeline | **Dropped** | Replaced by the library switcher (F1.19) |
| — | Agent-assisted search and lenses (#120, #123) | Parked | Q38: not before plain search, which has shipped since (#14). Content search belongs to the intelligence release (#34) |
| F1.6 | Sort by date added to iCloud (#13) | **Dropped** | Q38: the Recently Added row covers recent additions; the grid keeps capture-date order |
| F2.7 | Keep downloaded: pinned offline albums (#28) | **Dropped** | Q38: no selective pinning. Download Originals (F2.6) is the way to keep originals on disk, for the whole library |
| — | Flatpak on Flathub (#180) | **Dropped** | Q30, Q38: Arch package and release tarballs only |
| — | Online vector map, e.g. MapLibre + OpenFreeMap (#1) | **Dropped** | Q7, Q38: the offline basemap is the only map; no new dependency or network use |
| — | Date-range filter on the Places map (#42) | **Dropped** | Q38 |
| — | Configurable keyboard shortcuts (from #20) | **Dropped** | Q38 |
| — | Quick review mode (#37) | **Dropped** | Q85: a niche workflow; the grid already favorites and deletes from the keyboard, one photo or many at a time |
| — | Sharing photos as an iCloud link (#40) | **Dropped** | Q85: nobody knows whether iCloud's web API can make them. Evidence that it can reopens this |
| — | HDR display (#45) and a panorama viewer (#46) | **Dropped** | Q85: low priority from the start |
| F4.1 | "On this day" strip (#32) | **Dropped** | Q85: Info leads to photos from the same place in other years |
| F2.10 | Library health page (#31) | **Dropped** | Q85: no concrete problem behind it |
| — | Pinned saved searches (#228) | **Dropped** | Q85: the search shelf keeps recent searches |
| — | Visual goldens in CI (#59) | **Dropped** | Q85: too much work and upkeep for what they catch |

---

## Non-goals (to prevent bloat)

These are **out of scope**. Agents should push back if asked to build them without the owner explicitly overriding this list.
- Chitra-only metadata for iCloud photos (albums, tags, ratings, captions or edits that don't sync to iCloud).
- Being the system's default image viewer.
- A photo editor of any kind, including a RAW development pipeline. Use Open with….
- Social features, comments, likes, or a web UI or server mode.
- A resident background daemon or periodic polling; sync starts on focus, on explicit action, when a command or an agent reads an old catalog (Q60), or through a user-scheduled CLI. A process may outlive the window only while it has work left (Q58).
- Generated movies, music slideshows, or generative AI edits.
- Electron, WebView or a browser engine anywhere in the process.
- Syncing anything between Chitra machines other than through iCloud.
- Printing services and photo-book ordering.

---

## Owner decisions

These decisions explain why the backlog looks the way it does. Don't reopen them without the owner.

**Q26. Native issue Types (#205).** ✅ **Decided (2026-12-14):** Use exactly one
of GitHub’s default Bug, Feature or Task Types on every triaged issue. Bug is
confirmed incorrect behavior, Feature is a new user-facing capability, and Task
is investigation, documentation, maintenance, QA infrastructure or an owner
decision. Keep existing labels for compatibility; no custom Types. Priority
semantics are Q32.

**QA timing authority (#84).** ✅ **Decided (2026-12-10):** Use hosted CI with timing gates supported by calibration evidence. Structural and memory comparisons gate PRs on the same runner; timing metrics gate only where repeated measurements support useful sensitivity. Other timings remain explicit reports. Defer dedicated performance hardware until evidence shows a need.

**CI on a public repository.** ✅ **Decided (2026-12-13):** Hosted runners are free now, so all four jobs run on every PR push and every `master` push, and a ruleset requires them before a merge. A PR doesn't have to be up to date with `master` to land; if `master` goes red, it gets fixed or reverted first. `release` and `sync-scale` run nightly. The local container gate is no longer required; `bin/test` is, before pushing. No self-hosted runners.

**Signing in to a different Apple Account (#149).** ✅ **Decided (2026-12-13):** Show a warning and offer to clear the old library. Cancel keeps it, browsable offline. One library belongs to one account; a library that doesn't know its owner yet adopts the next account that signs in, without asking.

**Q1. Write-back to iCloud?** ✅ **Decided:** Yes, for **favorite, hide, delete (to Recently Deleted, with restore) and upload**. If Apple's API breaks, disable it in a release or fix forward. All writes go behind the `icloud.writes` switch and capability flags. **On by default (2026-12-18):** the switch starts on; `writes = false` makes Chitra read-only. Album editing is a separate question (Q15).

**Q2. Which clouds?** ✅ **Decided:** iCloud only. Google Photos was of interest but is blocked by Google's API policy (parked as F3.9). No rclone, Takeout or Immich.

**Q3. Where do Chitra-only albums, tags and ratings live?** ✅ **Decided:** Nowhere. There's no Chitra-only data for iCloud photos (library model rule 2). Ratings and tags might return later as a feature for local folders only (F2.2, parked).

**Q4. Video playback?** ✅ **Decided:** In-app for videos and Live Photos, with no external player (F1.3).

**Q5. Library model?** ✅ **Decided:** iCloud is the home, and local data is a cache, like Photos on a Mac. This was the owner leaning towards A or C, combined as follows: model A, plus C's survival benefit through a **Download Originals** storage mode (F2.6), **sync safety guards** (F2.14) and **Export Library** (F2.13), with no separate backup folder. Deletes follow iCloud into Recently Deleted. Multiple machines are independent iCloud clients. Scale target is 300k+. Full rules are in [Library model](#library-model-decided).

**Q6. How should saved searches and export presets be stored?** ✅
*Recommendation:* In `config.toml`. They're settings rather than photo metadata, so they don't conflict with the "everything in iCloud" rule, and the dotfile carries them between machines.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q7. Is it OK for the map view to fetch map tiles from the network?** **Current state:** the bundled offline basemap is the only map. The network tile client was removed on 2026-12-16 and the online vector renderer was dropped in Q38, so Chitra fetches no map tiles. The history follows.
*Recommendation:* Yes, but off by default with a configurable tile server. The offline Places browser covers most needs without any network calls.
✅ **Decided (2026-12-09):** Recommendation accepted.
✅ **Updated (2026-12-16):** Dropped the legacy custom raster tile URL (`map/tile_url` / `CHITRA_MAP_TILE_URL`) and in-process HTTP tile client. The bundled offline Natural Earth + GeoNames basemap covers Places and the Info panel with zero network traffic. An optional online vector renderer (#1) was dropped in Q38.

**Q8. Should Chitra be the system image viewer?** ✅ **Decided:** No. F1.9 is dropped. Upload from the file manager uses a hidden "Add to iCloud Photos" entry that never becomes the default (F3.7).

**Q9. Local intelligence?** ✅ **Decided:** One big future release with Google Photos-class search. Design doc first.

**Q10. Lock for the Hidden collection?** ✅
*Recommendation:* An optional lock via a polkit or system auth prompt instead of a custom password, matching how Photos on a Mac locks Hidden behind your login password.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q11. Editing?** ✅ **Resolved by Q3:** edits would have to sync to iCloud, which isn't feasible, so editing is parked (F4.6).

**Q12. Scale target?** ✅ **Decided:** 300k+ assets. The bench and all budgets use 300k.

**Q13. Positioning?** ✅ **Decided:** "iCloud Photos for Linux".

**Q14. Thumbnail disk use at 300k.** ✅ v0.1 keeps every grid thumbnail on disk permanently, which is roughly 1–2 GB per 50k photos, so about **6–12 GB at 300k** (F0.8 will measure the real number; F0.8c measured ~100 KB per real thumbnail, so **~5 GB per 50k and ~30 GB at 300k**). Options:
- **(a)** keep all thumbnails permanently, so scrolling is always instant, even offline;
- **(b)** cap thumbnail disk use, keeping recent years permanently and re-downloading older ones as you scroll to them.
*Recommendation:* **(a) by default** (instant scrolling is the product), with an optional cap in Preferences for small disks.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q15. Album editing synced with iCloud (create, rename, delete, add/remove photos)?** ✅ Photos on a Mac does this, and it fits the "everything in iCloud" rule, but it's another write path through the unofficial API.
*Recommendation:* Yes, after F2.3 and F2.4 have run reliably for a few weeks.
✅ **Decided (2026-12-09):** Recommendation accepted. Q29 brings forward creating
albums and adding uploads to them, Q54 adding photos already in the library, Q63 deleting albums, and Q69 removing photos from them.

**Q16. Where should Download Originals store files?** ✅
*Recommendation:* Default to `~/.local/share/chitra/originals/`, not `~/.cache`, because cache cleaners may wipe `~/.cache` and these files are your safety copy. You can pick another location, such as an external disk. If that location isn't mounted, Chitra keeps working in Optimize Storage behavior and says so, and never treats the missing files as deleted.
✅ **Decided (2026-12-09):** Recommendation accepted.

**Q17. Whole-library preview preparation (#35, #105).** ✅ **Decided (2026-12-10):**
Prepare recognizable previews across the library while Chitra is open, including
never-visited years. Visible requests take priority. Suspend further preparation
while hidden, paused or offline; resume without discarding saved pixels. Initial
preparation may need Apple's existing thumbnail for each asset; no smaller
server resource has been verified.

**Q18. Grid loading feedback (#87).** ✅ **Decided (2026-12-10):** Prototype
quiet themed placeholders with a photo cue and a brief arrival fade for delayed
thumbnails. Keep cached browsing immediate. The original deferral of a tiny-preview
tier is superseded by Q22.

**Q19. Early-start video playback (#88).** ✅ **Decided (2026-12-10):** Sidecar-mediated
range playback with medium quality as the default, accepting more buffering
instead of automatically reducing quality. **Updated (2026-12-19):** the stream is
served from the download itself, so a played video is cached and seeks fetch from
the seek point.

**Q20. How big may the cache get?** ✅ **Decided (2026-12-10):** One cache limit
for every cached photo file, configurable, and on Auto by default so it suits
both roomy and small disks: 10% of the cache disk, never below 2 GB, lowered when
other files leave less than 10% of the disk free (the cache's own size counts as
room, so the limit doesn't move as the cache grows). Thumbnails may take up to 75%
(newest kept, as in Q14 (b)); opened photos, videos and originals get the rest. On
typical disks this still keeps every thumbnail, so Q14 (a) holds in practice.

**Q21. Sync status and recovery controls.** ✅ **Decided (2026-12-11):** Option C,
refined after a web prototype and independent Claude icon/UX review: a compact
status icon at the trailing edge of the sidebar header opens information only.
Actions are one click away: Pause/Resume/Retry in the header, and a prominent
auth recovery callout above Library. Five shapes distinguish syncing, connected,
paused, unreachable and attention; photo/album phases share the syncing shape.
Connected uses a plain cloud and makes no completed-sync claim. Paused is neutral;
warning color is reserved for attention. Signing in/reconnecting preserves a saved
pause, Shift+R always toggles it, and quick resume from PR #103 remains available.

**Q22. Recognizable pictures during thumbnail waits (#105).** ✅ **Decided (2026-12-10):**
Retain small asset-specific previews independently of larger thumbnail eviction,
so prepared parts of the library stay recognizable offline and on revisits. Show
them under arriving sharper thumbnails after a 180ms grace period, so fast cached
loads avoid creating or querying a preview layer (owner-approved 2026-12-11).
The grace period applies independently of arrival animations and survives a
sharp-image error. Use temporary working copies
for whole-library preparation rather than retaining every normal thumbnail by
accident. Implementation starts with 192px JPEG previews and measures quality and
storage; this is a builder choice, not an owner-specified pixel size. Existing
normal-thumbnail retention/cap policy remains in force. Preparation defaults on;
`cache/prepare_previews=false` stops future preparation without deleting previews.
Retained previews count toward Q20’s limit, taking priority over larger cached
images; reaching that limit suspends additional preparation.

**Q23. How prominent should Pause be?** ✅ **Decided (2026-12-11):** Quieter than
Q21 made it, after a web prototype of four options. Pausing is rare, so the header
normally shows only the borderless status icon. An action joins it only when it
helps: a pause icon during a full import (not the quick checks on focus, which
would make it flash), Resume while paused, and Retry when iCloud is unreachable.
The details popup gains a switch for library updates, which replaces Q21's
"information only", and stays within the sidebar so it never covers photos.
Refreshing while paused says that updates are paused. The rest of Q21 stands.

**Q24. A compact iCloud menu with clear pause scope (#174).** ✅ **Decided (2026-12-13):**
Combine the compact text menu with a prominent recovery action. Replace Q23's
switch with Check now and explicit Pause/Resume library updates rows, with their
existing shortcuts alongside. Show pause consequences and on-demand download
guidance only while paused. Pause still stops incoming library updates and
background preview preparation, persists across restarts, and permits requested
media downloads; it is not an offline mode. Move Q21's persistent auth callout
into the popup, using a filled recovery button for sign-in, verification, blocked
access, account review or connection retry. Keep the compact status icon and
quick Pause/Resume/Retry behavior. Actions dismiss the popup; outside click and
Escape dismiss it, and keyboard dismissal restores focus to the status icon.
The layout, palette and corners follow the live theme. Existing general error
notices remain separate from connection and authentication state.

**Q25. Where should viewer loading feedback appear?** ✅ **Decided (2026-12-14):**
Corner status (#177), chosen after comparing header, edge and corner mockups.
Keep the centre of photos and videos clear, retain the current asset's preview
while better media arrives, and keep the compact status clear of playback
controls. Apply the same placement to photo/video/Live Photo preparation and
buffering, following the live theme and RTL layout.

**Q27. Unavailable write actions in context menus (#4).** ✅ **Decided (2026-12-15):**
Hide unavailable iCloud write actions (Favorite, Delete, etc.) when `icloud.writes` is off,
signed out, offline, or on unsupported sources (such as Shared Albums), matching the viewer
toolbar's heart button so menus stay clean and uncluttered.

**Q28. Which sidebar items (#15)?** ✅ **Decided (2026-12-15):** "Chitra+", chosen
after a web prototype of three sets. Media Types that iCloud's web API demonstrably
exposes, verified by a read-only probe of its smart albums: Videos, Live Photos,
Portrait, Panoramas, Time-lapse, Slo-mo, Bursts, Screenshots and Animated, with
empty rows hidden and an icon on each row. Selfies are dropped: the key exists but
the server never returns members. RAW, Long Exposure, Screen Recordings, Cinematic
and Spatial have no smart album and join only if a record field identifies them
exactly, never by heuristics. Library gains Recently Added (last 30 days); Utilities
gain Edited. Rows that wait on other work arrive with it: Pinned saved searches
(after search, #14), On This Computer (#26), On This Day (#32), Hidden and
Recently Deleted (#23, #24), Duplicates (#30) and Library Health (#31). Recently
Viewed is not offered. Q85 later dropped pinned searches, On This Day and Library Health.
Follow-ups decided the same day: Portrait comes from bit `0x2` of
`adjustmentRenderType` (it matched `DEPTH` membership exactly in samples of two
libraries); upgraded catalogs keep the one-off `records/lookup` backfill rather than a
re-crawl; Recently Added keeps the grid's capture-date order.

**Q29. How do photos get into iCloud (F3.7, #3, #235–#238)?** ✅ **Decided (2026-12-15):** The
recommended design, explored in a web prototype, with album targets and clipboard paste
in the first release.
- **Ways in.** Drop files or folders anywhere on the window: they go to the open
  album, otherwise the Library. Drop on a sidebar album to add to it; hovering a
  folder opens it. Drop on a *New Album* row, shown only while dragging, to create
  an album: it always asks first, with a name field filled with the dropped
  folder's name or "New Album" (decided 2026-12-16, #237). *Add* creates the album
  and queues the files; *Cancel* sends nothing. There is no Undo window here: an album
  made by mistake can be deleted from its menu (Q63). *Import…* (a
  toolbar button, `Ctrl+Shift+I` as in Apple Photos, and the grid's context menu)
  opens the system file picker for files or a folder. An album's context menu offers
  *Add Photos…*, *Add Folder…* and *Paste into Album*. `Ctrl+V` pastes image data
  (named "Pasted image" and dated now) or copied files.
  `chitra import` does the same from a terminal (#238).
- **Not offered.** Watched folders (they need a background daemon), camera import
  (F2.5) and images dragged out of a web page (for now). The file-manager entry (Q8)
  is still open (#238).
- **Albums.** Adding uploads to an album and creating an album from a drop come
  forward from Q15 for this feature (Q54: also for photos already in the library). Renaming albums (#33), deleting
  them (Q63) and removing photos from them (Q69) came later. Shared albums and album folders refuse drops and say why.
- **Instant, with undo.** Photos appear at once at their capture date with an
  upload badge, using thumbnails made from the local file. After upload, the local
  bytes fill the cache under the new record, so nothing downloads again. Ordinary
  batches get a 5-second Undo (`Ctrl+Z`) before anything is sent, in place of a
  confirmation. Folders (subfolders included) and batches over 50 ask first, with
  the count.
- **Progress and failure.** Progress, pause reasons and failures live in the iCloud
  status popup, never in a panel over the photos. The queue persists across restarts.
  Going offline, turning writes off or signing out pauses it and never clears it.
  Failed files stay in the grid with Retry and Discard.
- **Duplicates and scope.** Files iCloud already holds are not uploaded again; with
  an album target, the existing photo is added to the album. Uploads go to the
  Personal library, even for Shared Library users. Files that aren't photos or
  videos are skipped and named.
- **Gates.** Like every iCloud write, the ways in are offered only while
  `icloud.writes` is on, the session is usable and the sidecar reports `canUpload`
  (and `canAlbums` for album targets). Otherwise each way in is refused with the
  reason and nothing is sent. Uploads already queued wait rather than fail.
- **Probed (#235).** iCloud takes the embedded capture time when a file has one;
  files without it get their modified time with the uploader's local offset. GIF and
  TIFF are refused (415), so they aren't offered; DNG is untested. A HEIC and a MOV
  uploaded separately become two items, not one Live Photo.

**Q30. Demo mode: trying Chitra without an Apple Account (#178)?** ✅ **Decided (2026-12-16):**
A sample library shipped with the app, opened in a process of its own.
- **Media.** A trimmed set from the CC0 pack: about 48 photos, 2 Live Photos and 1 video,
  with synthetic EXIF added at package build time, installed as data files in
  `/usr/share/chitra/demo`. The package grows by about 4–5 MB; the binary doesn't grow.
- **Separate process.** `chitra --demo` keeps its data and caches in a temporary folder
  that is deleted when it quits. It follows the live theme, starts no sidecar and can
  never touch the real catalog, cache, settings or session.
- **Ways in and out.** *Explore Sample Library* appears only on the signed-out start
  screen, not in the iCloud menu. In the demo a slim banner reads "Sample library" with
  *Sign in to iCloud*, which quits the demo and relaunches normal Chitra at its sign-in
  dialog. Closing the window just quits.
- **Read-only.** Favorite, delete, upload and album actions stay hidden through the
  existing capability flags; the demo doesn't pretend to write.
- **No Flatpak.** There is no Flatpak package, so it isn't a target for this.

**Q31. Preferences window and reading config.toml (#6, F0.4)?** ✅ **Decided (2026-12-16):**
- **Window: an in-window sheet.** Preferences is a modal sheet inside the main window, like
  Diagnostics, loaded on first open (no memory or startup modules until then). It opens
  with `Ctrl+,` and the Chitra application menu (Q37), has a sections column (no search until there are about
  12 settings or more), builds its controls from the settings schema and labels settings
  that apply only after a restart. Diagnostics' cache-limit control moves to its Storage
  section. Rejected: a separate top-level window (awkward under tiling Hyprland) and a
  full-window settings view.
- **Reading: toml++.** `config.toml` is read with the toml++ library rather than an
  in-tree parser, so TOML syntax is a library's job. Saving stays Chitra's own: it
  changes only the line it sets, so comments and order survive.
- Not answered, so the recommended defaults apply until the owner says otherwise:
  timeline style, heatmap pin and album sort stay app state in `settings.ini`; settings
  for features that don't exist yet arrive with those features; `chitra config
  --print-defaults` is a follow-up issue.

**Q32. What do P0–P4 mean (#196)?** ✅ **Decided (2026-12-16):** Priorities mean urgency and
user impact, not roadmap stages. P0 is an immediate data-loss or release emergency; P1 a
broken primary workflow or a release blocker; P2 normal scheduled work; P3 a lower-impact
improvement; P4 optional polish. `future` is unchanged. Roadmap context goes in the issue
body. Open issues keep their old labels until they are re-triaged separately, so a label may
still reflect the old roadmap stage in the meantime; nobody relabels the backlog in bulk.

**Q33. Which planned settings to add (#280)?** ✅ **Decided (2026-12-16):** Three settings for
existing features, each its own issue: videos start muted (#281), default grid view (#282) and
drag-out format (#283). Not chosen: a language override, confirm-before-destructive and Live
Photo autoplay.
✅ **Updated (2026-12-29):** The drag-out format setting is gone again: **Export…** (#885) is where
a format is chosen (Q80).

**Q34. Reset and open the config file (#279)?** ✅ **Decided (2026-12-16):** When `config.toml`
doesn't exist, *Open config file* creates a commented file from the same output as `chitra
config --print-defaults` (#270), then opens it.

**Q35. Updates paused and library discovery (#269)?** ✅ **Decided (2026-12-16):** While
updates are paused, window focus or `R` opens the libraries only, without a catalog sync. This
is a small sidecar protocol addition, so `docs/sync-protocol.md` and both contract tests change
with it.

**Q36. Touchpad hold gesture (#128)?** ✅ **Decided (2026-12-16):** Closed. Chitra has no
native Wayland hold-gesture code; it waits for Qt to support it.

**Q37. Where should app settings live (#317)?** ✅ **Decided (2026-12-16):** After reviewing
three interactive prototypes (#322), the owner chose option two: a visibly marked **Chitra ▾**
menu in the sidebar header, containing Preferences, Keyboard Shortcuts, Diagnostics and About
Chitra. Remove the dedicated footer gear row. Keep the existing shortcuts, iCloud status controls,
and access in demo/offline states. Native implementation: #326.

**Q38. Backlog cleanup (2026-12-17).** ✅ **Decided (2026-12-17), partly reversed by Q85:** Kept every
feature idea not listed here, including quick review (#37), the command palette (#38),
iCloud links (#40), Shared Library contributors (#43), compare with original (#39),
HDR (#45), panoramas (#46), the justified grid (#12), visual goldens (#59), the
library switcher (#22), burst stacks (#29) and On this day (#32). Dropped: sort by
date added (#13), pinned offline albums (#28), Flatpak (#180), the online vector map
(#1), the Places date filter (#42), configurable shortcuts and the live-account
thumbnail timing (#49). Agent-assisted search (#120, #123) is parked until plain
search (#14) ships; the intelligence-release design (#34) stays. Perf-drift issues for
anchors older than v0.1.1 (#113, #200, #220) were closed: v0.1.1 is the baseline.
#260, the drift against v0.1.1 itself, was closed because it no longer reproduces:
every master run after 3307b9a reports no metric past +10%.

**Q39. Thumbnail decode sizes for tile zoom (#358)?** ✅ **Decided (2026-12-17):** Once a
zoom settles, decode grid thumbnails at the exact size the tiles need on screen. Use the
stepped sizes only while a zoom gesture or its animation runs. This keeps tiles sharp without
the extra memory of rounding up (about 38% more pixels in the case measured in #358). Keep the
512 px cap for the next release, accepting that tiles drawn larger than that look soft.

**Q40. Library switcher and the shared badge (#22)?** ✅ **Decided (2026-12-17):** The
switcher is a dropdown on the sidebar's Library heading with Both Libraries, Personal
Library and Shared Library, as in Photos on a Mac, and `Shift+L` cycles through them. Grid
tiles get no badge for Shared Library photos for now, and no setting for one.

**Q41. Delete and Recently Deleted (#24)?** ✅ **Decided (2026-12-17):**
- **Confirmation.** Deleting up to 20 photos happens at once, with an Undo toast. Above
  20, Chitra asks first and then also offers Undo.
- **Local removal waits for the guard.** Nothing removes catalog rows or cached files
  for photos iCloud has removed for good until that is built on top of the mass-delete
  guard (F2.14, #25), last. Until then a photo iCloud no longer lists in Recently Deleted
  only leaves that view.

The Recently Deleted view (Utilities) lists photos in capture-date order, like the other
filtered views, and is read-only until restore ships. It shows days remaining only when
iCloud gives a date that makes sense (see [arch/sync.md](arch/sync.md#recently-deleted)).

**Q42. Where is Sign Out, and what happens to the library?** ✅ **Decided (2026-12-18):**
Sign Out… is in the sidebar's iCloud menu, below the account's name, and no longer in
Diagnostics. It asks what to do with the library on this computer: **Keep it** (the
default, so Return never deletes anything) or **Remove it**, saying how much space that
frees and what happens to waiting uploads. Once signed out, the same menu offers **Remove
Library from This Computer…**. Removing leaves nothing of the library behind, catalog
backups and waiting uploads included; settings, exported photos and the files picked for
upload stay. So do copies handed to other apps with Open with…, for their usual day: they
may hold unsaved edits.

**Q43. Does search need setting up (#481)?** ✅ **Decided (2026-12-23):** No. The index is made and
kept up to date by itself while the app is open, including the models and software and the
thumbnails and larger images it needs from iCloud. `search.index` limits that (`local`) or turns
it off (`manual`).

**Q44. Downloads for agents and scripts while Chitra is closed (#500)?** ✅ **Decided
(2026-12-24):** When the app isn't running, `chitra export` and the MCP server's `get` may get
the download done themselves, with no window, for the length of the request. This is not the
background daemon the non-goals rule out: nothing runs before someone asks for a photo or after
they have it, nothing polls or syncs, and it only ever uses the sign-in the app saved. Signing
in stays in the app.

**Q45. What belongs in the grid's top bar (#494)?** ✅ **Decided (2026-12-23):** The
"Quiet bar", chosen after a click-through web prototype of three bars (the others: one
field that also runs commands, and no bar at all). At rest the bar holds the title,
count and new-photos badge, the Years / Months / Days / All Photos control, a search
field, and two icons: Info and Add (Q29's Import…).
- **Refresh has no button.** Sync on window focus, `R` and *Sync Now* in the iCloud
  menu remain.
- **The search field takes the bar while it is in use.** Clicking it (or `/`) grows it
  from the title to the icons, and the grouping control and new-photos badge step aside
  until the search ends. This was the owner's own combination of the first two options.
  Since #566 it leaves the leading part of the bar to how what is typed is read, in the count's
  place, for as long as it is typed in, and takes all the room again for the results.
- **Actions on photos appear only while photos are selected.** A selection bar takes the
  top bar's place, in the same row, so the photos don't move and nothing floats over
  them. It offers what works on a selection today (Export, Info, clear); Favorite, Copy
  and Delete join it when they work on more than one photo.

**Q46. How does the sidebar make room for albums (#495)?** ✅ **Decided (2026-12-23):**
"Tidy". Media Types and Utilities fold to one row each and open in place, and Chitra
remembers which are open (app state, not library data). Album sorting moves onto the
My Albums heading: the current order as text with a chevron, opening the same five
choices as before. The Sources heading and its single row go while iCloud is the only
source (local folders are parked). No row of Q28's set is removed. Not chosen: albums and
media types as rows that open a grid of covers.

**Q47. What do grid tiles show, and how does a mouse select (#496)?** ✅ **Decided
(2026-12-23):**
- **Badges only where they say something.** Duration on videos, LIVE on Live Photos,
  the kind on the other special kinds, a small heart on favorites. A plain photo
  carries nothing.
- **A tick on hover, and Select day.** Hovering a tile shows a tick in its corner;
  clicking it selects the photo without opening it. A day's heading offers to select
  the day. While photos are selected, a plain click on another photo adds or removes it;
  `Esc` or the selection bar's close button ends selecting. Keyboard selection is
  unchanged.
- **Ctrl+click takes the current photo along** (decided 2026-12-25, #671). A selection it
  starts holds the clicked photo and the current one, as in file managers and Apple Photos,
  if the user picked the current one: clicked it, opened it or moved to it. A ring the app
  placed (at launch, a date jump) or one left after a selection ended isn't added, so no
  unseen photo gets selected. Not chosen: always adding it.
- **Day headings keep the item count.** The place in its stead waits for a cost check
  at 300k photos.

**Q48. What do the viewer's controls look like (#497)?** ✅ **Decided (2026-12-23):**
Icons with tooltips and shortcuts: Back, then the place and date, then the heart, Copy,
Export, Info and a More menu holding the rest of the photo's actions. The bar keeps its
height and never covers the photo. Not chosen: dimming the bar while the pointer rests.

**Q49. How is the shortcuts panel laid out (#513)?** ✅ **Decided (2026-12-24):** Grouped,
with a filter. The `?` panel shows its shortcuts in groups by what the user is doing (Move
around, Views, Select, Photos, In a photo or video, Search and add, Chitra), in columns
that fit the window, with keys drawn as keys and a field that narrows the list as you
type. No shortcut changed. Not chosen: the same groups without the filter, and today's
single list.

**Q50. What does the Chitra menu look like (#512)?** ✅ **Decided (2026-12-24):** Tidy. The
same menu, in order: Preferences, Keyboard Shortcuts, Connect AI agents, Diagnostics, then
About Chitra with the version beside it, and Quit. Each entry has an icon, and shortcuts
are drawn as keys, here and in the photo and album menus. Not chosen: the same with a Go
group (Go to Date, Places, Slideshow), and today's plain list.

**Q51. How is Preferences laid out (#511)?** ✅ **Decided (2026-12-24):** One page with a
jump list. Every setting is on one scrolling page under three headings (Library on this
computer, Viewing, Search) with one line of help each; the longer explanations are in the
guide. The headings stay listed on the left: choosing one scrolls to it, and the list
follows as the page scrolls. A setting that differs from its default shows a small arrow
that puts it back. A new feature adds a heading and an entry, and the filter Q31 foresaw
joins the list at about 12 settings. This replaces Q31's one page per section. Not chosen:
one page without the list (it stops scaling as settings are added), three sections with a
page each, and today's seven sections.

**Q52. Does deleting ever skip the confirmation (#501)?** ✅ **Decided (2026-12-24):** Never.
Every delete asks first, whether it is one photo in the viewer or a selection of any size.
Not chosen: deleting up to 20 selected photos at once without asking.

**Q53. How should the display cache keep full-size photos at 4K (#545)?** ✅ **Decided
(2026-12-24):** Option 2: raise the viewer display cache budget to 96 MiB (48 MiB per-image
limit) so full-size 4K photos — both 16:9 (`3840×2160`, 31.6 MiB) and 4:3 (`3840×2880`,
42.2 MiB) — are kept in the display cache while the viewer is open. Because the display cache
is populated only while the viewer is open and cleared on close, steady-state grid RSS remains
within its 168 MB budget.

**Q54. Can the app create albums and add library photos to them (#573)?** ✅ **Decided (2026-12-24):**
Yes. The owner asked for it and left the touchpoints to the implementer. A sheet lists your
albums with a field to narrow them down, and **New Album…**. It opens from `A`, the photo menu
in the grid, the viewer's menu and the bar above selected photos; the **+** beside My Albums makes an empty
album. It is offered only while iCloud takes album changes, for photos of your Personal and Shared Library (#627), up to
500 at a time, and nothing is sent before an album or Create is chosen; no album is highlighted
until you type or press an arrow key, so `A` then `Enter` adds nothing. Dragging photos onto a sidebar album
adds them too (2026-12-25, #574). Not chosen, or later: an Undo window and a submenu of albums. Renaming
albums came with Q15 (#33); Q63 adds deleting them, and Q69 removing photos from them. A Shared Library photo goes in only if
iCloud has a record of it in the Personal zone, which recent ones may lack; the rest are left out and counted (#684).

**Q55. Do unquoted words count in the text of photos (#594)?** ✅ **Decided (2026-12-24):** Yes, when
the match is strong. Several rare words of a description that are in the text read in a photo add
to its score, with a conservative threshold, so other searches stay as they were. The app's score for a photo may
exceed the description model's own, and the window keeps the same floor. Quotes stay the way to
ask for one word. Not chosen: photos with all the words first, and merging the two rankings; both made searches
that aren't about text worse.

**Q56. Do near-duplicates fill the first results of a search (#595)?** ✅ **Decided (2026-12-24):** No.
In a search by description, a photo ranks a little lower for each better one of the same moment
(taken within two minutes, and looking alike). None is left out. "Like this one" is unchanged.

**Q57. May the program grow for more place names (#593)?** ✅ **Decided (2026-12-24):** Yes:
about 0.4 MB of data for the outlines of parks, islands, lakes and coasts (Natural Earth,
public domain), and GeoNames' other names of cities (former names, other spellings,
abbreviations) with a CC BY 4.0 credit. `--place` then finds Yosemite, Bombay and NYC, and
refuses a name it doesn't know instead of matching letters inside another. The data is read
on the first such lookup, never at startup.

**Q58. Does work go on after the window closes (#620)?** ✅ **Decided (2026-12-24):** Yes, until it
is done. A running sync with what follows it, and uploads already started, finish without the
window; then no Chitra process is left. Nothing is resident and nothing periodic: no sync starts
without the window, and nothing retries a sign-in there. What needs the user (signing in, a
code, held deletions, an upload in its Undo window) waits for the app. On by default, with a setting to turn it
off (`icloud.work_after_close`), and no desktop notification: `chitra status` shows it and
`chitra stop` ends it. Getting search ready goes on in the same way (#641), on battery only as Q76 says.

**Q59. Is the image model 384 px for everyone (#596)?** ✅ **Decided (2026-12-25):** Yes: one model,
384 px. The right photo comes first more often, mostly for questions about a detail in it.
Building the index takes about 3.5 times as long on any hardware, once, and a slow first build on
weak machines is accepted. Text already read and faces already found are kept. Not chosen: 384 px
only where there is a GPU, which would leave two models to keep.

**Q60. May a command or an agent sync the library while the user is away (#621)?** ✅ **Decided (2026-12-24):**
Yes, at most once every few minutes (5). A read of an older catalog starts one sync, answers without waiting for it, and says
how current its answer is; `chitra sync` and the agent's `sync` tool wait. A sign-in that iCloud refuses stops
every further attempt until the user signs in from the app. A pause holds for these too. This narrows Q58's "no sync starts
without the window": still nothing periodic, and no process stays.

**Q61. Should the index run after the window closes wait until enough photos need it (#652)?** ✅ **Decided
(2026-12-25):** No. Any index work starts it, as the app would do if it stayed open. On a real library that
was a run of 20 to 24 s whose worker peaked at about 2 GB after most sessions, which is accepted. No
threshold or other heuristic: the rule stays "work waits, so it runs". `icloud.work_after_close` turns it off.

**Q62. What does the app call syncing, and does a failed sync interrupt (#335)?** ✅ **Decided (2026-12-25):**
It is "sync" everywhere ("Sync Now", "Pause Sync"), no longer "library updates". A sync that couldn't read
everything runs again by itself, so it shows no message over the photos: the iCloud menu says "Couldn't finish
syncing" until one succeeds, and Diagnostics has the details. What needs the user (signing in, a code, the wrong
account) still asks. All text in the app follows the [rules for it](../AGENTS.md#text-in-the-app).

**Q63. Can the app delete an album (#672)?** ✅ **Decided (2026-12-25):** Yes, the owner asked for it:
**Delete Album…** in the right-click menu of an album in My Albums, always with a confirmation in which
Cancel has the focus. The photos stay in the library, and there is no Undo. Not included: folders, which
hold other albums; Shared Albums, because deleting one removes its photos for everyone in it. Renaming
albums came with #33; Q69 adds removing photos from them.

**Q64. May Chitra keep a record of how it is used, for an agent to find slow spots and bugs (#691, #692, #693, #694)?**
✅ **Decided (2026-12-25):** Yes, off by default, kept only on the computer, and sent nowhere. The owner turns it on for their own
installation. It may hold anything useful, including what was searched for and the names of photos, albums and people:
its only reader is the owner and their agents (#691). A key, `!`, marks "that felt wrong just now" (#692). An agent reviews
the report regularly. It may file issues and open one PR at a time, each with a synthetic reproduction that fails without
the fix, and the owner merges for the first month. After that it may merge fixes that change only speed or a crash (#693).
Nothing from a real library goes into an issue, PR or commit, since the repository is public. Real use picks what to work on;
the bench still decides whether a change is better. The owner's second, slower computer is covered too, as a second-order
concern: there the bar is "usable, with most features working, a little slower" (#694). What the owner wants caught first
is paper cuts that arrive with new features (a click that got slower, text that got longer), so the report leads with
what got worse since a build.

**Q65. Can the app add library photos to an iCloud Shared Album (#632)?** ✅ **Decided (2026-12-25):**
Yes. Photos does it, and iCloud's web API takes a file per post (a throwaway album on a real
account took a JPEG, a HEIC and a MOV; iCloud keeps a reduced copy). The Add to Album sheet lists
the Shared Albums you may post to below your own. Because a post reaches other people, picking a Shared Album asks once more before anything is sent. What is
posted is the photo at about screen size with its Photos edits, or the video; a Live Photo goes
as a still. iCloud passes on the location saved in a file, so the question says that location is
shared too; Chitra doesn't strip it. Later: dropping files on a Shared Album, decided in Q74. Q69 adds taking a post back.

**Q66. How does the search field help you start (#697)?** ✅ **Decided (2026-12-25):** A shelf of pictures,
chosen after click-through web prototypes of three ways (suggestions in the bar, a shelf under it, four
fields Who / Where / When / What). While the field is in use the shelf opens under the bar and the photos
move down; nothing covers them.
- **What it holds:** recent searches first, then people (faces, most photos first), places, years and
  *Dates…*. People and places keep that order: what was searched for doesn't move them. How many tiles of
  each kind follows the window's width, the first of every kind before a second of any.
- **Recent searches** (2026-12-29, #912: with single ones missing, the list looked broken) are every search that
  found photos, one chip or a description alone too, at most 12, newest first. One that only narrows the one before
  takes its place. They show over results too, and an open shelf doesn't reorder them.
- **Dates…** shows the months as pictures in one row that runs across years (a month's days when one is
  clicked), with a timeline of the whole library under it. Drag across either to choose a stretch, also
  over New Year. Ranges can be typed: "sep 12 2025 to nov 8 2025", "sep – nov 2025".
- **Several people:** all of them must be in the photo. Once someone is chosen, the shelf first offers the
  people in photos with them, counted by the photos they share.
- **Places:** two typed places mean either one; the shelf offers one place.
- **The bar says how chips combine:** chips keep to groups (people, places, dates, the rest), with "and"
  between people and "or" between places, and nothing between chips of different kinds.
- **Not built:** anything for pets (the word "dog" describes the picture), suggestions of things in the
  photos (later), leaving someone out.
- **When it counts (#738, 2026-12-26):** when it opens, and when you pick something. A sync or search
  preparation finishing while it is open changes nothing on screen; the next time it opens it shows the old
  tiles at once and updates when the new count is there. A tile may now and then offer a photo a sync just
  hid or removed. Search results don't change with this.
- **Where typing goes (2026-12-26):** the open shelf means that keys go to the search, the closed one that they are
  the photos' shortcuts. One `Esc` goes from anywhere in the search to the photos, `Enter` goes there as it
  searches, and `Tab` runs field, shelf, photos. The field has one width while it is in use, over results too:
  using it must not move things in the bar.

**Q67. Can the app add a Shared Library photo that iCloud isn't ready to put in an album yet (#686)?**
✅ **Decided (2026-12-26):** Yes, later. The record Photos needs for that is made by an Apple device some
hours after the photo is taken, and an album relation without it is deleted again (#684). Chitra keeps
such a photo waiting and adds it at a later sync, through the same guarded write as any add. The iCloud
menu shows what waits and lets the user cancel. Waiting keeps nothing running and starts no sync, and
Chitra never makes that record itself.

**Q68. What does the window show of the photos without a location that a place leaves out of a search (#664)?**
✅ **Decided (2026-12-26):** A line over the results. With a description and a place, it says how many photos
without a location match too ("3 photos without a location match too.") and offers **Show**, which lists them:
a "No location" chip takes the place chips' stead, so the field says what is searched, and its × widens the
search as any chip's does. The place's results stay clean. Not chosen: listing them after the place's results
under a heading (a long list gets longer, with photos from anywhere), or saying nothing.

**Q69. Can the app remove photos from an album without deleting them (#33, #669)?** ✅ **Decided (2026-12-26):** Yes:
**Remove from Album** in the photo menus, only while an album is open, for up to 500 photos.
- **Your own albums:** it happens at once, and the notice offers **Undo**, which adds the photos again. A manual order
  may lose their place. `Del` asks as before, with **Remove from Album** beside **Delete**: in an album, deleting is easily
  taken for removing. Not chosen: `Del` removes and `Ctrl+Del` deletes, as in Photos on a Mac.
- **Shared Albums:** it always asks, because the photo goes for everyone in the album and can't be put back. Only your own
  posts, or any post in an album you own, as on icloud.com; other people's are left out, and the question says so.

**Q70. Are photos rounded where the desktop is square (#790)?** ✅ **Decided (2026-12-26):** Yes, the grid's
photos alone, by a tiny bit (2 to 4 px, less on small tiles), whatever Hyprland's rounding. Every other corner
keeps following it. The corners are painted over a row of photos in the page's color, two strips to a row from
one shared picture: a mask or shader for each photo would cost memory and frames on every tile. Not chosen:
rounding menus and controls beyond the desktop's own setting.

**Q71. How much does the sync indicator move, and what is in the iCloud menu (#789)?** ✅ **Decided (2026-12-26):**
The cloud is still. A dot shows for work in the background, or for a sync that has lasted 3 seconds. An import of
the library shows a ring round the cloud and a bar in the menu; there is no line under the top bar. The menu groups
what sync does, the work beside it, sync's actions and the account. One word, "indexing", stands for scanning
photos and preparing search. Corners follow Hyprland's rounding. Menus, the highlight of Years/Months/Days/All and
hover states take under 200 ms, and don't move when the desktop's animations are off. Why: syncs are frequent and
mostly short, so something that turns at every focus draws the eye for nothing. Not chosen: arrows that don't turn,
and a status line at the foot of the sidebar. This updates Q24's paused text ("Photos you open still download",
once, under "Sync paused").

**Q72. Does a newer Chitra upgrade the library while an older Chitra window has it open (#729)?**
✅ **Decided (2026-12-26):** No. A window on another session bus can't be seen as a second launch is, but the
library's server knows of it. The newer window then changes nothing, says "Chitra is already open with this
library." and offers **Retry**, which starts it again, to upgrade once the older window has closed. Commands say
the same and change nothing either. Not chosen: upgrading under the older window, whose app and sidecar would then
meet a schema they don't know.

**Q73. Does an agent's read get new photos indexed without the app (#759)?** ✅ **Decided (2026-12-26):** Yes. A
command that starts a sync it doesn't wait for (a read's, or `chitra sync`'s past `--timeout`) also starts the index
run after the window, in a mode that first waits for that sync to end, then applies the conditions it has after
`chitra sync`: not on a low battery (Q76), search not manual, the app not open, photos waiting. It waits as a guest of the
library's server for the sync's end, not for the server to exit, which would miss one still being started, wait
through hours of later passes, and lose the server its downloads use. It never starts a sync or a server itself: after
a recent sync it doesn't wait, and it ends when none can run. The command doesn't wait for it, and starts it only
when the settings allow a run. `chitra status` doesn't say search is being prepared while it only waits, and the
app's opening stops it then too.

**Q74. What happens to files from other apps dropped on a Shared Album (#670)?**
✅ **Decided (2026-12-26):** They are uploaded to the user's library first, then posted to that album. A Shared
Album keeps only a screen-size copy, so the library is what keeps the full-quality file in iCloud. The same goes
for files imported into a Shared Album or pasted while one is open. It always asks first, whatever the number of
files, and Post is the only way on: other people see a post as soon as it is made. The post is the
same as one of a library photo (#668): its screen-size file, or else the full-size one.

**Q75. How do the badges on photos look (#811)?** ✅ **Decided (2026-12-26):** Icon and text in a box of 55% black,
the lightest that still gives white text 4.5:1 on a white photo. Its corners follow Hyprland's rounding; marks
without text (an upload's arrow, the play sign on a map pin) stay round. The text is
10 px at every tile size, and the box is kept small by its icon (12 px) and height (16 px). Why not 9 px text: on a
monitor at scale 1 a capital is then under 7 pixels tall, and Chinese fills in, for a badge 2 px narrower. Not
chosen: no box, over a darkened edge of the photo (hard to read on snow), and LIVE as its icon alone, which only
says "photo".

**Q76. Does indexing go on when the computer runs on battery (#841)?** ✅ **Decided (2026-12-27):** Yes, until the
battery is below 20%. Then it pauses, and **Resume Indexing** still goes on. It is to be as fast as it can be
without wasting battery: an NVIDIA card is used as when plugged in, and without one two processor cores, which took the least
energy for each photo (#841). A few new photos take seconds, so search needn't miss them at 95%. A first index of a large
library does cost battery: on a small laptop, describing 1,000 photos took about 4.5 Wh. Not chosen: pausing at any charge, as before;
every core until it is low (heat, fans, a fast drain); only new photos (needs a rule for what is new). This changes Q58 and Q73.

**Q77. Which photo stands for a month, a year or a place (#843)?** ✅ **Decided (2026-12-27):** The best one by a score
from the image index and the catalog's facts, not the newest. Receipts, screenshots, blurry and undressed photos
come last; a favorite counts most, so that is how to pick a cover. The map, countries, states and towns prefer the photo
that shows the place, dates don't. Tiles crop around the faces. Albums keep iCloud's cover. Condition: the search
shelf opens no slower. Not chosen: the catalog's facts alone, which cropped receipts pass and which do little for
someone who seldom marks favorites; and learning from the user's favorites, which was no better at the first pick.

**Q78. Can a country and its state have the same cover (#867)?** ✅ **Decided (2026-12-27):** No, unless nothing else is
any good. The country gives way, as it has more photos to choose from, and takes its best photo of a day that no state's
cover is from. Not chosen: simply its next best photo (often the same scene seconds later), one of another state (poor
where nearly all photos are of one), a collage (too small on a tile), and states only after picking a country.

**Q79. How small a town does Chitra know, and may the program grow for it (#893)?** ✅ **Decided (2026-12-29):** Down to
500 people, in Info, search and on the Places map when zoomed in, for 5 MB (up to 10 MB was fine), as long as nothing gets
slower. Photos are named after real towns, not neighborhoods, and those inside a large city after the city. Only general
rules decide it (people, distance, GeoNames' kinds of places), none for a certain city or country. Next, a search for a
town also brings up the photos taken around it, after the town's own (#894): within 25 km of its edge, the closest town
first. A town that only has photos near it is offered, never assumed: many are common words. The 700 or so neighborhoods
of 15,000 people or more that the map already had stay: GeoNames files real cities such as Navi Mumbai and Ichikawa under
the same kind. A place picked in the map's search field gets a small marker with its name (#899), as the map has no room
for the names of thousands of them.

**Q80. Which file does each way out of Chitra give (#885)?** ✅ **Decided (2026-12-29):** Three rules instead of settings:
- *Copy and drag* give the photo as you see it, in a format other apps accept. A drag, or a copy of several, hands over
  files as they are, so it is instant: the original of an unedited JPEG, PNG, GIF or WebP, else iCloud's JPEG with the
  edits made in Photos. A copy of one photo is its picture, for pasting into a message or document, and since
  2026-12-29 its file too, which only file managers see (an owner report). No setting:
  `drag.format` (Q33) competed with the dialog's format and never applied to copying.
- ***Export…*** (`Ctrl+S`) is the one place to choose format, size and privacy. It remembers the last choices as app state
  in `settings.ini`, not in `config.toml` (Q31), so the export presets of Q6 wait until someone needs them.
- *Original* always means without edits, and says so: `Ctrl+Shift+S` saves originals in one step, and **Open With…** gives
  another app one.

Not chosen: keeping the setting and applying it to copying too; a location setting for all three, which could only clean
some of the formats a drag carries; and dragging with the dialog's last choices, which would convert photos while the
button is held. If dragging a HEIC or RAW original is missed, a modifier key held during the drag comes before a setting.

**Q81. Does `/` over a search's results start another search or add to it (#916)?** ✅ **Decided (2026-12-30):** Another
one, as in a browser's address bar: `/` and `Ctrl+F` select chips and text alike, and what is typed takes their place.
`End`, an arrow key or a click in the field first, or a pick from the shelf, adds to the search; `Esc` brings it back. Not
chosen: selecting only the text, as before, so that a new search needed the field cleared first; and a second `/` for the
chips.

**Q82. Does Chitra get an action to set a photo as the wallpaper (#203)?** ✅ **Decided (2026-12-30):** No. The command
line covers it (`chitra export`, then `omarchy theme bg set`), and the guide shows how. Not chosen: a menu item with a
confirmation and a shortcut, for something done rarely and only on Omarchy.

**Q83. Does the Arch package bring `uv`, which search runs (#927)?** ✅ **Decided (2026-12-30):** Yes, as a dependency:
installing should be as seamless as possible, and that is worth 47 MB. Not chosen: listing it as optional.

**Q84. What does Info show (#934, #43, #932, #931)?** ✅ **Decided (2026-12-30):** What Chitra already knows about a
photo, each part a way to more photos: the people in it (pointing at one shows their face), the text in it, its albums, the
direction the camera looked in, the photos from there that day and in other years, and who added it. Several selected photos
get a summary: people, albums and cameras. **Find Similar Photos** goes in the menus, not in Info. Condition: no slowdown
that matters, so nothing is read while the panel is closed, stepping through photos stays as fast, and a summary of more
than 10,000 photos keeps to dates and places. People in videos wait. Not chosen: sunset and light, and altitude.

**Q85. Backlog cleanup (2026-12-30).** ✅ **Decided (2026-12-30):** The backlog keeps only what is worth working
through. Dropped, though Q38 kept them: quick review (#37), iCloud links (#40), HDR (#45), panoramas (#46), visual goldens
(#59) and On this day (#32). Dropped as well: the library health page (#31), pinned searches (#228), and a setting for
scheduled syncs (#622), as the guide shows how to run `chitra sync` from your own timer. Lifting the MCP read limit (#516) is
closed until MCP can carry large files. Edge cases that were never reproduced and correct themselves, and test failures seen
once, were closed too; one that comes back is reopened with its evidence.

**Q86. How does a burst show (#29)?** ✅ **Decided (2026-12-31):** As one tile with its top photo and a count, chosen from a
web prototype of three. Moving the mouse across the tile, or `,` and `.` on it, flips through the frames; a click opens the
frame on show, with all frames in a strip under the photo. Delete on the tile asks: all of them, or keep only the top photo.
Frames picked in Apple Photos and favorited ones keep tiles of their own.
Not chosen: opening a burst out in the grid, which moves the photos below it each time, and a strip without the flipping.
**Changed (2027-01-01, #984):** **Bursts** in the sidebar has one tile for each burst and counts bursts, where it had every frame: a
wall of near-identical photos that didn't show where one burst ends. The stack there has all frames, and keeping only the top
photo also keeps favorites and picked frames. Not chosen: a heading per burst with its frames below, and a suggested best frame,
sorting by size or a review mode.

**Q87. How does search get more trustworthy (#992, #993, #994)?** ✅ **Decided (2027-01-01):** After an audit on a private
set of graded searches, four things. The goal is a search that can be trusted both when it finds and when it doesn't.
- *Quoted words* keep their exact matches first. Photos that only hold the words apart, or all but one of three or more,
  follow as **Partial matches** (#992). One or two plain words are never loosened: that brought over a hundred photos a
  search, most without the text. No matching of look-alike letters: it lowered every number.
- *The text of every photo is read* (#993), not only of photos that look like text: words on shirts, banners and shop
  fronts were mostly never read. Only photos that look like text get a larger image fetched for it. The cost is index
  time, once a photo.
- *Descriptions may come in two groups* (#994): **Best matches**, which a vision model has checked, then the list as it
  is today. Nothing is removed on a model's word: the one measured would have hidden every answer of one search in
  sixteen that had one.
- *That model is optional,* with a switch in Preferences, and only for computers with a GPU. It works while a search
  runs and never between searches.

Not chosen: a larger model for the index (two were measured, neither better on held-out searches), a larger checking
model (a little surer, four times slower), and a higher bar for what a description shows.

Open questions are GitHub issues labelled `needs-decision`. When one is decided, record the decision here with the next Q number and close the issue.
