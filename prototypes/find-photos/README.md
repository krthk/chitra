# Chitra — Browse or ask

Round two replaces the time ribbon and programmatic recipe with two surfaces:

- **Browse with lenses:** media, favorites and explicit Refine controls for capture dates, library, duration and exclusions; album scope and sorting stay visible.
- **Ask Chitra:** a natural-language interaction study with five scripted examples, clarification, follow-up refinement, unavailable-agent recovery and two image-privacy approaches. It does not call a model.

The shared 48-asset library is fictional. Filtering/sorting operate on real fixture identities. Water matches are authored labels, not AI recognition. The selected-thumbnail flow previews consent and enforces 1–4 chosen candidates; nothing is uploaded. Press `/` to focus Ask. Video tiles are still previews.

## Run and check

From the repository root:

```sh
python -m http.server 4873 --bind 127.0.0.1 --directory prototypes/find-photos/dist
node --test prototypes/find-photos/model.test.mjs prototypes/find-photos/assistant.test.mjs
node --check prototypes/find-photos/dist/app.js
```

Open http://127.0.0.1:4873. No package installation/build. Imagery is bundled; optional Google Fonts has system-font fallbacks.

Try the four task shortcuts. In Ask, compare “Keep pixels local” with “Selected thumbnails,” then request water photos. Choose thumbnails and preview the fixture matches. Try “Photos from summer” and the unavailable-agent simulation. All language behavior is visibly marked scripted. Copy feedback into the conversation; it is not submitted.

The private Site uses `dist/` and `.openai/hosting.json`. [AGENT-SEARCH.md](AGENT-SEARCH.md) explores a real Omarchy integration and provider boundaries. Owner choices remain #120/#123; intelligence implementation requires #34's approved design. [PLAN.md](PLAN.md) has acceptance criteria; [QA.md](QA.md) records evidence and limits. [Image provenance](dist/assets/SOURCES.md).
