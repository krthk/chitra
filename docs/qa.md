# Developing with QA

Read [AGENTS.md](../AGENTS.md) and the
[QA skill](../.agents/skills/chitra-qa/SKILL.md) during planning, not just before
release. They apply to any agent implementing the desktop application.

A normal feature plan includes:

| Acceptance criterion | Fixture / risk | Check | Evidence |
|---|---|---|---|
| Jumping to March 2019 shows March photos after resize | Fixed multi-year catalog; recycled delegates | Window click, visible asset identity, ready image and red fixture pixels | Qt test, PNG |
| Missing original recovers without blocking browsing | Controlled download failure | Sidecar/backend integration test, then successful retry | Test output |
| New custom control works without a mouse | Keyboard focus and accessibility semantics | Qt input test and applicable desktop accessibility check | Automated log + manual result |

Implement the relevant regression with the feature. Run focused tests while
iterating, then the standard gate before handoff:

```bash
./bin/qa pr
./bin/qa release       # includes representative theme/language/RTL UI variants
./bin/qa sanitizer     # separate Debug ASan/UBSan build
```

The runner configures/builds, lints QML, runs all CTest suites, stages an install,
checks the staged executable's CLI and offline render, and checks the Python
sidecar entrypoint. Install dependencies as documented in README first. Runs use
private temporary HOME/XDG directories and offline software rendering. Commands
have timeouts; failure stops later checks, which are marked NOT_RUN. No automatic
retry or real-account login occurs. Existing `bin/test` remains usable.

Each run creates a new private `build/qa/<timestamp>-<profile>/` directory with a
Markdown scorecard, JSON results, CTest JUnit, logs, UI PNGs, and source identity.
Use `--output /new/path` for another destination; existing paths are refused to
prevent stale evidence reuse. `--jobs N` controls build parallelism. Dirty runs
are labelled: they verify the working tree, not necessarily the named commit.
The runner also fails if tracked sources change while it runs. Do not share
artifacts without checking their contents. Reports are retained locally in the
ignored build tree and uploaded by CI even when checks fail.

The release profile's PNGs require visual review; automated screenshots alone
do not establish acceptable layout. Headless PASS does not establish real
Wayland/portal/clipboard integration, GPU performance, live iCloud behavior,
screen-reader usability or package upgrades. Use the
[release checklist](../.agents/skills/chitra-qa/checklists/release.md) to record
applicable evidence and gaps. CI blocks on executable failures; hosting branch
protection must require its check to prevent merges outside that policy.

For C++ memory checks, the sanitizer profile enables AddressSanitizer and UBSan
and disables leak detection for framework process-lifetime allocations. It does
not substitute for a leak investigation or a thread sanitizer. Run it separately
from performance measurements.

Automation architecture: use Qt Test against real QML and synthetic SQLite/local
images, alongside Python sidecar tests. Keep external services behind controlled
boundaries. `QAbstractItemModelTester` checks the row model during UI operations.
If future exploration needs remote control, evaluate Qt automation tools such as
Spix or Squish before maintaining a custom socket protocol.
