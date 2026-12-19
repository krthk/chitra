# Release evidence checklist

Record a row for each applicable check: PASS / FAIL / NOT_RUN / N/A, evidence,
commit or artifact hash, environment, and reason for N/A. NOT_RUN is not PASS.
Any open P0/P1 (crash, data loss/security issue, or broken primary workflow) blocks
release. Issues not yet re-triaged under the new priority meanings (see
[docs/issues.md](../../../../docs/issues.md#priority-p0p4-and-future)) may carry an old
roadmap label: judge those by impact, not by label. Record lower-severity exceptions and an explicit owner decision.

- [ ] `./bin/qa release` passes on the exact candidate commit (including the
  25k-item uneven-date scale fixture and generated `release-checklist.md`).
  Inspect dirty/tree stability metadata; a dirty run does not establish that the
  tagged source passed.
- [ ] Open the dark/light, English/Danish/Arabic RTL PNGs. Review clipping,
  overlap, contrast, focus, overlays, thumbnails and viewport/month agreement.
  The fixture matrix is representative (dark-en, light-en, dark-da, light-ar),
  not an exhaustive Cartesian product of all themes and languages.
- [ ] `./bin/qa sanitizer` for C++ changes; document any unavailable sanitizer
  coverage. It checks invalid accesses/UB, not all leaks or data races.
- [ ] On the supported Wayland desktop (initially Omarchy/Hyprland), run
  `./bin/qa desktop` and record Qt, compositor, GPU/driver, actual Qt
  renderer/device, resolution and scaling. Test resize, narrow/wide, focus
  switching, keyboard shortcuts and suspend/resume. Offscreen rendering and
  `nvidia-smi` alone do not establish hardware rendering.
- [ ] Copy/paste an image and drag a file into another app; verify its contents.
  Open/cancel/complete actual portal pickers, including an export write failure.
- [ ] Keyboard-only pass and accessible names/roles/actions for changed custom
  controls; screen-reader verification when accessible semantics changed.
- [ ] Exercise rapid view switches, mid-scroll resize, old-month jump, catalog
  updates while browsing, missing/corrupt images, offline operation, sidecar exit,
  auth failure and restart recovery. Promote new reproducible failures to tests.
- [ ] Measure applicable performance budgets against a fixed large fixture and
  hardware baseline. Record workload, warm/cold state, elapsed measurement window,
  idle CPU/RSS, growth after repeated browsing, startup/scroll latency and pending
  work. If `bin/bench`/watchdog tooling is absent, record that gap and
  use documented reproducible measurements; do not invent benchmark results.
- [ ] Rehearse the release build ([docs/qa.md](../../../../docs/qa.md#shipping-a-release)) and
  follow the [install guide](../../../../docs/install.md)'s install, update and removal steps with the files it produced, in a
  clean Arch container or VM: both the package and the archive, bundled
  resources, sidecar discovery, upgrade a synthetic prior-version catalog/cache,
  and uninstall. The CMake staged smoke does not certify the installer or upgrades.
- [ ] If authorized and relevant, run `./bin/qa live-probe` (and any manual
  real-iCloud smoke for newest assets, shared libraries, original download and
  offline recovery). Mocked tests cover auth/2FA routinely. Record an unavailable
  live session as NOT_RUN; never use real credentials in CI or store them as
  artifacts.
- [ ] Review logs/screenshots for private data before sharing, link retained
  evidence, and record unresolved issues. Credential grep alone is not proof of
  privacy. Publish only under the separately authorized release process.
- [ ] Run `python scripts/publication_check.py files`,
  `python scripts/publication_check.py dependencies`, and a full-history Gitleaks
  scan. Review author/committer metadata and artifact pixels separately.
- [ ] Inspect the actual release archive for MIT, Qt use notices, LGPLv3 and
  GPLv3 texts, and the sidecar license. Build its standalone sidecar wheel/sdist
  and confirm both include MIT metadata and the license. Preserve dependency
  license files; inventory any newly bundled libraries/plugins/codecs and meet
  their source/notice requirements. Shared system libraries must remain replaceable.
  Confirm staged Python trees contain no local-origin `direct_url.json` metadata
  or bytecode carrying build-machine paths. The Arch package recompiles caches
  with installed filenames so imports retain their startup benefit.
