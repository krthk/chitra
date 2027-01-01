# Syncing and making changes in iCloud

Part of the [Chitra user guide](../guide.md).

## Syncing with iCloud

Chitra refreshes when its window gets focus or when you press `R`, never with
background polling ([your own timer](cli.md#keeping-up-on-a-schedule) can). The sidebar's iCloud menu offers **Sync Now** and
**Pause Sync**. `Shift+R` also pauses syncing, including
across restarts; photos you open still download. While an import of your library runs, a ring round
the cloud and a bar in the menu show how far it is. The menu says when Chitra last checked
iCloud, and if a sync couldn’t finish: the next one tries again, so nothing pops up over your
photos. Connection and sign-in problems show a prominent recovery action in the same menu.

### After you close the window

A sync that is still running, and photos still being added to iCloud, are finished after you close
Chitra. So is [getting search ready](cli.md#getting-search-ready), for the photos that are here by then, unless the
battery is [low](cli.md#getting-search-ready). Then nothing of it is left running. Opening Chitra meanwhile shows the progress and
restarts nothing. Whatever needs you waits until you open it: signing in, deletions held for you to confirm,
files added within the last seconds, which you could still undo, and photos that couldn't be put in their album,
which you can retry. While syncing is paused,
nothing goes on, but a change you just made to favorites, albums or deleted photos is finished first. New photos in iCloud are only looked for while Chitra is open, or when
[a command or an agent](cli.md#how-current-the-answers-are) asks about your library. Such a sync also finishes
what Chitra reads after the photos, such as the people and the faces you confirmed in Apple Photos, and then gets
the new photos ready for search, as after you close the window.

```console
$ chitra status
The Chitra window is closed. Work continues; `chitra stop` stops it.
  Syncing with iCloud (12000 of 48000)
  Uploading: 3 files left
  Indexing: finding faces (52000 of 61000)
Work continues after the window closes (icloud.work_after_close).
```

- `chitra status` shows what goes on and what waits for you. It starts nothing. `--json` prints
  `{"window", "working", "after_close", "sync": {"running", "phase", "done", "total", "pass":
  {"phase", "done", "total"}, "paused"}, "uploads": {"running", "left", "failed"},
  "posting", "index": {"running", "phase", "done", "total", "waiting_for"},
  "held_deletions", "waiting_for": ["sign_in", "deletions"]}`. `posting` is true while photos are posted to a Shared Album. `index` is about getting search ready without the window;
  while that is open, look in its iCloud menu. If photos wait although it isn't running, its `waiting_for` says for
  what: `sync` (indexing waits for the sync to end), `app` (the next start of Chitra), `battery` (it is low), `offline`, `room` (in the cache), `setting` (it may not
  download photos) or `downloads` (they didn't help lately).
- `chitra stop` ends the work, within a few seconds. The next start of Chitra goes on from there,
  except a post to a Shared Album: it ends, so check the album before posting the rest again.
  A change to favorites, albums or deleted photos that was still being sent ends too: make it again for the rest.
  It leaves alone a sidecar that an open Chitra window is connected to: it then changes nothing, says so,
  and exits with 1.
- To have the work end with the window, turn off **Finish work after closing** in Preferences.

What went wrong meanwhile is in `~/.local/share/chitra/chitra-sync.log`, without your Apple ID or
other private details. For getting search ready it is `index-after-close.log` beside it, of the last time.

### In the background

The cloud stays still. A dot on it shows when Chitra works in the background, or when a sync has run for a few
seconds; most are done sooner. The menu says at what: syncing, adding photos,
[indexing](cli.md#getting-search-ready), or, after a sync, updating photo details and people. Indexing and the
rest can take hours: you can go on using Chitra, and **Sync Now** doesn't wait for them.

**Sign Out…** is in that menu too. Chitra asks what to do with the library on this
computer:

- **Keep it** (the default): you can go on browsing it offline, and so can anyone else who
  uses this computer account. Waiting uploads continue when you sign in again.
- **Remove it**: deletes the downloaded photos and videos, thumbnails, face pictures, the
  catalog and its backups, and cancels waiting uploads. Photos in iCloud, photos you exported, the original
  files you picked for upload and your settings are not touched. Signing in again downloads
  the library.

Copies you made with **Open With…** stay until a day after they were last changed, since
the other app may still be editing them.

If you kept the library, the menu offers **Remove Library from This Computer…** while you
are signed out. If Chitra closes before a removal is done, it finishes the next time it
starts.

Chitra caches thumbnails and downloads full-size media on demand. Automatic cache
limits adapt to disk space; adjust them in Preferences (`Ctrl+,`). When the cache is
full, the files unused for longest are removed; iCloud keeps every original. Cached photos
stay available offline.

Photos you delete in iCloud go from Chitra too. If one sync reports an unusually large
number (more than 500 photos and more than 5% of the library), Chitra keeps them and
asks you first: review them, remove them, or choose **Not Now** to decide later.

## Making changes in iCloud

Chitra can change your iCloud library, and every change syncs to your other devices.
To keep Chitra read-only, turn off **Allow changes to iCloud** in Preferences, or set
`writes = false` under `[icloud]` in [Configuration](settings.md#configuration). The switch takes
effect at the next start. With writes on, you can:

- **Favorite** or unfavorite photos and videos with `F` or the viewer's heart,
  including in Shared Libraries.
- **Delete**: move them to Recently Deleted (`Del`), after confirmation. For a burst, choose
  between all of its photos and all but the top photo; to delete one frame, open the burst and go to it.
  In **Bursts** all of them includes your favorites and the frames you picked; if you keep only the top photo, those stay too.
- With several photos selected, both act on all of them, up to 500 at a time. If some aren't
  favorites yet, Favorite adds those; if all are, it removes them. Delete asks first, with the
  number of photos. Chitra can't restore them yet: use Recently Deleted on iCloud.com or an Apple
  device, within 30 days.
- **Put photos in an album**: press `A`, or choose **Add to Album…** in a photo's menu. It works
  on the photo you're on or the selected ones, up to 500 at a time, also in search results.
  Type to narrow the albums down or press `↓`, then press `Enter`, or click an album. Photos that
  can't go into an album, such as those of a Shared Album or one still uploading, are left out,
  and the sheet says how many. iCloud isn't ready to put the newest photos of the Shared Library
  in an album until some hours after they're taken (an Apple device has to see them first). Chitra
  keeps those waiting and adds them at a later sync. The iCloud menu shows how many are waiting,
  and **Cancel Adding** there leaves them out.
- **Drag photos onto an album** in the sidebar: the selected photos if you drag one of them,
  otherwise just the one you drag (also the photo in the viewer). A closed folder opens when you
  hold over it. Originals that aren't on this computer don't need to download for it, and the
  same limit of 500 applies. Dropping them on a Shared Album you may post to asks first, as
  below.
- **Post to a Shared Album**: the same sheet lists the Shared Albums you may post to below your
  own. Choosing one asks first, as everyone in that album will see the photos. What is posted is
  the photo with its Photos edits at about screen size, or the video; a Live Photo goes as a still. The
  location saved in a photo goes with it. The sidebar's iCloud menu shows how far it is, and
  **Stop Posting** there ends it.
- **Remove photos from an album**: open the album and choose **Remove from Album** in a photo's menu, for
  the photo you're on or the selected ones, up to 500 at a time. They stay in your library. **Undo** in
  the message that follows, or `Ctrl+Z`, adds them again; in an album you sorted by hand they may
  end up in another place. `Del` in an album asks whether to delete the photos or only
  remove them from it.
- **Take back a post from a Shared Album**: the same menu item, or `Del`. Chitra asks first, as the photos go for
  everyone in the album and this can't be undone. You can remove what you posted, and anything in an
  album you own. Photos in your library stay.
- **Create an album**: choose **New Album…** in that sheet, or the **+** beside **My Albums**
  for an empty one, which opens once iCloud has made it.
- **Delete an album**: right-click it in the sidebar and choose **Delete Album…**. Chitra asks
  first. Its photos stay in your library, but the album is removed from all your devices, and
  this can't be undone. Folders and Shared Albums can't be deleted in Chitra.
- **Rename an album**: right-click it in the sidebar and choose **Rename Album…**. If it was renamed on
  another device meanwhile, that name stays and Chitra says so. Folders and Shared Albums can't be renamed in Chitra.
- **Add photos and videos**: drop files or folders anywhere on the window, paste with
  `Ctrl+V`, or use the **+** above the photos (`Ctrl+Shift+I`). In a terminal, use
  [`chitra import`](cli.md#add-photos-to-icloud).
- **Add files to a Shared Album** you may post to: drop them on it in the sidebar, use its right-click
  menu there, or drop, paste or import them while it is open. Chitra asks first, then uploads them
  to your library, which keeps them at full quality, and posts each to the album once it is in
  iCloud, as above. The iCloud menu shows the posts going out.

New files go to the open album, otherwise the Library. To add them to a particular
album, drop on it in the sidebar or use its right-click menu (**Add Photos…**,
**Add Folder…**, **Paste into Album**). Dropping on **New Album**, which appears in the
sidebar while you drag, asks for a name and creates the album first.

Added files appear at once at their capture date and upload one at a time. `Ctrl+Z`
takes a batch back within 5 seconds, and folders or more than 50 files ask first.
Progress and failed uploads (with Retry and Discard) are in the sidebar's iCloud menu,
and the queue survives restarts and lost connections.

Hiding is planned behind the same switch. See the [roadmap and scope](../product.md) for
non-goals.
