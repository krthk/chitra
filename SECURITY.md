# Security

Chitra handles your Apple account session and your photos, so security reports
come first.

## Reporting a problem

Please **don't open a public issue**. Use
[Report a vulnerability](https://github.com/krthk/chitra/security/advisories/new)
on GitHub, which only the maintainer can see. Say what you did, what happened and
which commit or version you ran. One person maintains Chitra in their spare time,
so a reply can take a few days. Fixes go to the latest version only.

Never send your password, a two-factor code, or anything from
`~/.local/share/chitra/icloud-session`, not even in a private report. Those files
can give access to your iCloud account.

## If your session may have leaked

1. Sign out in Chitra, or delete `~/.local/share/chitra/icloud-session`.
2. Change your Apple Account password at <https://account.apple.com>.

## What counts

Especially: anything that exposes a password, session or photo; anything a shared
album, photo or server response can make Chitra do; and anything that could delete
or change photos in iCloud or on disk.

Problems in Apple's services or in [pyicloud](https://github.com/timlaing/pyicloud)
belong with those projects, but tell us too if Chitra makes them worse.
