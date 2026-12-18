# Contributing

Thanks for your interest! Chitra is maintained by one person, who uses it every day
and keeps its scope small on purpose.

## Bugs and ideas

[Open an issue](https://github.com/krthk/chitra/issues/new/choose). Before you post
a screenshot or log, remove personal photos, names, places and your Apple ID. For
security problems, follow [SECURITY.md](SECURITY.md) instead.

For ideas, check the [non-goals](docs/product.md#non-goals-to-prevent-bloat) and
[parked items](docs/product.md#parked--dropped) first. They are settled for now.

Describe the impact and any workaround; you don't need to estimate engineering
effort. The maintainer sets Type (Bug, Feature or Task) and applies priority and size
labels before work starts.
[The issue rubric](docs/issues.md) explains triage and when a discovery belongs
in the current task. Maintainers and agents use the
[work-item template](.github/ISSUE_TEMPLATE/work-item.md).

## Pull requests

**Please ask on an issue before you write code.** Changes nobody has agreed on may be
closed, however good they are. Issues labelled `help wanted` are ready to pick up:
leave a comment first so two people don't do the same work. Small fixes to docs or
typos need no issue.

1. Build Chitra as described in the [install guide](docs/install.md#build-from-source).
2. Make one focused change, with a test that fails without it. Use only made-up
   photos and data, never a real library.
3. Run `./bin/test`. Any new user-facing string must use `qsTr(...)`/`tr(...)` and have
   translations in every `src/i18n/*.json` catalog (`python3 scripts/i18n.py missing` lists
   what needs translating). CI runs broader checks once the maintainer approves the run;
   [docs/qa.md](docs/qa.md) explains how to reproduce them.
4. Open a pull request with a [Conventional Commits](https://www.conventionalcommits.org/)
   title, such as `fix(viewer): keep zoom when the window resizes`.

CI also compares speed and memory with the current version and fails on regressions;
see [docs/benchmarking.md](docs/benchmarking.md).

[AGENTS.md](AGENTS.md) holds the full conventions. It is written for coding agents but
applies to everyone. You may use AI tools; you are responsible for what you submit, so
read it, test it and be ready to explain it.

Contributions are under the [MIT license](LICENSE).

## Publishing safely

Use a GitHub noreply email for commits if you want to keep your personal address
private. Check both the author and committer shown by `git show --format=fuller`;
changing Git settings does not remove metadata already published.

Before pushing, run `python scripts/publication_check.py files` and
`gitleaks git --log-opts=--all --redact=100` with
[Gitleaks](https://github.com/gitleaks/gitleaks). The file check rejects account
data even if it was force-added past `.gitignore`. Neither check can establish
that a screenshot is safe: inspect its pixels and metadata yourself.

The security workflow runs these checks, an OSV audit of locked Python dependencies,
and CodeQL for C++, Python and Actions on PRs and weekly. OSV receives only dependency
names and versions. You can run its check with
`python scripts/publication_check.py dependencies`; network errors fail the check.
CodeQL's C++ analysis runs without a build, so it complements the compiler and
sanitizer rather than proving full coverage. All scanners have blind spots.
