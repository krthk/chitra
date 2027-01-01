# Albums

Part of [Architecture](../architecture.md).

## Album proposals

`chitra propose album` (`src/clipropose.cpp`, #436) lets a script or an AI agent suggest an
album without being able to write one. It calls `org.chitra.Library.ProposeAlbum(s title,
as ids, a{sv} platform_data) -> s` on the running app, starting it first if needed, and waits
for as long as the user takes, or for `--timeout` seconds; the app carries on either way. The
`propose_album` MCP tool waits 240 s by default, because agents give up on a call after minutes. The reply is the JSON object `--json` prints, and it is sent when the
proposal ends: created, cancelled, failed or refused.

`AlbumProposal` (`src/albumproposal.*`) holds the one proposal in memory; nothing is stored. It
checks the ids on the I/O pool (`CatalogDb::albumCandidates`), then opens
`AlbumProposalSheet.qml` through a `Loader`. Only the sheet's Create button leads to a write:
`album_create`, then one `album_add` with exactly the photos shown. No method on the bus can
confirm. The title comes from another program, so it is limited to 255 characters without
control characters or line breaks and shown as plain text, in four lines at most. A second proposal is refused while one is open.
Without `canAlbums` nothing is sent: the proposal is refused with the reason, or, while the
app is still connecting, the sheet shows with Create turned off. If the connection fails
(`libraries_failed`) or is lost while it asks, the proposal ends as `not_connected`, because
the sheet covers what could reconnect. Quitting answers an open
proposal as cancelled. The two writes are separate, so an app that quits between them can
leave the album empty.

## Adding to albums

`AlbumPicker` (`src/albumpicker.*`, `backend.albumPicker`, #573) adds library photos to an
album the user picks, or to a new one. `open()` takes the viewer's photo, the selection or the
focused photo (not in Years or Months, which don't show it), checks the ids as a proposal does, and keeps them with the albums offered until
the sheet closes, so a sync or another selection changes neither. `AlbumPickerSheet.qml` is
loaded while it is open. Only a row in it (`album_add`) or its Create button (`album_create`,
then `album_add` if there are photos) leads to a write; the menus, `A` and the buttons only open it.

Dragging photos onto a sidebar album (#574) is the other way in: `Backend::dropDragOnAlbum` adds
what was fixed when the drag began (the selection if the pressed photo is in it, else that photo,
or the viewer's) through `AlbumPicker::addDropped`, with the same checks and no sheet. A drop on a
Shared Album the sheet would offer (#779) stops short of that: the picker stays asking with
`dropPost` set, and the sheet opens at its Post step, so Post alone sends, as below.

Files dropped from other apps on a Shared Album that takes posts, imported into one or pasted while
one is open, are uploaded first and then posted (#670, Q74): a Shared Album keeps only a screen-size
copy, so the library is what keeps the full-quality file. `UploadController` always asks first (Post,
or Cancel, which sends nothing; no Undo window), then sends one `upload` with `post_album_id`. Once
iCloud holds a photo, the sidecar keeps its post in `shared_posts_waiting` (migration 025), in the same
transaction that removes its queue row. When the queue has nothing left to send, and after each sync,
`_post_waiting` posts what waits through the same run as `shared_album_add` (`_post_run`), holding its
slot, and passes over an album while files dropped on it still upload. Each photo leaves the list right
before the request that makes its post, so none is posted twice, even after a crash; one the run never
got to, whose post failed before that request, or that the catalog doesn't have yet, waits for the next
pass. Its
`shared_album_progress` and `shared_album_added` carry `from_upload`: `AlbumPicker` shows them in the
iCloud menu (with no Stop Posting) and says how they went as for the sheet's posts, naming a file
whose post failed by the `filename` its answer gives. It adds up an album's answers until the pass marks
one `last`, and then says how many still wait to be posted, if any.

Photos of the Shared Library are taken too, if they can be (#627). Albums belong to the Personal
library alone, and iCloud keeps a `CPLAsset` of the same record name in `PrimarySync` for some
Shared Library photos (it has `linkedShareZoneName` and no media). Photos' relation for such a
member is a `CPLContainerRelation` in `PrimarySync` named `<asset>-IN-<album>`, with the fields
of a Personal photo's, so the sidecar writes the one record for both. Read on a real account,
2026-12-24. Such a member never awaits a listing (below): no listing shows it, and the relation
feed alone adds and removes it.

Other Shared Library photos, recent ones above all, have no record in `PrimarySync` yet: an Apple
device makes it some hours after the photo is taken. iCloud takes a relation to one without it, but
Apple's devices then mark it deleted, and the photo leaves the album (#684). So the sidecar looks the
photos up in `PrimarySync` before it writes and sends nothing for those without a live record. Such a
Shared Library photo waits (#686, Q67): the reply lists it in `waiting`, it is kept in
`album_adds_waiting` (migration 022), and at the end of each sync that read every photo and listed the
albums, one pass sends the waiting photos the same way, with the same guards, checked again before each
batch. One with its record by then is added; one still without waits for the next sync; one that can't be
added any more, or that iCloud refused or may have taken, waits no more and is never sent twice. Cancel,
a pause, the session's end or the app's leaving (unless its work goes on) stops the pass before its next
request; what it never sent, or iCloud still turned down as busy, keeps waiting.
Waiting keeps no process running and starts no sync: it rides along with syncs that run anyway.
`album_waiting` tells the app what waits, which the iCloud menu shows with a Cancel
(`album_waiting_cancel`) while the sidecar is connected. A Personal Library photo without a record was deleted:
`not_addable`, as before. Chitra never makes the record itself.

`AlbumWrite` (`src/albumwrite.*`) sends those commands for both the picker and the proposal, and
sorts the reply into added, waiting (a Shared Library photo that a later sync adds, #686), not added
and not confirmed. It never sends anything again: a sidecar that exits, or a create
that fails, may have changed iCloud all the same, and the message says to check. The two take
turns: while one looks up photos, asks or writes, the other is refused. When `canAlbums`
goes, the sheet stays but can't send while the app is still connecting, and closes otherwise.

With `canSharedAlbums` the sheet also lists the Shared Albums with `can_post` (#632). Choosing one
only opens a step that asks; its Post button alone leads to `postTo()`, which sends one
`shared_album_add` through `AlbumWrite`. `addTo()` refuses Shared Albums and `postTo()` the user's
own. The picker stays busy until `shared_album_added`; meanwhile `SyncStatus.qml` shows its
progress, and **Stop Posting** sends one `shared_album_cancel`. The answer still ends the run, as
iCloud may be settling the last post.

## Deleting an album

**Delete Album…** in the menu of a user album's sidebar row asks in `DeleteAlbumSheet.qml`, then
`Backend::deleteAlbum()` sends one `album_delete` (#672). Folders have no menu.
A Shared Album's menu has Export Album…, and the ways to add files while it takes the user's posts (Q74).
The album stays in the sidebar until iCloud confirms, then leaves it, and the Library takes its
place if it was open; Back and Forward skip an album that isn't in the list. If the sidecar stops or
the user signs out before the answer, the message says to check. The sidecar keeps a stale listing from
[bringing it back](../sync-protocol.md#deleting-an-album-v24).

## Renaming an album

**Rename Album…** in the same menu asks for the name in `RenameAlbumSheet.qml`, and `Backend::renameAlbum()` sends one
`album_rename` (#33) with the name the user saw, so that a rename made elsewhere since isn't overwritten. The new name
shows at once. `showRenamedAlbum()` keeps it over album lists read before the catalog had it, and puts the old one back,
with a message, if iCloud turns it down or doesn't confirm it. One album is renamed or deleted at a time.
What the sidecar writes is in the [protocol](../sync-protocol.md#renaming-an-album-v33).

## Removing photos from an album

`AlbumRemoval` (`src/albumremoval.*`) takes photos out of the open album (Q69). It keeps the ids, the album and its
title from the moment the user acts, so the answer is told right wherever they are by then, and sends one
`album_remove` or `shared_album_remove`, never twice. The photos stay in view until iCloud confirms.

- **The user's own albums:** no question. The notice offers Undo, which goes through `AlbumPicker::addDropped`
  with the photos that were removed, also when others of them failed. It lasts as long as its message, and files
  added meanwhile take `Ctrl+Z` over. `Del` opens the delete question, which has **Remove from Album** as
  a third button in an album.
- **Shared Albums:** the posts' `album_assets.can_remove` is read off the GUI thread first, and `RemovePostsSheet.qml` asks for
  those the user may remove. The sidecar checks the same column again.

What the sidecar writes, and how it keeps a stale listing from bringing photos back, is in the
[protocol](../sync-protocol.md#removing-photos-from-an-album-v29).
