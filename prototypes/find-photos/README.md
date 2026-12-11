# Chitra — Ways to find

Three interactive design concepts for owner feedback, sharing one fixed, fictional 48-asset library:

- **Lens dock:** photo-backed media lenses plus stackable favorites and refinements. Recommended primary surface.
- **Time ribbon:** capture-date histogram, two mouse/keyboard range handles, exact dates and month/year shortcuts.
- **Recipe bar:** readable structured choices and a keyboard token query. Press `/` to focus it.

All concepts share state. Album scope, personal/shared library, media type, favorites, duration, screenshots, date range and sort order change actual asset identities. Click a tile to inspect capture/add dates. Sort by date captured or added to iCloud, ascending/descending, or video duration. Filters are temporary; nothing writes to iCloud or personal storage. Clips are still previews.

## Run

From the repository root:

```sh
python -m http.server 4873 --bind 127.0.0.1 --directory prototypes/find-photos/dist
```

Open http://127.0.0.1:4873. No package installation or build step. Imagery is bundled; Google Fonts is optional, with system-font fallbacks.

```sh
node --test prototypes/find-photos/model.test.mjs
node --check prototypes/find-photos/dist/app.js
```

## Review

Try the four task shortcuts below the playground. Switch concepts without losing filters; reverse chronology; inspect an old photo with a recent added date; combine album and favorites; remove a chip; recover from zero results. Test dark/light and a narrow viewport. Feedback can be copied into the conversation; it is not submitted to a server.

Native feature decisions remain in [#120](https://github.com/krthk/chitra/issues/120); existing implementation scope is in #13, #14 and #15. No native app behavior changes here. See [PLAN.md](PLAN.md) for acceptance criteria and [QA.md](QA.md) for verification limits. Stock imagery provenance is in [SOURCES.md](dist/assets/SOURCES.md).
