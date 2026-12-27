#include "recorder.h"

#include "config.h"

#include <QDate>
#include <QDateTime>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSysInfo>
#include <QThread>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace chitra::rec {

namespace {

constexpr char kMagic[8] = {'C', 'H', 'I', 'T', 'R', 'E', 'C', '2'};
constexpr uint32_t kVersion = 2;
constexpr uint32_t kCapacity = 32768; // events; a power of two
constexpr size_t kHeaderBytes = 4096;
constexpr size_t kSessionOffset = kHeaderBytes; // the session line, kept for recovery
constexpr uint32_t kSessionMax = 8192;
constexpr uint32_t kArenaBytes = 1 << 20;
constexpr uint32_t kHalfBytes = kArenaBytes / 2;
constexpr uint32_t kFullId = 0xffffffffu; // "(full)": a text that found no room
constexpr uint32_t kWaitingMax = 16;
// n1 of an input: a click with its release; one whose release never came (t is the press);
// a press put in the ring so that a crash before its release still shows it.
constexpr uint32_t kReleased = 0, kUnreleased = 1, kHeldPress = 2;
constexpr int kMaxTextChars = 2000;
constexpr int kQtCap = 2000;
constexpr int64_t kFrameWithinNs = 1000000000; // an input without a frame by then gets null
constexpr qsizetype kUnwrittenMax = 8 << 20; // lines kept for a write that failed

enum Kind : uint16_t {
    kMilestone = 1, kInput, kInputFrame, kFrames, kBusy, kView, kImage, kNotice, kError, kLog,
    kQt, kQtCapped, kSync, kFocus, kMark, kStringsFull, kIndex, kShelf,
};

// One slot of the ring. seq is idx + 1 once the event idx is complete, written last, and
// (idx + 1) | kWriting while its producer writes it. A producer takes the slot only from an
// earlier event's seq, so one that was lapped, or finds an earlier producer still writing,
// drops its event rather than mixing its fields with another's (#753). Every field is atomic
// (relaxed: plain moves), so the writer may read a slot while a producer that lapped it writes
// it; seq read again tells it to drop the copy.
constexpr uint64_t kWriting = uint64_t(1) << 63;

struct Event {
    std::atomic<uint64_t> seq;
    std::atomic<int64_t> t;
    std::atomic<uint32_t> word; // kind | a << 16 | b << 24
    std::atomic<uint32_t> s0;
    std::atomic<uint32_t> s1;
    std::atomic<uint32_t> s2;
    std::atomic<uint32_t> n0;
    std::atomic<uint32_t> n1;
    std::atomic<uint32_t> n2;
    std::atomic<uint32_t> n3;
};
static_assert(sizeof(Event) == 48, "events stay small");
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free,
              "the ring is shared memory: its atomics must be lock-free");

// The start of the ring file. The session line follows at kSessionOffset, the events at
// kEventsOffset, the session's strings after them.
struct Header {
    char magic[8];
    uint32_t version;
    uint32_t capacity;
    uint32_t eventSize;
    uint32_t arenaSize;
    uint32_t session;
    uint32_t clean; // 1 once a session stopped and everything was written out
    int64_t startNs; // now() (CLOCK_BOOTTIME) at t = 0
    uint32_t sessionLength; // bytes of the session line at kSessionOffset
    uint32_t sessionWritten; // 1 once the session line is on disk
    // Lines for every event before done are written, except the inputs listed here, which
    // still waited for a frame.
    uint32_t waitingCount;
    uint32_t reserved;
    uint64_t waiting[kWaitingMax];
    alignas(64) std::atomic<uint64_t> head; // the next event's index
    alignas(64) std::atomic<uint64_t> done;
};
static_assert(sizeof(Header) <= kHeaderBytes, "the header fits its page");

constexpr size_t kEventsOffset = kSessionOffset + kSessionMax;
constexpr size_t kArenaOffset = kEventsOffset + size_t(kCapacity) * sizeof(Event);
constexpr size_t kTotalBytes = kArenaOffset + kArenaBytes;

// An event as the writer copied it out of the ring.
struct Copy {
    uint64_t idx;
    int64_t t;
    uint16_t kind;
    uint8_t a, b;
    uint32_t s0, s1, s2, n0, n1, n2, n3;
};

struct State {
    QString dir;
    QString ringDir; // ringDirectory(dir), when the ring is a file there
    int lockFd = -1; // <ringDir>/lock, held while recording into the ring file
    int fd = -1;
    bool fileBacked = false;
    char *map = nullptr;
    Header *hdr = nullptr;
    Event *events = nullptr;
    // dropped[slot] is idx + 1 when put() dropped event idx for an earlier producer still in its slot,
    // and so any event of the slot before it: that seq never comes, and the writer goes on past it.
    std::unique_ptr<std::atomic<uint64_t>[]> dropped{new std::atomic<uint64_t>[kCapacity]()};
    char *arena = nullptr;
    QStringList recoverFiles; // earlier rings to write out, oldest first

    std::mutex internMutex;
    QHash<QString, uint32_t> ids; // the current half's
    uint32_t half = 0;
    uint32_t used[2] = {0, 0};
    std::atomic<bool> stringsFullSent{false};
    bool stringsWakeSent = false; // the current half passed 3/4: the writer was woken to move on

    std::thread writer;
    std::mutex wakeMutex;
    std::condition_variable wakeCv;
    bool wake = false;
    bool quitting = false;
    bool abandon = false;
    const char *reason = nullptr;
    std::atomic<bool> halfWakeSent{false};
    std::atomic<uint64_t> processedHint{0};
    std::atomic<int> qtCount{0};

    // The writer's own.
    uint64_t processed = 0;
    std::vector<Copy> pending; // inputs waiting for their frame
    QByteArray unwritten; // lines a failed write left
    qsizetype recoveredBytes = 0; // at the front of unwritten: lines recovered from earlier rings
    uint64_t droppedWrite = 0; // lines given up after writes kept failing, still to be said
    QStringList written; // rings recovered into unwritten: deleted once it is on disk
    bool sessionOnDisk = false;
    uint64_t headAtSwitch = 0; // where the ring was when the strings last changed half
    int flushesSinceSwitch = 1;
};

State *g_state = nullptr;
std::atomic<int> g_users{0};
std::atomic<bool> g_holdWriter{false}; // tests: no wake when the ring is half full
std::atomic<bool> g_skipRecovery{false}; // tests: rings to recover stay as they are
std::atomic<uint64_t> g_flushes{0};
std::atomic<void (*)(uint64_t, bool)> g_putPauseHook{nullptr}; // tests: pause put() around its claim
int64_t g_mainNs = 0;

// Holds the state for one producer: stop() waits until none holds it.
struct Use {
    State *s = nullptr;
    Use() {
        g_users.fetch_add(1, std::memory_order_seq_cst);
        if (detail::g_on.load(std::memory_order_seq_cst))
            s = g_state;
    }
    ~Use() { g_users.fetch_sub(1, std::memory_order_release); }
    explicit operator bool() const { return s != nullptr; }
};

uint32_t us(int64_t ns) {
    if (ns <= 0)
        return 0;
    return uint32_t(std::min<int64_t>(ns / 1000, UINT32_MAX));
}

void wakeWriter(State *s, const char *reason) {
    std::lock_guard<std::mutex> lock(s->wakeMutex);
    s->wake = true;
    if (!s->reason)
        s->reason = reason;
    s->wakeCv.notify_one();
}

// put() dropped event idx while an earlier producer still had its slot. The note only moves forward,
// whichever of two drops in one slot comes last, and the writer, which may have stopped there
// already, goes on past it.
void noteDropped(State *s, uint64_t idx) {
    std::atomic<uint64_t> &note = s->dropped[idx & (kCapacity - 1)];
    uint64_t noted = note.load(std::memory_order_relaxed);
    while (noted < idx + 1 && !note.compare_exchange_weak(noted, idx + 1, std::memory_order_relaxed)) {
    }
    wakeWriter(s, "gap");
}

void put(State *s, uint16_t kind, int64_t t, uint8_t a = 0, uint8_t b = 0, uint32_t s0 = 0, uint32_t s1 = 0,
         uint32_t s2 = 0, uint32_t n0 = 0, uint32_t n1 = 0, uint32_t n2 = 0, uint32_t n3 = 0) {
    constexpr auto relaxed = std::memory_order_relaxed;
    const uint64_t idx = s->hdr->head.fetch_add(1, relaxed);
    Event &e = s->events[idx & (kCapacity - 1)];
    auto *const hook = g_putPauseHook.load(relaxed);
    if (hook)
        hook(idx, false);
    uint64_t seq = e.seq.load(relaxed);
    do {
        if ((seq & ~kWriting) >= idx + 1)
            return; // lapped: the slot is a later event's, and the writer counts this one as lost
        if (seq & kWriting) { // an earlier event's producer is still writing it: never wait for it
            noteDropped(s, idx);
            return;
        }
    } while (!e.seq.compare_exchange_weak(seq, (idx + 1) | kWriting, std::memory_order_acquire, relaxed));
    if (hook)
        hook(idx, true);
    std::atomic_thread_fence(std::memory_order_release);
    e.t.store(t, relaxed);
    e.word.store(uint32_t(kind) | uint32_t(a) << 16 | uint32_t(b) << 24, relaxed);
    e.s0.store(s0, relaxed);
    e.s1.store(s1, relaxed);
    e.s2.store(s2, relaxed);
    e.n0.store(n0, relaxed);
    e.n1.store(n1, relaxed);
    e.n2.store(n2, relaxed);
    e.n3.store(n3, relaxed);
    e.seq.store(idx + 1, std::memory_order_release);
    if (idx - s->processedHint.load(relaxed) >= kCapacity / 2 && !g_holdWriter.load(relaxed)
        && !s->halfWakeSent.exchange(true, relaxed))
        wakeWriter(s, "half");
}

bool copyOut(const Event &e, uint64_t idx, Copy *c) {
    constexpr auto relaxed = std::memory_order_relaxed;
    const uint64_t seq = e.seq.load(std::memory_order_acquire);
    if (seq != idx + 1)
        return false;
    const uint32_t word = e.word.load(relaxed);
    *c = {idx, e.t.load(relaxed), uint16_t(word & 0xffff), uint8_t(word >> 16), uint8_t(word >> 24),
          e.s0.load(relaxed), e.s1.load(relaxed), e.s2.load(relaxed), e.n0.load(relaxed), e.n1.load(relaxed),
          e.n2.load(relaxed), e.n3.load(relaxed)};
    std::atomic_thread_fence(std::memory_order_acquire);
    return e.seq.load(relaxed) == seq;
}

// Which half of the strings an id is in; -1 for none.
int halfOf(uint32_t id) {
    return id == 0 || id == kFullId ? -1 : int((id - 1) / kHalfBytes);
}

uint32_t internLocked(State *s, QStringView text) {
    if (text.isEmpty())
        return 0;
    const QString key = text.left(kMaxTextChars).toString();
    std::unique_lock<std::mutex> lock(s->internMutex);
    if (const auto it = s->ids.constFind(key); it != s->ids.constEnd())
        return *it;
    const QByteArray utf8 = key.toUtf8();
    const uint32_t len = uint32_t(utf8.size());
    const uint32_t need = 4 + ((len + 3) & ~3u);
    const uint32_t used = s->used[s->half];
    if (used + need <= kHalfBytes) {
        const uint32_t offset = s->half * kHalfBytes + used;
        std::memcpy(s->arena + offset, &len, 4);
        std::memcpy(s->arena + offset + 4, utf8.constData(), len);
        s->used[s->half] = used + need;
        s->ids.insert(key, offset + 1);
        // Three quarters full: a write-out moves new texts to the other half.
        const bool wake = s->used[s->half] > kHalfBytes / 4 * 3 && !s->stringsWakeSent
            && !g_holdWriter.load(std::memory_order_relaxed);
        if (wake)
            s->stringsWakeSent = true;
        lock.unlock();
        if (wake)
            wakeWriter(s, "strings");
        return offset + 1;
    }
    lock.unlock();
    // No room until a write-out moves the strings to the other half: said once a session.
    if (!s->stringsFullSent.exchange(true))
        put(s, kStringsFull, now());
    return kFullId;
}

// --- Writing lines (writer thread) --------------------------------------------------------

void appendEscaped(QByteArray &out, const char *data, size_t len) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(data[i]);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += char(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20) {
            out += "\\u00";
            out += hex[c >> 4];
            out += hex[c & 15];
        } else {
            out += char(c);
        }
    }
}

const char *milestoneName(uint8_t m) {
    switch (Milestone(m)) {
    case Milestone::Main: return "main";
    case Milestone::QmlLoaded: return "qml_loaded";
    case Milestone::FirstFrame: return "first_frame";
    case Milestone::CatalogReady: return "catalog_ready";
    }
    return "unknown";
}

const char *inputName(uint8_t k) {
    switch (InputKind(k)) {
    case InputKind::Click: return "click";
    case InputKind::DoubleClick: return "dblclick";
    case InputKind::Key: return "key";
    case InputKind::Wheel: return "wheel";
    }
    return "unknown";
}

const char *tierName(uint8_t t) {
    switch (ImageTier(t)) {
    case ImageTier::Thumb: return "thumb";
    case ImageTier::Preview: return "preview";
    case ImageTier::Display: return "display";
    case ImageTier::Region: return "region";
    }
    return "unknown";
}

const char *fromName(uint8_t f) {
    switch (ImageFrom(f)) {
    case ImageFrom::Memory: return "memory";
    case ImageFrom::Disk: return "disk";
    case ImageFrom::Download: return "download";
    }
    return "unknown";
}

const char *focusName(uint8_t f) {
    switch (Focus(f)) {
    case Focus::Active: return "active";
    case Focus::Inactive: return "inactive";
    case Focus::Hidden: return "hidden";
    case Focus::Shown: return "shown";
    }
    return "unknown";
}

const char *levelName(uint8_t l) {
    switch (QtMsgType(l)) {
    case QtWarningMsg: return "warning";
    case QtCriticalMsg: return "critical";
    case QtFatalMsg: return "fatal";
    default: return "info";
    }
}

// Turns events of one session into lines: the live one, or one recovered after a crash.
struct Converter {
    uint32_t session = 0;
    int64_t startNs = 0;
    const char *arena = nullptr;
    QByteArray *out = nullptr;
    std::vector<Copy> *pending = nullptr;

    QByteArray hexSession() const { return QByteArray::number(session, 16).rightJustified(8, '0'); }

    void begin(const char *ev, int64_t t) const {
        *out += "{\"ev\":\"";
        *out += ev;
        *out += "\",\"s\":\"";
        *out += hexSession();
        *out += "\",\"t\":";
        *out += QByteArray::number(double(t - startNs) / 1e6, 'f', 3);
    }
    void end() const { *out += "}\n"; }
    void str(const char *name, uint32_t id) const {
        *out += ",\"";
        *out += name;
        *out += "\":\"";
        if (id == kFullId) {
            *out += "(full)";
        } else if (id != 0) {
            const uint32_t off = id - 1;
            uint32_t len = 0;
            if (size_t(off) + 4 <= kArenaBytes) {
                std::memcpy(&len, arena + off, 4);
                if (size_t(off) + 4 + len <= kArenaBytes)
                    appendEscaped(*out, arena + off + 4, len);
            }
        }
        *out += '"';
    }
    void word(const char *name, const char *value) const {
        *out += ",\"";
        *out += name;
        *out += "\":\"";
        *out += value;
        *out += '"';
    }
    void num(const char *name, double value, int decimals = 0) const {
        *out += ",\"";
        *out += name;
        *out += "\":";
        *out += QByteArray::number(value, 'f', decimals);
    }
    void flag(const char *name, bool value) const {
        *out += ",\"";
        *out += name;
        *out += value ? "\":true" : "\":false";
    }
    void ms(const char *name, uint32_t micros) const { num(name, micros / 1000.0, 3); }

    void inputLine(const Copy &c, int64_t frameAt) const {
        begin("input", c.t);
        word("kind", inputName(c.a));
        str("target", c.s0);
        if (InputKind(c.a) == InputKind::Key) {
            if (c.s1)
                str("key", c.s1);
            if (c.s2)
                str("text", c.s2);
        }
        flag("repeat", c.b != 0);
        // n0: a click's press to its frame, µs, 0 for none; the longer half is kept.
        int64_t took = c.n0 ? int64_t(c.n0) * 1000 : -1;
        if (frameAt >= c.t && frameAt - c.t <= kFrameWithinNs)
            took = std::max(took, frameAt - c.t);
        if (took >= 0)
            num("frame_ms", double(took) / 1e6, 3);
        else
            *out += ",\"frame_ms\":null";
        end();
    }

    // Inputs that began at or before cutoff and still have no frame: null frame_ms. A press
    // still waiting for its release goes only when all is set (the end, or no room left).
    void expire(int64_t cutoff, bool all = false) const {
        auto keep = pending->begin();
        for (auto it = pending->begin(); it != pending->end(); ++it) {
            if (it->t <= cutoff && (all || it->n1 != kHeldPress))
                inputLine(*it, -1);
            else
                *keep++ = *it;
        }
        pending->erase(keep, pending->end());
    }

    void handle(const Copy &c, bool others) const {
        switch (c.kind) {
        case kInput:
            if (c.n1 != kHeldPress && (InputKind(c.a) == InputKind::Click || InputKind(c.a) == InputKind::DoubleClick)) {
                // The click replaces the press put in the ring for a crash's sake: n2 is the hold.
                const int64_t pressed = c.t - int64_t(c.n2) * 1000;
                const auto held = std::find_if(pending->begin(), pending->end(), [pressed](const Copy &p) {
                    return p.n1 == kHeldPress && p.t > pressed - 1000 && p.t < pressed + 1000;
                });
                if (held != pending->end())
                    pending->erase(held);
            }
            if (c.n1 == kUnreleased) // a press without a release: it waits for no frame
                inputLine(c, -1);
            else
                pending->push_back(c);
            return;
        case kInputFrame: {
            auto keep = pending->begin();
            for (auto it = pending->begin(); it != pending->end(); ++it) {
                if (it->t <= c.t && it->n1 != kHeldPress)
                    inputLine(*it, c.t);
                else
                    *keep++ = *it;
            }
            pending->erase(keep, pending->end());
            return;
        }
        default:
            break;
        }
        if (!others)
            return;
        switch (c.kind) {
        case kMilestone:
            begin("milestone", c.t);
            word("name", milestoneName(c.a));
            break;
        case kFrames:
            begin("frames", c.t);
            num("n", c.n0);
            ms("ms", c.n1);
            num("late", c.n2);
            ms("worst_ms", c.n3);
            num("hz", c.s0 / 1000.0, 1);
            break;
        case kBusy:
            begin("busy", c.t);
            ms("ms", c.n0);
            break;
        case kView:
            begin("view", c.t);
            str("view", c.s0);
            str("album", c.s1);
            flag("viewer", c.a != 0);
            num("index", int32_t(c.n0));
            str("search", c.s2);
            break;
        case kImage:
            begin("image", c.t);
            word("tier", tierName(c.a));
            str("asset", c.s0);
            word("from", fromName(c.b & 15));
            ms("ms", c.n0);
            ms("decode_ms", c.n1);
            num("w", c.n2);
            num("h", c.n3);
            flag("ok", (c.b & 16) != 0);
            if (c.b & 32)
                flag("placeholder", true);
            break;
        case kNotice:
        case kError:
            begin(c.kind == kNotice ? "notice" : "error", c.t);
            str("text", c.s0);
            num("len", c.n0);
            break;
        case kLog:
            begin("log", c.t);
            str("text", c.s0);
            break;
        case kQt:
            begin("qt", c.t);
            word("level", levelName(c.a));
            str("category", c.s0);
            str("text", c.s1);
            break;
        case kQtCapped:
            begin("qt_capped", c.t);
            break;
        case kSync:
            begin("sync", c.t);
            str("phase", c.s0);
            break;
        case kFocus:
            begin("focus", c.t);
            word("state", focusName(c.a));
            break;
        case kShelf:
            begin("shelf", c.t);
            str("action", c.s0);
            if (c.s1)
                str(c.a ? "kind" : "reason", c.s1);
            break;
        case kMark:
            begin("mark", c.t);
            break;
        case kStringsFull:
            begin("strings_full", c.t);
            break;
        case kIndex:
            begin("index", c.t);
            word("state", c.a ? "end" : "start");
            if (c.a) {
                str("why", c.s0);
                num("ms", c.n0); // whole ms: a run can take hours
            }
            break;
        default:
            return; // a kind this build doesn't know
        }
        end();
    }
};

// Appends bytes to today's file. False when they couldn't all be written.
// Appends bytes to today's file, all of them or none: a write that fails part way is cut
// back off, so writing them again later doesn't repeat lines. False when they weren't written.
bool appendToFile(const QString &dir, const QByteArray &bytes) {
    if (bytes.isEmpty())
        return true;
    const QString path = QDir(dir).filePath(QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")) + ".jsonl");
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    // A Chitra recording in memory beside this one appends to the same file: one at a time.
    while (::flock(fd, LOCK_EX) != 0 && errno == EINTR) {
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0) {
        ::close(fd);
        return false;
    }
    // A crash mid-write leaves a torn line: end it, so the next line stays whole.
    QByteArray buffer;
    char last = '\n';
    if (st.st_size > 0 && ::pread(fd, &last, 1, st.st_size - 1) == 1 && last != '\n')
        buffer = '\n' + bytes;
    const QByteArray &out = buffer.isEmpty() ? bytes : buffer;
    const char *p = out.constData();
    qsizetype left = out.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, size_t(left));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        p += n;
        left -= n;
    }
    if (left != 0 && ::ftruncate(fd, st.st_size) != 0) {
        // Couldn't cut it back: what got there stays, ended so the next line starts whole.
        if (::write(fd, "\n", 1) != 1) {
        }
    }
    ::close(fd);
    return left == 0;
}

void removeOldFiles(const QString &dir) {
    const QDate oldest = QDate::currentDate().addDays(-90);
    QDir d(dir);
    for (const QString &name : d.entryList({QStringLiteral("*.jsonl")}, QDir::Files)) {
        const QDate date = QDate::fromString(name.chopped(6), QStringLiteral("yyyy-MM-dd"));
        if (date.isValid() && date < oldest)
            d.remove(name);
    }
}

QByteArray procField(const char *path, const char *field) {
    QFile f(QString::fromLatin1(path));
    if (!f.open(QIODevice::ReadOnly))
        return {};
    for (const QByteArray &line : f.readAll().split('\n')) {
        if (line.startsWith(field))
            return line.mid(qsizetype(std::strlen(field))).trimmed();
    }
    return {};
}

double kbToMb(const QByteArray &value) { return value.split(' ').value(0).toDouble() / 1024.0; }

void memLine(const Converter &c, const char *reason) {
    rusage ru{};
    getrusage(RUSAGE_SELF, &ru);
    c.begin("mem", now());
    c.num("rss_mb", kbToMb(procField("/proc/self/status", "VmRSS:")), 1);
    c.num("hwm_mb", kbToMb(procField("/proc/self/status", "VmHWM:")), 1);
    c.num("user_s", ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6, 2);
    c.num("sys_s", ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6, 2);
    c.word("reason", reason);
    c.end();
}

// The session's first line, made at start and kept in the ring's header area.
QByteArray sessionLine(const State *s, QJsonObject o, const QDateTime &wall) {
    o.insert(QStringLiteral("ev"), QStringLiteral("session"));
    o.insert(QStringLiteral("s"), QString::number(s->hdr->session, 16).rightJustified(8, u'0'));
    o.insert(QStringLiteral("t"), 0);
    o.insert(QStringLiteral("wall"), wall.toOffsetFromUtc(wall.offsetFromUtc()).toString(Qt::ISODateWithMs));
    o.insert(QStringLiteral("pid"), qint64(::getpid()));
    o.insert(QStringLiteral("host"), QSysInfo::machineHostName());
    o.insert(QStringLiteral("cpus"), QThread::idealThreadCount());
    o.insert(QStringLiteral("mem_mb"), qRound(kbToMb(procField("/proc/meminfo", "MemTotal:"))));
    const QString exe = o.value(QStringLiteral("exe")).toString();
    const QString resolved = exe.isEmpty() ? QString() : QFileInfo(exe).canonicalFilePath();
    o.insert(QStringLiteral("installed"),
             !resolved.isEmpty()
                 && (resolved.startsWith(QDir::homePath() + QStringLiteral("/.local/lib/chitra/"))
                     || resolved.startsWith(QStringLiteral("/usr/"))));
    // Field 22 of /proc/self/stat: when the process started, in clock ticks after boot.
    QFile stat(QStringLiteral("/proc/self/stat"));
    if (stat.open(QIODevice::ReadOnly)) {
        const QByteArray text = stat.readAll();
        const QList<QByteArray> fields = text.mid(text.lastIndexOf(')') + 2).split(' ');
        const double startMs = fields.value(19).toDouble() * 1000.0 / double(sysconf(_SC_CLK_TCK));
        const double bootAtZeroMs = double(s->hdr->startNs) / 1e6; // now() counts from boot too
        o.insert(QStringLiteral("process_start_ms"), qRound64(startMs - bootAtZeroMs));
    }
    o.insert(QStringLiteral("crash_recovery"), !s->recoverFiles.isEmpty());
    o.insert(QStringLiteral("ring"), s->fileBacked ? QStringLiteral("file") : QStringLiteral("memory"));
    return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
}

bool validHeader(const Header *h) {
    return std::memcmp(h->magic, kMagic, sizeof kMagic) == 0 && h->version == kVersion
        && h->capacity == kCapacity && h->eventSize == sizeof(Event) && h->arenaSize == kArenaBytes;
}

// Lines for what an earlier session recorded and never wrote out, then its ended line.
void recoverRing(const char *map, QByteArray &out) {
    const auto *h = reinterpret_cast<const Header *>(map);
    const auto *events = reinterpret_cast<const Event *>(map + kEventsOffset);
    // Its session line, when the crash came before the session wrote it.
    if (!h->sessionWritten && h->sessionLength > 0 && h->sessionLength <= kSessionMax)
        out.append(map + kSessionOffset, h->sessionLength);
    std::vector<Copy> pending;
    const Converter c{h->session, h->startNs, map + kArenaOffset, &out, &pending};
    const uint64_t head = h->head.load(std::memory_order_relaxed);
    const uint64_t done = std::min(h->done.load(std::memory_order_relaxed), head);
    const uint32_t waitingCount = std::min(h->waitingCount, kWaitingMax);
    const auto waited = [&](uint64_t idx) {
        return std::find(h->waiting, h->waiting + waitingCount, idx) != h->waiting + waitingCount;
    };
    uint64_t from = done;
    for (uint32_t i = 0; i < waitingCount; ++i)
        from = std::min(from, h->waiting[i]);
    uint64_t lost = 0;
    if (head - from > kCapacity) {
        lost += head - kCapacity - from;
        from = head - kCapacity;
    }
    int64_t last = h->startNs;
    for (uint64_t idx = from; idx < head; ++idx) {
        Copy e;
        if (!copyOut(events[idx & (kCapacity - 1)], idx, &e)) {
            ++lost; // torn, or overwritten before the crash
            continue;
        }
        last = std::max(last, e.t);
        if (idx >= done)
            c.handle(e, true);
        else if (e.kind == kInputFrame || (e.kind == kInput && waited(idx)))
            c.handle(e, false);
    }
    c.expire(INT64_MAX, true);
    if (lost) {
        c.begin("dropped", last);
        c.num("n", double(lost));
        c.end();
    }
    c.begin("ended", last);
    c.flag("clean", false);
    c.end();
}

// Lines for a ring an earlier start left to recover; false when it isn't one.
enum class Recovered { Read, NotARing, Unreadable };

// Lines for a ring an earlier start left to recover. Unreadable: try again at a later start.
Recovered recoverFile(const QString &path, QByteArray &out) {
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return Recovered::Unreadable;
    struct stat st{};
    Recovered result = Recovered::Unreadable;
    if (::fstat(fd, &st) == 0) {
        if (size_t(st.st_size) != kTotalBytes) {
            result = Recovered::NotARing;
        } else if (void *m = mmap(nullptr, kTotalBytes, PROT_READ, MAP_SHARED, fd, 0); m != MAP_FAILED) {
            const char *map = static_cast<const char *>(m);
            result = validHeader(reinterpret_cast<const Header *>(map)) ? Recovered::Read : Recovered::NotARing;
            if (result == Recovered::Read)
                recoverRing(map, out);
            munmap(m, kTotalBytes);
        }
    }
    ::close(fd);
    return result;
}

// Moves the strings to the other half, clearing it, once this one is three quarters full.
// Not while a text there may still be read: one write-out must have passed since the last
// move, the ring been written out past where it was then, and no input waiting refer to it.
void maybeSwitchHalves(State *s, uint64_t processedTo) {
    // The old half's ids are freed after the lock is let go: the GUI thread waits for it.
    decltype(s->ids) oldIds;
    std::lock_guard<std::mutex> lock(s->internMutex);
    ++s->flushesSinceSwitch;
    const uint32_t other = 1 - s->half;
    if (s->used[s->half] <= kHalfBytes / 4 * 3 || s->flushesSinceSwitch < 1 || processedTo < s->headAtSwitch
        || !s->unwritten.isEmpty())
        return; // (lines not yet on disk may need the ring, strings included, after a crash)
    for (const Copy &c : s->pending) {
        if (halfOf(c.s0) == int(other) || halfOf(c.s1) == int(other) || halfOf(c.s2) == int(other))
            return;
    }
    s->half = other;
    s->used[other] = 0;
    oldIds.swap(s->ids);
    s->headAtSwitch = s->hdr->head.load(std::memory_order_relaxed);
    s->flushesSinceSwitch = 0;
    s->stringsWakeSent = false;
}

// Writes out s->unwritten plus out; on success the ring's header says so, and recovered rings
// go. On failure the lines wait in memory for the next write, and the header keeps what was
// last written, so a crash recovers them from the ring.
// Writes out s->unwritten plus out; on success the ring's header says so, and recovered rings
// go. On failure the lines wait in memory for the next write, and the header keeps what was
// last written, so a crash recovers them from the ring. Past kUnwrittenMax they are given up
// (but not the session line, nor the rings they were recovered from, which stay for the next
// start), and the next write that works says how many with a dropped line.
bool writeOut(State *s, const QByteArray &out) {
    s->unwritten += out;
    // The session line follows the recovered lines while it isn't on disk.
    const qsizetype sessionEnd = s->recoveredBytes + (s->sessionOnDisk ? 0 : s->hdr->sessionLength);
    QByteArray attempt = s->unwritten;
    if (s->droppedWrite) {
        QByteArray line;
        const Converter c{s->hdr->session, s->hdr->startNs, s->arena, &line, nullptr};
        c.begin("dropped", now());
        c.num("n", double(s->droppedWrite));
        c.word("reason", "write");
        c.end();
        attempt.insert(sessionEnd, line);
    }
    if (!appendToFile(s->dir, attempt)) {
        if (s->unwritten.size() > kUnwrittenMax) {
            const QByteArray given = s->unwritten.mid(sessionEnd);
            s->droppedWrite += uint64_t(given.count('\n'));
            s->unwritten = s->unwritten.mid(s->recoveredBytes, sessionEnd - s->recoveredBytes);
            s->recoveredBytes = 0;
            s->written.clear();
        }
        return false;
    }
    s->unwritten.clear();
    s->recoveredBytes = 0;
    s->droppedWrite = 0;
    for (const QString &path : std::as_const(s->written))
        QFile::remove(path);
    s->written.clear();
    if (!s->sessionOnDisk) {
        s->sessionOnDisk = true;
        s->hdr->sessionWritten = 1;
    }
    return true;
}

void flush(State *s, const char *reason, bool final) {
    QByteArray out;
    const Converter c{s->hdr->session, s->hdr->startNs, s->arena, &out, &s->pending};
    const uint64_t head = s->hdr->head.load(std::memory_order_acquire);
    uint64_t idx = s->processed;
    uint64_t lost = 0;
    if (head - idx > kCapacity) {
        lost += head - kCapacity - idx;
        idx = head - kCapacity;
    }
    for (; idx < head; ++idx) {
        const Event &e = s->events[idx & (kCapacity - 1)];
        const uint64_t seq = e.seq.load(std::memory_order_acquire);
        if ((seq & ~kWriting) <= idx + 1 && seq != idx + 1 && !final) {
            if (s->dropped[idx & (kCapacity - 1)].load(std::memory_order_relaxed) < idx + 1)
                break; // a producer is still writing it: the next flush takes it
            ++lost;
            continue;
        }
        Copy copy;
        if (!copyOut(e, idx, &copy)) {
            ++lost;
            continue;
        }
        c.handle(copy, true);
    }
    s->processed = idx;
    c.expire(final ? INT64_MAX : now() - kFrameWithinNs, final);
    // The header lists only so many waiting inputs; older ones go out now, without a frame.
    if (s->pending.size() > kWaitingMax)
        c.expire(s->pending[s->pending.size() - kWaitingMax - 1].t, true);
    if (lost) {
        c.begin("dropped", now());
        c.num("n", double(lost));
        c.end();
    }
    memLine(c, reason);
    if (final) {
        c.begin("quit", now());
        c.end();
    }
    if (writeOut(s, out)) {
        s->hdr->waitingCount = uint32_t(s->pending.size());
        for (size_t i = 0; i < s->pending.size(); ++i)
            s->hdr->waiting[i] = s->pending[i].idx;
        s->hdr->done.store(idx, std::memory_order_release);
        if (final)
            s->hdr->clean = 1;
    } else {
        // The texts can't move on until a write works: the next one to fill them may try again.
        std::lock_guard<std::mutex> lock(s->internMutex);
        s->stringsWakeSent = false;
    }
    if (!final)
        maybeSwitchHalves(s, idx);
    s->processedHint.store(idx, std::memory_order_relaxed);
    s->halfWakeSent.store(false, std::memory_order_relaxed);
    g_flushes.fetch_add(1);
}

void writerMain(State *s) {
    // The lowest priority: writing out never competes with the window.
    setpriority(PRIO_PROCESS, pid_t(gettid()), 19);
    removeOldFiles(s->dir);
    QByteArray out;
    if (!g_skipRecovery.load()) {
        for (const QString &path : std::as_const(s->recoverFiles)) {
            if (recoverFile(path, out) != Recovered::Unreadable)
                s->written << path; // a file that isn't a ring goes too
        }
    }
    s->recoveredBytes = out.size();
    out.append(s->map + kSessionOffset, s->hdr->sessionLength);
    writeOut(s, out);
    for (;;) {
        const char *reason = nullptr;
        bool quitting = false;
        {
            std::unique_lock<std::mutex> lock(s->wakeMutex);
            s->wakeCv.wait(lock, [s] { return s->wake || s->quitting; });
            if (s->abandon)
                return;
            reason = s->reason;
            quitting = s->quitting;
            s->wake = false;
            s->reason = nullptr;
        }
        flush(s, quitting ? "quit" : (reason ? reason : "half"), quitting);
        if (quitting)
            return;
    }
}

// A fresh ring at <ringDir>/ring, made whole first (allocated, so that a full tmpfs can't
// fault the mapping later) and then moved into place. An unfinished ring there becomes
// ring.recover.<session>; s->recoverFiles lists those, oldest first. All of it under
// <ringDir>/lock, held for as long as this process records: another Chitra that finds it held
// records in memory and leaves the ring files alone. False: no ring file.
bool openRing(State *s) {
    const QString ringDir = ringDirectory(s->dir);
    if (ringDir.isEmpty() || !QDir().mkpath(ringDir))
        return false; // no runtime directory
    const QDir dir(ringDir);
    s->ringDir = ringDir;
    s->lockFd = ::open(QFile::encodeName(dir.filePath(QStringLiteral("lock"))).constData(),
                       O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (s->lockFd < 0)
        return false;
    if (::flock(s->lockFd, LOCK_EX | LOCK_NB) != 0) {
        ::close(s->lockFd);
        s->lockFd = -1;
        return false; // another Chitra records here
    }
    for (const QString &stale : dir.entryList({QStringLiteral("ring.new.*")}, QDir::Files))
        QFile::remove(dir.filePath(stale)); // a start that died before its ring was in place
    const QByteArray path = QFile::encodeName(dir.filePath(QStringLiteral("ring")));
    const QByteArray fresh = QFile::encodeName(dir.filePath(QStringLiteral("ring.new")));
    const int fd = ::open(fresh.constData(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    void *m = MAP_FAILED;
    if (fd >= 0 && ::posix_fallocate(fd, 0, off_t(kTotalBytes)) == 0)
        m = mmap(nullptr, kTotalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        ::unlink(fresh.constData());
        if (fd >= 0)
            ::close(fd);
        ::close(s->lockFd); // a full tmpfs: the ring there, if any, waits for a later start
        s->lockFd = -1;
        return false;
    }
    // An unfinished ring moves aside, and the new one takes its place. If either fails, the old
    // ring stays where it is for a later start, and this one records in memory.
    Header h{};
    bool moved = true;
    // Only a ring that isn't there, or isn't a ring, may be replaced unread.
    if (const int old = ::open(path.constData(), O_RDONLY | O_CLOEXEC); old >= 0) {
        struct stat st{};
        if (::fstat(old, &st) != 0) {
            moved = false;
        } else if (size_t(st.st_size) == kTotalBytes) {
            const ssize_t got = ::pread(old, &h, sizeof h, 0);
            if (got < 0) {
                moved = false;
            } else if (got == ssize_t(sizeof h) && validHeader(&h) && !h.clean) {
                const QString name = QStringLiteral("ring.recover.%1").arg(h.session, 8, 16, QLatin1Char('0'));
                moved = ::rename(path.constData(), QFile::encodeName(dir.filePath(name)).constData()) == 0;
            }
        }
        ::close(old);
    } else if (errno != ENOENT) {
        moved = false;
    }
    if (!moved || ::rename(fresh.constData(), path.constData()) != 0) {
        munmap(m, kTotalBytes);
        ::close(fd);
        ::unlink(fresh.constData());
        ::close(s->lockFd);
        s->lockFd = -1;
        return false;
    }
    const QFileInfoList recover =
        dir.entryInfoList({QStringLiteral("ring.recover.*")}, QDir::Files, QDir::Time | QDir::Reversed);
    for (const QFileInfo &info : recover)
        s->recoverFiles << info.filePath();
    s->fd = fd;
    s->map = static_cast<char *>(m);
    return true;
}

void end(bool abandon) {
    State *s = g_state;
    if (!s)
        return;
    detail::g_on.store(false, std::memory_order_seq_cst);
    while (g_users.load(std::memory_order_seq_cst) != 0)
        std::this_thread::yield();
    {
        std::lock_guard<std::mutex> lock(s->wakeMutex);
        s->quitting = true;
        s->abandon = abandon;
        s->wakeCv.notify_one();
    }
    if (s->writer.joinable())
        s->writer.join();
    // A ring written out in full has nothing left to recover: its memory (tmpfs) goes now
    // rather than at the next start. Still under the lock.
    if (s->fd >= 0 && s->hdr->clean)
        QFile::remove(QDir(s->ringDir).filePath(QStringLiteral("ring")));
    munmap(s->map, kTotalBytes);
    if (s->fd >= 0)
        ::close(s->fd);
    if (s->lockFd >= 0)
        ::close(s->lockFd); // and the lock with it
    g_state = nullptr;
    delete s;
}

} // namespace

void markMainEntry() { g_mainNs = now(); }

QString defaultDirectory() {
    const QString dir = qEnvironmentVariable("CHITRA_RECORD_DIR");
    if (!dir.isEmpty())
        return dir;
    // QStandardPaths::GenericStateLocation, which Qt before 6.7 doesn't have.
    QString state = qEnvironmentVariable("XDG_STATE_HOME");
    if (!QDir::isAbsolutePath(state))
        state = QDir::homePath() + QStringLiteral("/.local/state");
    return state + QStringLiteral("/chitra/recording");
}

QString ringDirectory(const QString &dir) {
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    if (!QDir::isAbsolutePath(runtime) || !QFileInfo(runtime).isDir())
        return {};
    // A name of its own for each recording directory, the same at every start.
    QString path = QFileInfo(dir).canonicalFilePath();
    if (path.isEmpty())
        path = QFileInfo(dir).absoluteFilePath();
    const QByteArray hash = QCryptographicHash::hash(QFile::encodeName(path), QCryptographicHash::Sha256).toHex();
    return runtime + QStringLiteral("/chitra/recording-") + QString::fromLatin1(hash.left(16));
}

bool configured(const QString &configPath) {
    QString error;
    return config::resolve(config::readText(configPath, &error)).value(QStringLiteral("diagnostics.record")).toBool();
}

bool start(const QString &dir, const QJsonObject &info) {
    if (g_state || dir.isEmpty() || !QDir().mkpath(dir))
        return false;
    auto *s = new State;
    s->dir = dir;
    s->fileBacked = openRing(s);
    if (!s->fileBacked) {
        // Another Chitra records into the file, or there is no runtime directory or no room in
        // it: memory only.
        void *m = mmap(nullptr, kTotalBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            delete s;
            return false;
        }
        s->map = static_cast<char *>(m);
    }
    // A new file or new memory: all zeros, every slot empty.
    s->hdr = reinterpret_cast<Header *>(s->map);
    s->events = reinterpret_cast<Event *>(s->map + kEventsOffset);
    s->arena = s->map + kArenaOffset;
    std::memcpy(s->hdr->magic, kMagic, sizeof kMagic);
    s->hdr->version = kVersion;
    s->hdr->capacity = kCapacity;
    s->hdr->eventSize = sizeof(Event);
    s->hdr->arenaSize = kArenaBytes;
    s->hdr->session = QRandomGenerator::system()->generate();
    s->hdr->startNs = now();
    QByteArray line = sessionLine(s, info, QDateTime::currentDateTime());
    if (line.size() > qsizetype(kSessionMax))
        line = sessionLine(s, QJsonObject{{QStringLiteral("version"), info.value(QStringLiteral("version"))}},
                           QDateTime::currentDateTime());
    std::memcpy(s->map + kSessionOffset, line.constData(), size_t(line.size()));
    s->hdr->sessionLength = uint32_t(line.size());

    s->writer = std::thread(writerMain, s);
    g_state = s;
    detail::g_on.store(true, std::memory_order_seq_cst);
    if (g_mainNs)
        milestone(Milestone::Main, g_mainNs);
    return true;
}

void stop() { end(false); }

void abandonForTest() { end(true); }

uint32_t capacityForTest() { return kCapacity; }

void holdWriterForTest(bool hold) { g_holdWriter.store(hold); }

void setPutPauseHookForTest(void (*hook)(uint64_t idx, bool claimed)) { g_putPauseHook.store(hook); }

void skipRecoveryForTest(bool skip) { g_skipRecovery.store(skip); }

uint64_t flushesForTest() { return g_flushes.load(); }

void flushSoon(const char *reason) {
    if (!on())
        return;
    if (Use u; u)
        wakeWriter(u.s, reason);
}

uint32_t intern(QStringView text) {
    if (!on())
        return 0;
    Use u;
    return u ? internLocked(u.s, text) : 0;
}

void milestone(Milestone name, int64_t t) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kMilestone, t, uint8_t(name));
}

void input(InputKind kind, uint32_t target, uint32_t key, uint32_t text, bool repeat, int64_t t,
           uint32_t pressMicros, bool released, uint32_t holdMicros) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kInput, t, uint8_t(kind), repeat ? 1 : 0, target, key, text, pressMicros,
            released ? kReleased : kUnreleased, holdMicros);
}

void inputPress(InputKind kind, uint32_t target, int64_t t) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kInput, t, uint8_t(kind), 0, target, 0, 0, 0, kHeldPress);
}

void inputFrame(int64_t t) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kInputFrame, t);
}

void frames(int64_t start, uint32_t n, int64_t duration, uint32_t late, int64_t worst, uint32_t refreshMilliHz) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kFrames, start, 0, 0, refreshMilliHz, 0, 0, n, us(duration), late, us(worst));
}

void busy(int64_t start, int64_t duration) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kBusy, start, 0, 0, 0, 0, 0, us(duration));
}

void view(uint32_t view, uint32_t album, bool viewer, int index, uint32_t search) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kView, now(), viewer ? 1 : 0, 0, view, album, search, uint32_t(index));
}

void image(ImageTier tier, ImageFrom from, uint32_t asset, int64_t asked, int64_t decode, int w, int h, bool ok,
           bool placeholder) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kImage, asked, uint8_t(tier), uint8_t(uint8_t(from) | (ok ? 16 : 0) | (placeholder ? 32 : 0)), asset, 0,
            0, us(now() - asked), us(decode), uint32_t(std::max(0, w)), uint32_t(std::max(0, h)));
}

void notice(const QString &text) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kNotice, now(), 0, 0, internLocked(u.s, text), 0, 0, uint32_t(text.size()));
}

void error(const QString &text) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kError, now(), 0, 0, internLocked(u.s, text), 0, 0, uint32_t(text.size()));
}

void log(const QString &text) {
    if (!on())
        return;
    // The Diagnostics log's own time stamp would make every line a new text.
    static const QRegularExpression stamp(QStringLiteral("^\\[\\d\\d:\\d\\d:\\d\\d\\] "));
    const QRegularExpressionMatch match = stamp.match(text);
    const QStringView line = match.hasMatch() ? QStringView(text).mid(match.capturedLength()) : QStringView(text);
    if (Use u; u)
        put(u.s, kLog, now(), 0, 0, internLocked(u.s, line));
}

void qtMessage(QtMsgType type, const char *category, const QString &text) {
    if (!on())
        return;
    Use u;
    if (!u)
        return;
    const int n = u.s->qtCount.fetch_add(1, std::memory_order_relaxed);
    if (n < kQtCap)
        put(u.s, kQt, now(), uint8_t(type), 0, internLocked(u.s, QString::fromUtf8(category ? category : "")),
            internLocked(u.s, text));
    else if (n == kQtCap)
        put(u.s, kQtCapped, now());
}

void sync(const QString &phase) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kSync, now(), 0, 0, internLocked(u.s, phase));
}

void shelf(const QString &action, const QString &detail) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kShelf, now(), action == QLatin1String("pick"), 0, internLocked(u.s, action), internLocked(u.s, detail));
}

void focus(Focus state) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kFocus, now(), uint8_t(state));
}

void mark() {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kMark, now());
}

void indexRun(int64_t began, const char *why) {
    if (!on())
        return;
    if (Use u; u) {
        if (began == 0)
            put(u.s, kIndex, now());
        else
            put(u.s, kIndex, began, 1, 0, internLocked(u.s, QString::fromLatin1(why)), 0, 0,
                uint32_t(std::clamp<int64_t>((now() - began) / 1000000, 0, UINT32_MAX)));
    }
}

bool FrameBursts::swapped(int64_t t, int64_t began, uint32_t refreshMilliHz, Burst *done) {
    constexpr int64_t kGapNs = 100000000; // a pause this long ends a burst...
    constexpr uint32_t kMaxFrames = 1000; // ...and a burst this long goes out in parts
    const int64_t gap = t - m_last;
    // Late: more than one and a half refresh intervals (1.5e12 / mHz ns; gap can be anything
    // on the first frame, so it isn't multiplied).
    const bool late = gap > int64_t(1500000000000) / int64_t(std::max<uint32_t>(refreshMilliHz, 1));
    bool finished = false;
    if (m_burst.frames > 0 && gap > kGapNs) {
        // A frame that took most of the pause to make is a stutter in the burst, not its end.
        const bool slowFrame = began > 0 && began <= t && (t - began) * 2 >= gap;
        if (!slowFrame) {
            if (m_burst.frames >= 3) {
                *done = m_burst;
                finished = true;
            }
            m_burst = {};
        }
    }
    if (m_burst.frames == 0) {
        m_burst = {t, 1, 0, 0, 0};
    } else {
        ++m_burst.frames;
        m_burst.duration = t - m_burst.start;
        if (late)
            ++m_burst.late;
        m_burst.worst = std::max(m_burst.worst, gap);
        if (m_burst.frames >= kMaxFrames) {
            *done = m_burst;
            finished = true;
            m_burst = {t, 1, 0, 0, 0}; // the next part starts at this frame
        }
    }
    m_last = t;
    return finished;
}

} // namespace chitra::rec
