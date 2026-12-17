# Settings placement study

Interactive web prototypes for the three alternatives in [#317](https://github.com/krthk/chitra/issues/317). This is a design artifact, isolated from the Qt app and its build/install paths. No owner choice has been recorded.

From the repository root:

```sh
python -m http.server 4317 --bind 127.0.0.1 --directory prototypes/settings-placement
```

Open http://localhost:4317, or http://localhost:4317/?option=2 to start with the app menu expanded. The three tabs reuse the same library, styling, and interaction state. Option 2 opens its menu when selected so the proposed contents are immediately visible; click the brand to close/reopen it.

Try:

- Open Preferences from each placement. In the app menu, also open Keyboard shortcuts, Diagnostics, and About Chitra.
- Switch dark/light and wide/compact, collapse the sidebar, and compare access to settings.
- Select syncing/offline to check header density and recovery. No network or account is connected.
- Use Ctrl+comma, S, D, ?, Escape, and the app menu's arrow/Home/End keys.
- Browse sample albums, open a photo, and change grid grouping.
- Expand the preview to see the app without the study controls (Escape exits fullscreen).

Preferences changes last only until page reload. Export and Places are bounded placeholders; their native flows, native desktop rendering, video playback, and real sync are outside this placement study. Photo counts reproduce the 100-item showcase context; the web gallery uses a 36-image subset. The prototype includes proposed settings to make the dialog realistic; they do not change the native product.

## Acceptance and evidence

| Outcome | Fixture/state | Check | Native/live evidence |
|---|---|---|---|
| Compare all three settings placements without a footer row | Same CC0 gallery | Browser clicks and visible controls; inspect screenshots | Owner comparison pending |
| See a realistically populated app menu | Preferences, shortcuts, diagnostics, About | Click all entries, assert matching dialog and return focus | N/A |
| Settings remains keyboard accessible | Sidebar shown/hidden, all placements | Ctrl+comma and menu arrows/Escape | Native Qt behavior not implemented |
| Compare light, dark and compact states | Theme/size toggles | Browser layout assertions; screenshot review | N/A |
| Header controls fit and recover from offline | Synthetic syncing/offline/connected | Geometry assertion; Retry preserves gallery | No live account needed |
| Photos render and navigation selects known media | Local CC0 subset | Decode all images; Favorites opens photo-01 | N/A |

`check.mjs` uses development-only Playwright, externally supplied; no product dependency is added. Install Playwright in a disposable directory if it is not already available, and provide its module URL using `PLAYWRIGHT_MODULE`. Provide `CHROME_PATH` when using an existing Chrome instead of Playwright's bundled browser. With the preview server running:

```sh
PLAYWRIGHT_MODULE=/path/to/playwright/index.mjs CHROME_PATH=/path/to/chrome \
  node prototypes/settings-placement/check.mjs
```

Default evidence directory: `build/settings-prototype/` (scorecard and three screenshots). Override with `PROTOTYPE_EVIDENCE`; override the server URL with `PROTOTYPE_URL`.

The native Qt/sidecar suites, native release rendering matrix, startup/performance checks, accessibility assistive-technology checks, and live-account checks are NOT_RUN: the prototype does not change app behavior, code, dependencies or packaged resources. A selected design needs its own implementation and native QA.

## Media

The 36 preview JPEGs are resized, metadata-stripped derivatives of the repository's curated CC0 fixture pack. `assets/sources.json` preserves their upstream source, artist and license references. No real photo library is used. All CSS, icons, scripts, and media are local; no runtime third-party requests.
