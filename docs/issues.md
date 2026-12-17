# Creating and triaging issues

Use this rubric for issues created by people, agents and automation. An issue
records one outcome someone can accept or reject; it is not a diary of work.
Keep small issues short. GitHub is the backlog; don't duplicate it in docs.

## Keep it in this task or file an issue?

Search open **and closed** issues and active PRs first, using the symptom and
affected area. Read likely matches, not just their titles. Add evidence to an
existing issue when it describes the same outcome. Check assignees, branches and
worktrees before taking work. Never touch another agent's uncommitted changes.

| What you found | Action |
|---|---|
| Work required to satisfy the current acceptance criteria, including callers, fixtures, regression tests, failure/recovery handling and docs | Keep it in scope. Don't file a follow-up to defer required correctness or QA |
| The same root cause in sibling code | Fix and test it with the current bug. Reassess scope if it crosses into a risky subsystem |
| Small, verified, behavior-preserving cleanup encountered along the way | Include as a separate commit, verify at the tier it touches and mention it in the PR. No separate issue needed |
| Independent user outcome, optional improvement, deferred phase, or a larger cleanup | Create a separate issue and link it from the current PR. Same file or subsystem does not make it the same task |
| A scope, UX, dependency, binary-size or performance trade-off the owner must decide | Create a focused `needs-decision` issue with options and a recommendation. Stop dependent work; continue independent work |
| A separate issue blocks the current task | Link both directions and state `Blocked by #N`. Complete the prerequisite separately or agree a revised scope; don't mark the original task complete |
| An unexplained failure or suspected bug | Record observations and a bounded investigation goal. Label hypotheses as hypotheses; don't claim a root cause or retry until green |
| A duplicate, settled non-goal, or parked idea | Link the existing issue or product decision. Don't create another implementation issue or reopen a settled decision without the owner |
| A potential security vulnerability | Use [SECURITY.md](../SECURITY.md), never a public issue |

**Test for splitting:** could this be accepted, shipped or rejected independently
without leaving the current outcome incomplete? If yes, split it. A quick fix can
still need its own issue; a necessary regression test belongs in the current fix.
Data loss, iCloud writes, migrations and auth are never incidental cleanups.

Examples: fixing cancelled exports also needs cancellation tests; adding export
presets is separate. Correcting stale export instructions can ride along as a
docs commit; changing account/cache ownership cannot.

## Type, labels and triage

Every triaged issue has exactly one native **Type** (`Bug`, `Feature` or `Task`),
plus the actual GitHub labels below. Writing a Type in the body does not set the field.

| Type | Use for |
|---|---|
| `Bug` | Confirmed incorrect behavior or a regression |
| `Feature` | A new user-facing capability |
| `Task` | Bounded investigations, owner decisions, documentation, maintenance and QA infrastructure |

Classify by the deliverable, not the title prefix or a label alone. For example,
reproducing a suspected playback leak is a Task; fixing a confirmed playback
defect is a Bug. Reclassify when investigation changes the scope. Use the three
default Types; do not add custom ones.

Keep existing `bug`/`enhancement` labels for compatibility with current tooling.
Type does not replace priority, size, risk or readiness labels.

| Dimension | Rule |
|---|---|
| Priority | Exactly one of `P0`, `P1`, `P2`, `P3`, `P4`, `future`; explain why in one sentence |
| Size | Exactly one of `size:S`, `size:M`, `size:L`, `size:XL`; include tests, QA and docs in the estimate |
| Intent | At least one existing label: `bug`, `enhancement`, `documentation`, `question`, `qa`, `perf-debt`. Use `enhancement` for technical improvements without a broken contract |
| Risk or readiness | Add `icloud-writes`, `accessibility`, `needs-decision`, `help wanted` or `good first issue` when applicable. `perf-approved` is owner-only approval, never a triage shortcut |

Put the affected area in the title/body (`viewer`, `grid`, `sync`, `catalog`,
`cache`, `qa`, etc.); don't invent a new label for each component. Use GitHub
assignees and linked PRs for ownership rather than adding status labels.

### Priority (P0–P4 and `future`)

Priority is urgency and user impact (owner decision Q32, #196). Roadmap context
belongs in the issue body, not in the label.

| Label | Meaning |
|---|---|
| `P0` | Immediate data-loss or release emergency |
| `P1` | Broken primary workflow, or a release blocker |
| `P2` | Normal scheduled work |
| `P3` | Lower-impact improvement |
| `P4` | Optional polish |
| `future` | Needs its own design before work starts |

Pick the level that fits the impact, and say why in one sentence with the impact,
workaround and release-blocking status. Don't infer priority from the size of the
diff. `future` does not authorize work on parked items or non-goals.

**Transition.** The labels used to name roadmap stages (P0 foundations, P1
daily-driver table stakes, P2 Photos-on-Mac parity, P3 low priority, P4 delight).
Open issues keep their old labels until they are re-triaged, which happens
separately; nothing is relabelled in bulk. Until an issue is re-triaged its label
may still reflect that roadmap stage, so read the body for impact. When you touch
such an issue, you may re-triage it under the new meanings and say so. New issues
always use the new meanings.

Size labels currently mean: S about a day (including smaller work), M 2–4 days,
L 1–2 weeks, XL a major release. Split XL implementation work into independently
verifiable issues. If the solution is unknown, estimate a bounded investigation
and its deliverable instead of guessing an implementation size. Mark estimates
as provisional when uncertainty remains.

Agents and maintainers set Type and apply labels when creating issues. External reporters
describe impact; they need not estimate engineering effort or know the roadmap.
Maintainers triage their reports before pickup. New reports and automated alerts
may temporarily lack Type/priority/size; they are **untriaged**, not ready work.
Automation must preserve human Type and labels when updating an existing issue. An alert
with unknown scope needs triage, not an invented size.

The public forms supply default Types and intent labels; maintainers may reclassify
them during triage. Form answers become issue text; they
do not dynamically assign priority/size labels ([GitHub form syntax](https://docs.github.com/en/communities/using-templates-to-encourage-useful-issues-and-pull-requests/syntax-for-issue-forms)).
This rubric is a review rule, not automated enforcement. CLI/API-created issues
also need review; disabling blank issues would not enforce their contents.

## Minimum useful issue

Use the [work-item template](../.github/ISSUE_TEMPLATE/work-item.md) for agent and
maintainer work, including bugs, investigations and decisions. The public bug and
idea forms collect reports which a maintainer can develop into ready work.

- **Title:** `type(area): observable problem or outcome`. Preserve existing
  feature IDs but don't mint new ones. Avoid proposing an unverified fix as fact.
- **Problem and evidence:** who is affected, trigger, expected/actual behavior,
  version/commit, and minimal reproduction or sanitized evidence. Distinguish
  observed facts from hypotheses. For features, describe the unmet job. Say what
  was not reproduced or checked.
- **Triage:** Type, affected area, priority rationale, size and uncertainty, impact,
  workaround, and release-blocking status where relevant.
- **Scope and links:** one outcome, explicit exclusions, source PR/issue,
  duplicates checked and dependencies. Name the discovery's origin so the next
  agent can reconstruct why it was split out.
- **Acceptance and verification:** observable pass/fail criteria with a synthetic
  fixture/state and a check for each row. Cover failure and recovery where
  applicable. Use the [change-risk table](../.agents/skills/chitra-qa/checklists/change-risk.md)
  for app work. Name desktop/live evidence needed, or say why it is N/A. At
  creation these are planned checks, not claims of passing results.
- **Decision issues:** ask one explicit question, show realistic options and
  trade-offs, recommend one, and state what is blocked. `needs-decision` is not
  permission to implement the recommendation.

An investigation may finish with a reproduction, measurements and a go/no-go
recommendation rather than a code fix. Define that deliverable before starting.
For bugs, plan a failing-before/passing-after regression and the missing fixture,
test or process coverage that let it escape. Assert asset identity or fixture
pixels when relevant, not UI text alone.

Keep bodies proportional: a typo needs a sentence and content review, not a QA
matrix. Never include account details, session files, real photo metadata,
machine paths, hostnames or real-library screenshots. Inspect attachment pixels
and metadata as well as text before publishing.

## Create, pick up and close

1. Search for duplicates and check [product scope](product.md#parked--dropped).
2. Apply the scope rule above. For a new issue, fill the template, set Type
   and apply real labels. External contributors still need the owner's agreement
   before coding.
3. Review the body, Type, labels and attachments for privacy and missing evidence.
4. Create with a body file so Markdown/newlines survive shell quoting:

   ```sh
   gh issue create --type Bug --title 'fix(viewer): explain unavailable media offline' \
     --label bug --label P2 --label size:S --body-file /tmp/chitra-issue.md
   ```

   Copy the template body without its YAML front matter, fill every applicable
   section, and replace the example's title, Type and labels with your own.
5. Read back Type, labels and body with `gh api repos/krthk/chitra/issues/N`.
   Link the created issue from the source task. Before pickup, ensure scope, Type, labels, acceptance
   checks and owner decisions are complete, and no other agent has claimed it.
6. During work, update the issue if scope, evidence or estimates change. A blocked
   issue stays open. Priorities and estimates can change with new evidence; say why.
7. Close implementation work through its merged PR (`Closes #N`) when acceptance
   criteria and required gates pass. Include evidence and any optional NOT_RUN
   gaps. Don't close just because code builds.
   Close duplicates with a canonical link; rejected work with the owner's reason.
   Record owner decisions in `product.md` and link any implementation follow-up.

When reviewing the backlog, triage missing Type/labels first, then recheck stale
issues against current behavior and decisions. Preserve their history and
feature IDs. Don't guess priorities or close old issues without evidence.
