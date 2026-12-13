# Contributing

Thanks for your interest! Chitra is maintained by one person, who uses it every day
and keeps its scope small on purpose.

## Bugs and ideas

[Open an issue](https://github.com/krthk/chitra/issues/new/choose). Before you post
a screenshot or log, remove personal photos, names, places and your Apple ID. For
security problems, follow [SECURITY.md](SECURITY.md) instead.

For ideas, check the [non-goals](docs/product.md#non-goals-to-prevent-bloat) and
[parked items](docs/product.md#parked--dropped) first. They are settled for now.

## Pull requests

**Please ask on an issue before you write code.** Changes nobody has agreed on may be
closed, however good they are. Issues labelled `help wanted` are ready to pick up:
leave a comment first so two people don't do the same work. Small fixes to docs or
typos need no issue.

1. Build Chitra as described in the [README](README.md#install).
2. Make one focused change, with a test that fails without it. Use only made-up
   photos and data, never a real library.
3. Run `./bin/test`, then `./bin/qa --container pr` (needs podman). It runs the same
   checks as CI; [docs/qa.md](docs/qa.md) has the details.
4. Open a pull request with a [Conventional Commits](https://www.conventionalcommits.org/)
   title, such as `fix(viewer): keep zoom when the window resizes`.

CI also compares speed and memory with the current version and fails on regressions;
see [docs/benchmarking.md](docs/benchmarking.md).

[AGENTS.md](AGENTS.md) holds the full conventions. It is written for coding agents but
applies to everyone. You may use AI tools; you are responsible for what you submit, so
read it, test it and be ready to explain it.

Contributions are under the [MIT license](LICENSE).
