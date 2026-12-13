# Sync status and direct actions

> Partly superseded the same day by Q23 in [product.md](../../product.md): the
> header action shows only when useful, and the popup has a pause switch.

Approved through the owner's option-C prototype review and instruction to implement.

The 220px sidebar header must keep Chitra readable regardless of sync messages.
Place a fixed-size status icon at the trailing edge; it opens information only.
Place a directly accessible Pause/Resume or Retry action before it. Auth issues
get a prominent callout above Library, with Sign In, Enter Code or Retry opening
the corresponding existing flow in one click. Preserve a grid callout when the
sidebar is hidden so recovery never disappears.

Use five shapes: arrows for all sync work, plain cloud for authenticated idle,
circled pause for a deliberate pause, the same cloud with slash when iCloud
cannot be reached, and a warning triangle for auth attention. Paused is neutral;
only attention uses the theme's warning color. Labels and focus rings use the
theme foreground, including explanatory text. No new dependencies or modules.

Attention outranks unreachable, then pausing/sync work, paused and connected.
Pause remains an independent saved preference: reconnecting/signing in never
clears it. Shift+R always toggles pause, even while offline or signed out.
Resume remains available while a checkpoint stop winds down (PR #103).
Downloads still work while catalog updates are paused. Do not claim a completed
sync, offline OS state, last-check time, or any backend state we do not know.

The status icon has a >=32px target and a 19px glyph. All controls support real
mouse/key input and accessible names. Announce core-state changes politely,
without announcing every progress increment. The details popup closes with
Escape/outside click and restores keyboard focus without trapping users away
from the direct actions. Stop sync animation when the window is inactive/hidden.

Alternatives considered: always-visible status under the brand (readable but
uses navigation space), pinned footer (quiet but easier to miss), and status
popover (selected). The owner refined the last choice so actions stay outside
the popover and attention becomes an inline callout. Claude's independent
review refined icon meaning, neutral paused color, contrast and state handling.

| Outcome | Fixture/state | Automated check | Visual/manual evidence |
|---|---|---|---|
| Brand never overlaps controls; status stays fixed | All states, 720/1120px, en/da/RTL, dark/light | Real-window geometry and painted text containment | Three synthetic screenshot composites |
| Core icons differ and render | Connected/working/paused/unreachable/attention | Glyph pixel differences, ready images/canvas; state assertions | Icon crops at native scale |
| Actions are one click away | Signed out, 2FA, blocked auth, offline, active, pausing | Real input against existing mocked sidecar; protocol and dialog outcomes | Attention and detail popup crops |
| Pause persists and reconnect honors it | Paused plus auth/offline; quick toggle | Existing backend/sidecar regressions plus window Shift+R | No real account |
| Details are optional and keyboard accessible | Open popup, Escape, Tab, Enter | Real window focus and accessibility interface checks | Native screen reader NOT_RUN unless available |

No sync-protocol changes, polling, extra state persistence or new timestamps.
