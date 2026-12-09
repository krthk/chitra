# Working on Chitra

Chitra is a C++/Qt Quick Linux desktop application with a Python iCloud sidecar.
Read `docs/architecture.md` for the current design. If `docs/ROADMAP.md` is present,
read its library model, performance constitution and feature gate before roadmap
work; report unavailable measurement tools rather than claiming those gates pass.

## Plan → implement → verify → hand off

For application features, bug fixes, refactors and release preparation, read
[the Chitra QA skill](.agents/skills/chitra-qa/SKILL.md) **during planning**, before
choosing tests. It also applies when another agent hands you implementation work.
It is a role/runbook any coding agent can perform, not a separate required service.

- Plans include observable acceptance criteria, relevant risks, fixture/state,
  automated checks, and any additional desktop/live checks. Keep scope proportional.
- Implement regression tests with the behavior. For a bug, demonstrate that the
  test detects the faulty behavior; don't use UI labels as the only oracle.
- Before handing back application changes, run `./bin/qa pr`. Investigate failures;
  do not retry until green, silently skip checks, or weaken assertions to ship.
- Before releases, run `./bin/qa release` and complete applicable items in the
  skill's release checklist. An offline PASS alone is not release approval.
- Hand off the commit/dirty state, change summary, verification command and
  scorecard path, plus remaining failures, skips, and desktop/live gaps. Mark
  features complete only when their acceptance criteria have evidence.
- Preserve unrelated changes. QA never authorizes publishing, installing packages,
  changing the user's desktop settings, or using real iCloud credentials.

Documentation-only edits need link/content review; the full application gate is
optional. Agents that do not auto-discover `.agents/skills` must read the linked
file directly. CI runs the executable gate independently of agent compliance.
