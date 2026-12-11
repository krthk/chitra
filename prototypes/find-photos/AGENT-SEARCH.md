# Agent-assisted finding — exploration, not an approved implementation

Owner feedback, 2026-12-11: the time ribbon duplicates the native right-side time rail; the recipe bar feels programmatic. Retain the promising lens direction, explore more explicit filters and a separate agent-assisted search. Explore both request-only interpretation and selected-thumbnail inspection. No approval to transmit personal media or start the intelligence release is implied. Decisions: #120 and #123; intelligence design gate: #34.

## Recommendation and priorities

1. **P1 — ordinary filters that work by themselves.** Media type, favorites, album, date range, capture/added ordering, and duration where known. The existing timeline rail handles time navigation. Both manual and agent paths use one validated query representation and one virtualized result grid.
2. **P1 — ask the configured agent to shape a search.** Natural language in, visible filters and photos out. A short clarification when intent is ambiguous; a follow-up such as “only favorites” retains scope. Keep the agent out of ordinary scrolling and filtering. Submit requests explicitly; do not invoke inference on every keystroke.
3. **P2 — bounded read-only search tools.** Let an agent query counts and ask a useful follow-up rather than guess. Make the same tools usable from an external agent session, with an explicit action to show the resulting query in Chitra. This is more useful than maintaining a separate in-app chatbot and a second query engine.
4. **Decision required — visual evidence.** Metadata cannot answer what a photo depicts. Compare a local derived index against selected-thumbnail inspection. Do not pretend a coding-agent subscription supplies a visual library index.

## What Omarchy supplies today

The installed `omarchy-default-agent` reports `claude`. The installed `/usr/bin/omarchy-agent-prompt` forwards a prompt into `omarchy-agent`; that launcher selects a harness/account and opens its terminal. It is not a uniform machine-readable request/result API. Its normal launch paths also use differing permission policies. Do not reuse the full desktop launcher as the permissions boundary for photo search.

[Omarchy's AI manual](https://omarchy.org/manual/ai/) documents chosen agents and their launchers. [Claude's programmatic guide](https://code.claude.com/docs/en/headless) documents CLI execution, structured output, streaming and conversation continuation. [Codex app-server](https://learn.chatgpt.com/docs/app-server) provides a separate RPC integration. [OpenCode's SDK](https://opencode.ai/docs/build/sdk/) provides another host interface. These are viable adapter surfaces, not a shared Omarchy inference API. Reusing a CLI does not establish that every plan/model supports embeddings, images, unlimited requests or a third-party embedded workflow; verify the selected provider's current terms and installed version before implementation.

Start with a Claude adapter because it is the owner's chosen harness. Discover its executable and use supported CLI/session configuration; do not extract tokens or modify global agent settings. Treat other adapters as explicit follow-up scope, with a clear unsupported-provider fallback to manual filters.

## Small live feasibility spike

A headless call through the configured `claude` CLI successfully returned this exact structured plan for the fictional request “Favorite videos under 30 seconds, capture date newest first”:

```json
{"type":"video","favorite":true,"durationMaxSeconds":30,"sort":"captured-desc"}
```

The process ran in an empty disposable directory with no built-in tools (`--tools ""`), no MCP servers (`--strict-mcp-config` plus an empty config), user/project settings excluded, hooks disabled, no session persistence and a 45-second guard. No library records or images were supplied. Exit code 0, `is_error` false, exact schema output matched. Raw evidence is retained locally at `/tmp/chitra-agent-spike-corrected.json`; the executed command is in `/tmp/chitra-agent-spike-corrected.py`.

The first attempt used `--bare`, which the installed help explicitly says bypasses OAuth/keychain auth and requires an API key/helper. It returned `Not logged in · Please run /login`; no login was attempted. Removing that OAuth-incompatible flag, while retaining explicit tool/MCP/settings restrictions, allowed the normal configured CLI authentication to work. First-attempt evidence is retained at `/tmp/chitra-agent-spike.json`. No credentials were extracted or global configuration changed.

This is one real interpretation check, not an NL quality evaluation, enforced OS sandbox demonstration, image-capability test, latency benchmark or embedded UI integration. The webpage remains scripted. Full adapter isolation, account compatibility and error handling still need design and tests.

## Proposed boundary

```mermaid
flowchart LR
    UI[Native filter and search UI] --> Bridge[On-demand search helper]
    Bridge --> Agent[Configured agent adapter]
    Agent --> Plan[Proposed structured query]
    Plan --> Validate[Chitra validates allowed fields]
    Validate --> Catalog[Local catalog query]
    Catalog --> Grid[Existing virtualized grid]
```

The native C++ process owns rendering and local catalog reads. A separate, on-demand search helper owns agent invocation; provider inference may use the network. Keep it distinct from `chitra-sync`, whose responsibility remains iCloud auth/sync. New network behavior in this helper requires an explicit architecture decision before implementation. No GUI-thread agent I/O, startup agent process or persistent polling. Stop the helper when unused; requests have cancellation and bounded work.

For the first step, send only the user's text, the filter schema, date/time context and supported capabilities. Receive a validated query or clarification. Execute the query locally. This keeps catalog records and result IDs out of the provider for simple planning; requests may still contain private names or places. Album resolution can be local, with local suggestions when the spoken name is ambiguous. Do not send the entire catalog as context.

For a later tool loop, expose bounded catalog operations through an app-owned broker: capabilities, resolve album, count/search by a validated query, and explicitly show results. Counts, album titles and metadata returned to a cloud agent become provider-visible data; the UX and policy must say so. Tool annotations or a “read-only” prompt are insufficient enforcement. The broker checks every operation and field; no arbitrary SQL, shell, filesystem browsing, iCloud writes or broad catalog handles. The exact adapter isolation must be demonstrated with contract tests before claiming those guarantees.

## Two image privacy approaches

| Approach | What leaves the machine | What it can find | Main trade-off |
| --- | --- | --- | --- |
| Request-only metadata planning | Typed request and filter vocabulary; optional permitted metadata in a later tool loop | Type, favorite, album, known dates/duration; GPS-derived places where present | Cannot infer subject, person or text in pixels |
| Local visual index, later | Cloud interpretation text if used; image pixels remain local | Ranked content matches within indexed coverage | Model download, derived storage, progressive coverage, processing and retrieval quality; #34 design approval still required |
| Selected-thumbnail inspection | Explicitly chosen reduced images plus prompt and minimal identifiers, to the displayed configured provider | Content matches within those chosen candidates | Consent, network latency/usage, provider image support; cannot search unseen candidates |

Selected-thumbnail inspection begins with local narrowing, then shows the exact images, provider and count before sharing. Enforce a small budget at the broker and validate every returned ID against the permitted candidate set. Display “reviewed N selected candidates,” never “searched your library.” Metadata stripping/re-encoding and provider retention disclosures need design work. Cancellation stops further work but cannot retract images already sent. The demo uploads nothing and uses authored labels to demonstrate matching.

People/object/scene recognition and OCR remain under #34. A local derived index fits the cache rule; naming people introduces the already identified iCloud-data question. This document is not `docs/intelligence.md` and does not approve starting that release.

## Failure, recovery and evidence needed before native work

- Missing/unsupported agent, expired auth, offline/timeout: show a short recoverable error, retain current results/filters, offer manual browsing. No login prompt during background or automated work.
- Ambiguous seasons/year, unknown album, missing duration/GPS: clarify or disclose missing metadata; do not silently reinterpret or classify unknown duration as zero-length.
- Invalid output/tool arguments, stale responses or cancellation: reject the result; bind requests to a generation and catalog revision so a late response cannot overwrite a newer search.
- No matches: preserve criteria and suggest a specific removable filter; never silently broaden the search.
- Visual ranking: expose coverage and inspected candidates; model output is evidence to evaluate, not ground truth. Use fixed image fixtures and relevance evaluation.
- Contract tests: malformed/unauthorized tool calls, attempts at writes or arbitrary paths, selected-ID bounds, cancellation and reconnect, auth failure, partial index, follow-up scope, deterministic asset identity/order. Native window tests must exercise real input and rendering. Measure startup/idle cost and 300k catalog performance independently from agent latency.

The current web study exercises manual filters and a few scripted language branches only. It proves neither provider integration nor sandboxing, visual recognition or native performance.
