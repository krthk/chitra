// The recording (diagnostics.record): when the user turns it on, Chitra keeps a record on
// this computer of what they do in it and how fast it answers, for an agent to read later
// (scripts/recording_report.py) and find slow spots and bugs. Nothing leaves the computer.
//
// Off (the default) nothing is set up: no thread, file, filter or handler, and every hook
// costs on(), one relaxed atomic load. On, recording an event is a fixed-size write into a
// ring of memory: no lock, allocation or disk I/O. A writer thread at the lowest priority
// turns the ring into JSON lines when the window loses focus or hides, the ring is half
// full, its texts fill three quarters of their half, the user marks a moment (!) or Chitra
// quits; it never wakes for anything else. The
// ring is a shared mapping of ring in ringDirectory(dir), on tmpfs (so a store into it never
// waits for the disk), and the next start writes out what a crash of the app left: it renames
// an unfinished ring to ring.recover.<session> and writes that out from a fresh ring, deleting
// it once the lines are on disk. A restart of the computer clears tmpfs, losing what wasn't
// written out yet. A ring written out in full is deleted when the session ends. Without a
// runtime directory, or with no room in it, the ring is in memory alone. A line that couldn't
// be written stays in memory for the next write (up to 8 MiB), and the ring isn't marked
// written until it is. A write is all or nothing: one that fails part way is cut back off.
// lock, beside the ring, is held while a process records into it; another Chitra records in
// memory meanwhile and touches no ring file.
//
// JSONL, <dir>/YYYY-MM-DD.jsonl (the local date of the write), files older than 90 days
// removed at start. The report reads this; keep it stable. Every line has "ev" (the kind),
// "s" (the session, 8 hex digits) and "t" (ms since the session started, 3 decimals, counting
// on while the computer sleeps, so wall + t is when it happened; a line's t is when its event
// began, so lines can come slightly out of order):
//   session    first line of a session: wall (local ISO-8601 with offset), pid, version,
//              commit, exe, installed (exe under ~/.local/lib/chitra/ or /usr/), host, qt,
//              platform, screens [{w,h,hz,dpr}], cpus, mem_mb, process_start_ms (negative:
//              before t=0), crash_recovery (an earlier session's events were recovered),
//              ring ("file", or "memory" when another process holds the ring, or there is no
//              runtime directory or no room in it: no recovery). Also kept in the ring, so a
//              session that crashed before writing anything still gets it.
//   milestone  name: main | qml_loaded | first_frame | catalog_ready
//   input      kind: click | dblclick | key | wheel; target "outer/inner" objectNames
//              (at most 4) under the pointer or of the focused item, "(Type)" when none
//              is named; key and text for keys, except in a password or other sensitive
//              field; repeat; frame_ms: to the next frame swapped, null when none came
//              within 1 s. A click or dblclick is timed twice, from its press when that
//              drew something before the release and from its release, and the longer is
//              kept: the time the button is held never counts. Its t is the release, or
//              the press when no release came. Wheel: the first after 300 ms.
//   frames     n, ms, late, worst_ms, hz: a burst of at least 3 frames, at most 1000 (a
//              longer one goes out in parts); a gap over 100 ms ends one, unless making
//              that frame took at least half the gap: then it is a late frame of the same
//              burst. late counts intervals over 1.5x the refresh interval
//   busy       ms: one pass of the GUI event loop over 8 ms
//   view       view, album, viewer, index, search (the query: each chip as [kind:label],
//              then the words)
//   image      tier: thumb | preview | display | region; asset (composite key); from:
//              memory | disk | download; ms (asked to delivered or failed); decode_ms; w;
//              h; ok; placeholder: true when a stand-in was shown for a file that couldn't
//              be decoded (ok is then false). Display and region always, thumb and preview
//              when slow (30 ms), failed, a placeholder or downloaded
//   loads      tier: thumb | preview; from: memory | disk; ms: {"16-24": n, …}: how many took how
//              long, quick ones too, since the last such line (1024-2048 has the slower ones as
//              well). Written with each flush, so a crash loses those since the last. Only images
//              that were shown
//   notice     text, len        error   text, len
//   log        text, without the Diagnostics log's "[HH:mm:ss] " prefix
//   qt         level: warning | critical | fatal; category; text (2000 a session, then
//              one qt_capped line)
//   sync       phase            focus   state: active | inactive | hidden | shown
//   shelf      the shelf under the search field: action: open | close | pick; reason (close):
//              outside (a press elsewhere) | escape | search (Enter) | focus (the keyboard
//              left) | view (the viewer or Places); kind (pick): person | place | year |
//              recent | dates (Dates…) | stretch (chosen in the date picker). Which one isn't
//              recorded: the view event's search has the chips
//   mark       the user pressed ! to keep what just happened
//   mem        rss_mb, hwm_mb, user_s, sys_s, reason: written with each flush
//   dropped    n: events lost because the ring filled faster than it was written out; with
//              reason "write", lines given up because writing kept failing
//   strings_full  the session's texts no longer fit: later ones read "(full)"
//   quit       the session ended normally
//   ended      clean: false; the session's events were recovered after it didn't quit
//   index      `chitra index-after-close` (its session has proc "index"): state start, then
//              state end with why (done | nothing_to_do | asked_to_stop | failed) and ms, at
//              the start's t; a failure is also an error line ("no-uv" when uv is missing)
//
// The sync server (chitra-sync, sync/src/chitra_sync/recording.py) writes to the same files
// once a client's hello carries record: true, until it exits. Its session line has proc
// "sync", pid, host, version, installed (its code under ~/.local/lib/chitra/ or /usr/),
// python, commit (from the app or command that started it, else none) and
// process_start_ms. Its lines go out 5 s after the first one waiting, at 256 waiting, at the
// end of a run and at exit (waiting at most 0.5 s for the file then), never per photo; an
// uncaught exception goes out at once. Only its writer thread waits for the file:
//   server     what: start | client (kind: app | guest | sync | status | stop | read;
//              clients) | left (kind, clients) | alone (the window left while sync or
//              uploads went on: sync, uploads) | work_ended | exit (why: signal |
//              no_client | done | updated | stop)
//   run        phase start: mode, why (app | guest | read | upload | queued (asked for while
//              one ran) | owed (a guest's or read's, once the session was resumed)), window (an
//              app was connected); phase end, at the start's t: also outcome (done | failed |
//              stopped | error | read_only: the photos and albums were read and the app's later
//              passes left, as no window was open | yielded: its passes gave way to a sync
//              queued meanwhile), ms, seen, changed, deleted, skipped;
//              partial (both lines): recording started while the run went on, so it is
//              timed from then, though seen, changed and deleted count the whole run
//   zone       one step of a run in one zone, at its start: zone, how (changes | crawl |
//              albums_listed | albums | recently_deleted | a backfill phase), ms, seen;
//              complete: false when the step raised, gave up before its work was done (a
//              lookup that failed, left to the next sync; a delta not read to its end), the
//              run's stop or failure cut it short, or a pass gave way to a queued sync
//   request    one HTTP request to Apple: endpoint (an API's operation, the last two parts of
//              a CloudKit, sign-in or setup path such as records/query; "asset" for a file on
//              iCloud's servers; else the host alone), zone, ms, status, bytes, attempt and
//              backoff_ms (the request sent again after waiting, not a lookup before it), error
//   write      a batch of catalog rows: rows, ms, wait_ms (its own transaction's wait for the
//              write lock; none when it needed no transaction)
//   skipped    at a run's end, per type and reason (the exception's type, or not_found):
//              n, examples (up to 3 record names), text (the first one's message), mode
//   download   tier, ms, outcome (ok | on_disk | failed | requeued | cancelled), bytes,
//              error, attempt, refetched (asked for a new link)
//   download_queue  tier, n, depth (fetches pending), priority
//   stall      what: sync | downloads; waited_s: work pending 60 s without progress (said
//              once per stall). Progress: a download ended or bytes came in; a sync read a
//              page, a batch or a face crop, or moved its phase
//   icloud_write  kind: favorite | delete | album_create | album_add | album_delete | album_rename |
//              album_remove | shared_album_remove | upload; n, done, failed, outcome, error, ms
//   exception  type, where (the thread), text (the traceback)
//   dropped    n: lines lost because the queue (20000) filled; with reason "write", lines
//              given up because writes kept failing (8 MiB are kept for the next)
//   quit       the server exited
// The server's free text (errors, tracebacks) goes through redact.py, as the Diagnostics log
// does, and no line carries a token, cookie, password or Apple ID.

#pragma once

#include <QJsonObject>
#include <QString>
#include <QStringView>

#include <atomic>
#include <cstdint>
#include <ctime>

namespace chitra::rec {

namespace detail {
inline std::atomic<bool> g_on{false};
}

// Whether a recording runs. The only cost hooks pay while it doesn't.
inline bool on() { return detail::g_on.load(std::memory_order_relaxed); }

// CLOCK_BOOTTIME in ns, the clock every event is stamped with. Unlike CLOCK_MONOTONIC (and
// Qt's timers and event timestamps, which aren't comparable with it) it counts on while the
// computer sleeps, so an event's time after a sleep is still the session's start plus t.
inline int64_t now() {
    timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// First thing in main(): the main milestone's time.
void markMainEntry();

// $CHITRA_RECORD_DIR, else $XDG_STATE_HOME/chitra/recording (~/.local/state/chitra/recording).
QString defaultDirectory();
// Whether config.toml at configPath (or CHITRA_RECORD) turns the recording on: for the commands,
// which have no Backend. The sync server they talk to records too then (hello's record).
bool configured(const QString &configPath);

// Where the ring for dir is kept: $XDG_RUNTIME_DIR/chitra/recording-<hash of dir's path>, so
// each recording directory has a ring of its own. Empty without a usable XDG_RUNTIME_DIR.
QString ringDirectory(const QString &dir);

// Maps the ring, writes out what an earlier session left there, and starts the writer.
// info holds what only the GUI thread knows (version, exe, screens…) for the session line.
// False, and nothing changes, when the directory or ring can't be set up or a recording runs.
bool start(const QString &dir, const QJsonObject &info);
// Writes out the rest and a quit line, marks the ring written, and unmaps it.
void stop();
// Wakes the writer to write out what is recorded. reason is a string literal.
void flushSoon(const char *reason);
// The id of text in this session's strings (0 for empty text). Takes a lock: not for hot
// paths. The strings live in two halves: once one is three quarters full, a write-out
// clears the other and new texts go there.
uint32_t intern(QStringView text);

enum class Milestone : uint8_t { Main, QmlLoaded, FirstFrame, CatalogReady };
enum class InputKind : uint8_t { Click, DoubleClick, Key, Wheel };
enum class ImageTier : uint8_t { Thumb, Preview, Display, Region };
enum class ImageFrom : uint8_t { Memory, Disk, Download };
enum class Focus : uint8_t { Active, Inactive, Hidden, Shown };

// Each records one event when on(), and does nothing otherwise. Times are now() values.
void milestone(Milestone name, int64_t t);
// For Click and DoubleClick, t is the release and pressMicros the time the press took to its
// frame, 0 when it drew nothing before the release. released false: no release came, t is the
// press and no later frame is its own.
void input(InputKind kind, uint32_t target, uint32_t key, uint32_t text, bool repeat, int64_t t,
           uint32_t pressMicros = 0, bool released = true, uint32_t holdMicros = 0);
// A mouse press as it happens, so that a crash before its release still shows it. The click
// recorded later (holdMicros: its t less this one) takes its place.
void inputPress(InputKind kind, uint32_t target, int64_t t);
void inputFrame(int64_t t); // the next frame after input(): gives inputs their frame_ms
void frames(int64_t start, uint32_t n, int64_t duration, uint32_t late, int64_t worst, uint32_t refreshMilliHz);
void busy(int64_t start, int64_t duration);
void view(uint32_t view, uint32_t album, bool viewer, int index, uint32_t search);
// placeholder: a stand-in was delivered because the file couldn't be decoded (not ok).
void image(ImageTier tier, ImageFrom from, uint32_t asset, int64_t asked, int64_t decode, int w, int h, bool ok,
           bool placeholder = false);
// A thumbnail or preview shown from memory or disk: counted by how long it took, which needs no event.
void load(ImageTier tier, ImageFrom from, int64_t took);
void notice(const QString &text);
void error(const QString &text);
void log(const QString &text);
void qtMessage(QtMsgType type, const char *category, const QString &text);
void sync(const QString &phase);
// detail: a close's reason, or a pick's kind.
void shelf(const QString &action, const QString &detail);
void focus(Focus state);
void mark();
// The image index after the window closed (`chitra index-after-close`): its start (began 0), and
// its end, with why it stopped, timed from began.
void indexRun(int64_t began, const char *why);

// The frames of a window as bursts (the frames event). Plain state: one thread's own.
struct FrameBursts {
    struct Burst {
        int64_t start = 0;
        uint32_t frames = 0;
        int64_t duration = 0;
        uint32_t late = 0;
        int64_t worst = 0;
    };
    // A frame swapped at t, its making begun at began (0: unknown). True, with the burst
    // in done, when a burst is complete: one a gap ended, or one 1000 frames long.
    bool swapped(int64_t t, int64_t began, uint32_t refreshMilliHz, Burst *done);

private:
    Burst m_burst;
    int64_t m_last = 0;
};

// Tests: ends the session as a crash would, without writing out the ring or marking it.
void abandonForTest();
// Tests: while set, the writer leaves rings to recover as they are.
void skipRecoveryForTest(bool skip);
// Tests: how many times the writer has written out the ring, successfully or not.
uint64_t flushesForTest();
// Tests: the ring's size in events.
uint32_t capacityForTest();
// Tests: while held, a ring half full doesn't wake the writer.
void holdWriterForTest(bool hold);
// Tests: optional hook called inside put() right before claiming a slot (claimed=false) and
// right after claiming it (claimed=true), to exercise lapped/contended interleavings (#753).
void setPutPauseHookForTest(void (*hook)(uint64_t idx, bool claimed));

} // namespace chitra::rec
