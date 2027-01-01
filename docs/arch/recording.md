# Usage Recording

Part of [Architecture](../architecture.md).

## Usage recording (Q64)

An opt-in record of real use, for an agent to find slow spots and bugs ([Q64](../product.md#owner-decisions)). The
setting `diagnostics.record` (`CHITRA_RECORD`) is off by default and takes effect at the next start. Nothing is sent
anywhere: the files stay in `$XDG_STATE_HOME/chitra/recording` (`CHITRA_RECORD_DIR` overrides it).

- **Off costs nothing.** No thread, file, event filter, signal connection or message handler exists; the few hot
  paths that record (`ThumbImageProvider`) test one atomic flag. CI's bench runs with it off.
- **On, recording doesn't distort what it measures.** An event is a fixed-size write into a ring of slots, claimed
  with one atomic increment, from any thread, with no lock or allocation. Strings (object names, notice text) are
  interned once, off the hot paths, into one of two halves of a string space: the writer moves to the other half as
  one fills, so long sessions keep their text.
- **A crash of the app loses nothing.** The ring is a `MAP_SHARED` mapping of a file on tmpfs,
  `$XDG_RUNTIME_DIR/chitra/recording-<hash of the recording directory>/ring`, so a store into it never waits for the
  disk (a page of a file on btrfs being written back can hold a store until the write ends). It is allocated in full
  before it is mapped; without a runtime directory, or with no room in it, the ring lives in memory instead and can't
  be recovered. It holds its session's first line too. A ring that wasn't stopped cleanly becomes
  `ring.recover.<session>` at the next start; the writer writes it out, marks that session as not ended cleanly, and
  deletes the file only once the lines are saved. A ring written out in full is deleted when the session ends.
  Restarting the computer clears tmpfs, so a crash of the whole system loses what wasn't written out yet. Lines that
  can't be written wait in memory for the next write, and the ring isn't marked as written until they are.
- **No polling.** A writer thread at the lowest priority sleeps until the window goes inactive or hidden, the ring
  is half full, a mark is made or Chitra quits. It then turns events into JSON lines in `recording/YYYY-MM-DD.jsonl`
  and adds a memory and CPU sample. Files older than 90 days are deleted at start.
- **What is recorded for every feature:** each click, double-click, key and wheel gesture with the object names
  under it and the time to the next frame (keys typed in password or code fields keep only their timing; a click
  is timed twice, from its press if that drew something before the release and from its release, and the longer is
  kept, so the time the button is held never counts); bursts of frames with the late ones; event-loop iterations over 8 ms;
  view, viewer and search changes; the search shelf opening, closing (and why) and the kind of what is picked
  there; image loads by tier and where they came from (a quick thumbnail or preview is only counted, by how long it
  took); notices, errors, the Diagnostics
  log and Qt warnings; sync phases; focus; startup milestones; marks (`!`). The exact fields are the comment at the
  top of `src/recorder.h`, which is the contract with the report.
- **The report:** `python3 scripts/recording_report.py` reads the files and prints Markdown for an agent. It leads with
  what got worse in the newest build compared with earlier ones, then the slowest interactions, what happened around
  each mark, notice and error text by length, Qt warnings, and a Sync section: runs and zone steps against the previous
  build (only runs that were done, whole, and steps not cut short are timed), requests that failed or were sent
  again, records skipped by reason, download failures by tier, stalls and exceptions, and what went on while no window
  was open. By default it reads only the installed app's sessions on
  this computer: development and test builds run with the same settings and would mix in.
- **The sync server records too.** Each client's `hello` (and the socket's `sync` line from `chitra-sync sync`) carries
  `record`, its own `diagnostics.record`. The first `true` turns `chitra_sync/recording.py` on, and it stays on until the
  server exits, so a sync, uploads and downloads that go on after the window closes are in the record. It writes its
  own session (`"proc": "sync"`, with the commit of the build that started it, from `CHITRA_COMMIT`) into the same day
  files, appending under the same `flock`. Off, nothing is set up: no thread, file, hook or patch, and each hook tests
  one module flag. On, events go into a bounded queue (20000, then counted as dropped), and a writer thread writes them
  out 5 s after the first one waits, at 256 waiting, at the end of a run and at exit, and otherwise sleeps. Only the
  writer waits for the file, so a lock another process holds on it never holds up a command; exit waits at most 0.5 s.
  Lines a write couldn't take are kept for the next (8 MiB, as in the app). What it
  records is per request, run, zone, batch or download, never per photo: HTTP requests to Apple (by patching
  `requests.Session.send` once it is on, with the attempt and wait of a request sent again; only an API's path is kept,
  anything else is named by its host), runs and each zone step (a run under way when recording starts is marked
  partial; a step that raised, gave up before its work was done (a failed lookup left to the next sync, a delta not
  read to its end) or that the run's stop or failure cut short is marked incomplete, as is a pass that gave way to a
  queued sync, whose run ends `yielded`),
  catalog write batches with their wait for the write lock, records skipped (summed per reason at a run's end, with
  three examples, each run its own), downloads by tier and the queue's depth, iCloud writes, the server's clients and
  why it exits, a stall (sync or downloads pending 60 s without progress, checked only while they are pending), and
  any uncaught exception, written out at once with the end of its traceback. Free text goes through `redact.py` whole, before
  it is cut to length; no token, cookie, password or Apple ID is recorded.
- **The image index after close** (`chitra index-after-close`) records its own session (`"proc": "index"`) when its
  config has the recording on: when it started, how long it ran, why it stopped and a failure's text.
- **Adding to it:** a feature whose slow or failing case doesn't show in those events records its own, through a typed
  function in `chitra::rec` (in the sidecar, `recording.event`), behind `rec::on()` (`recording.on`), and documents the
  fields in `recorder.h`. UI tests check that a real input produces the events the report relies on; the sidecar's
  `tests/test_recording.py` does the same against the fake CloudKit.

