# Filter and agent-search exploration

Refs #120, #123, #13, #14, #15 and #34. Standalone web design study: no iCloud connection or native implementation.

## Owner feedback and scope

The owner rejected the time ribbon because the native rail already navigates time, and found the recipe bar too programmatic. Explore an explicit Lens dock and a separate natural-language, agent-assisted search. The owner requested comparison of both image-privacy approaches: keep pixels local versus explicitly selected thumbnails. No native implementation or image transmission has been approved. Full local intelligence remains behind #34's design gate.

Recommendation: P1 manual filters, then request-to-metadata interpretation with the selected agent; P2 bounded read-only tool iteration. Selected-thumbnail inspection and local visual indexing need a separate decision (#123). Feasibility, adapter boundaries, trade-offs and recovery are in [AGENT-SEARCH.md](AGENT-SEARCH.md).

| Outcome | Fixture/state | Automated check | Browser/live evidence |
| --- | --- | --- | --- |
| Explicit media, favorite, album/library, date and duration filters compose | Fixed fictional 48-asset library | Model tests assert IDs, counts and AND combinations | NOT_RUN: browser unavailable |
| Captured/added chronology differs and reverses | Old capture added recently, tied dates | Exact ordered IDs and tie ordering | NOT_RUN |
| Language request produces ordinary filters | Five explicitly scripted requests | Known asset identities; follow-up scope preservation | NOT_RUN; no AI connected |
| Ambiguity leads to clarification | “Photos from summer” | No query before choice; exact dates/asset after choice | NOT_RUN |
| Catalog-only mode cannot claim visual recognition | Water request without image access | Capability branch returns no matches | NOT_RUN |
| Thumbnail review requires explicit candidates and bounded scope | 1–4 selected photos, out-of-scope/duplicate IDs | Consent branch; ID validation; authored matches within selection; empty result | NOT_RUN; uploads nothing |
| Missing agent/unsupported request preserves last results | Simulated unavailable, unknown language | No replacement state on failed interpretation | NOT_RUN |
| No matches can recover without losing explicit scope | Conflicting filters | Empty result and deterministic default query checks | NOT_RUN |
| Light/dark, narrow layout and keyboard selection/focus | Shared demo fixture | Syntax/resource checks only | NOT_RUN |

Prototype imagery is public stock with fictional metadata; video tiles are still previews. AI answers and content matches are scripted fixtures. Native QA profiles are N/A for this isolated web change; a prior native CI pixel failure remains open as #124. No 300k performance or provider integration claims.
