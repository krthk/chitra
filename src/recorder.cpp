#include "recorder.h"

#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QSysInfo>
#include <QThread>

#include <algorithm>
#include <condition_variable>
#include <cstring>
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

constexpr char kMagic[8] = {'C', 'H', 'I', 'T', 'R', 'E', 'C', '1'};
constexpr uint32_t kVersion = 1;
constexpr uint32_t kCapacity = 32768; // events; a power of two
constexpr size_t kHeaderBytes = 4096;
constexpr uint32_t kArenaBytes = 1 << 20;
constexpr uint32_t kWaitingMax = 16;
constexpr int kMaxTextChars = 2000;
constexpr int kQtCap = 2000;
constexpr int64_t kFrameWithinNs = 1000000000; // an input without a frame by then gets null

enum Kind : uint16_t {
    kMilestone = 1, kInput, kInputFrame, kFrames, kBusy, kView, kImage, kNotice, kError, kLog,
    kQt, kQtCapped, kSync, kFocus, kMark,
};

// One slot of the ring. seq is idx + 1 once the event idx is complete, written last; 0 while
// a producer writes it. The fields are plain: the writer copies them and checks seq again.
struct Event {
    std::atomic<uint64_t> seq;
    int64_t t;
    uint16_t kind;
    uint8_t a;
    uint8_t b;
    uint32_t s0;
    uint32_t s1;
    uint32_t s2;
    uint32_t n0;
    uint32_t n1;
    uint32_t n2;
    uint32_t n3;
};
static_assert(sizeof(Event) == 48, "events stay small");

// The start of <dir>/ring. Events follow at kHeaderBytes, the session's strings after them.
struct Header {
    char magic[8];
    uint32_t version;
    uint32_t capacity;
    uint32_t eventSize;
    uint32_t arenaSize;
    uint32_t session;
    uint32_t clean; // 1 once a session stopped and everything was written out
    int64_t startNs; // CLOCK_MONOTONIC at t = 0
    // Lines for every event before done are written, except the inputs listed here, which
    // still waited for a frame.
    uint32_t waitingCount;
    uint32_t reserved;
    uint64_t waiting[kWaitingMax];
    alignas(64) std::atomic<uint64_t> head; // the next event's index
    alignas(64) std::atomic<uint64_t> done;
    alignas(64) std::atomic<uint32_t> arenaUsed;
};
static_assert(sizeof(Header) <= kHeaderBytes, "the header fits its page");

constexpr size_t kEventsOffset = kHeaderBytes;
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
    int fd = -1;
    bool fileBacked = false;
    char *map = nullptr;
    Header *hdr = nullptr;
    Event *events = nullptr;
    char *arena = nullptr;
    QJsonObject info;
    std::vector<char> recovered; // an unclean earlier session: header, events and strings

    std::mutex internMutex;
    QHash<QString, uint32_t> ids;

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
};

State *g_state = nullptr;
std::atomic<int> g_users{0};
std::atomic<bool> g_holdWriter{false}; // tests: no wake when the ring is half full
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

void put(State *s, uint16_t kind, int64_t t, uint8_t a = 0, uint8_t b = 0, uint32_t s0 = 0, uint32_t s1 = 0,
         uint32_t s2 = 0, uint32_t n0 = 0, uint32_t n1 = 0, uint32_t n2 = 0, uint32_t n3 = 0) {
    const uint64_t idx = s->hdr->head.fetch_add(1, std::memory_order_relaxed);
    Event &e = s->events[idx & (kCapacity - 1)];
    e.seq.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    e.t = t;
    e.kind = kind;
    e.a = a;
    e.b = b;
    e.s0 = s0;
    e.s1 = s1;
    e.s2 = s2;
    e.n0 = n0;
    e.n1 = n1;
    e.n2 = n2;
    e.n3 = n3;
    e.seq.store(idx + 1, std::memory_order_release);
    if (idx - s->processedHint.load(std::memory_order_relaxed) >= kCapacity / 2
        && !g_holdWriter.load(std::memory_order_relaxed) && !s->halfWakeSent.exchange(true, std::memory_order_relaxed))
        wakeWriter(s, "half");
}

uint32_t internLocked(State *s, QStringView text) {
    if (text.isEmpty())
        return 0;
    const QString key = text.left(kMaxTextChars).toString();
    std::lock_guard<std::mutex> lock(s->internMutex);
    if (const auto it = s->ids.constFind(key); it != s->ids.constEnd())
        return *it;
    const QByteArray utf8 = key.toUtf8();
    const uint32_t len = uint32_t(utf8.size());
    const uint32_t need = 4 + ((len + 3) & ~3u);
    const uint32_t used = s->hdr->arenaUsed.load(std::memory_order_relaxed);
    if (used + need > kArenaBytes)
        return 1; // "(full)", the arena's first string
    std::memcpy(s->arena + used, &len, 4);
    std::memcpy(s->arena + used + 4, utf8.constData(), len);
    s->hdr->arenaUsed.store(used + need, std::memory_order_release);
    const uint32_t id = used + 1;
    s->ids.insert(key, id);
    return id;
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
        if (id != 0) {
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
            str("key", c.s1);
            if (c.s2)
                str("text", c.s2);
        }
        flag("repeat", c.b != 0);
        if (frameAt >= c.t && frameAt - c.t <= kFrameWithinNs)
            num("frame_ms", double(frameAt - c.t) / 1e6, 3);
        else
            *out += ",\"frame_ms\":null";
        end();
    }

    // Inputs that began at or before cutoff and still have no frame: null frame_ms.
    void expire(int64_t cutoff) const {
        auto keep = pending->begin();
        for (auto it = pending->begin(); it != pending->end(); ++it) {
            if (it->t <= cutoff)
                inputLine(*it, -1);
            else
                *keep++ = *it;
        }
        pending->erase(keep, pending->end());
    }

    void handle(const Copy &c, bool others) const {
        switch (c.kind) {
        case kInput:
            pending->push_back(c);
            return;
        case kInputFrame: {
            auto keep = pending->begin();
            for (auto it = pending->begin(); it != pending->end(); ++it) {
                if (it->t <= c.t)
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
        case kMark:
            begin("mark", c.t);
            break;
        default:
            return; // a kind this build doesn't know
        }
        end();
    }
};

bool copyOut(const Event &e, uint64_t idx, Copy *c) {
    const uint64_t seq = e.seq.load(std::memory_order_acquire);
    if (seq != idx + 1)
        return false;
    *c = {idx, e.t, e.kind, e.a, e.b, e.s0, e.s1, e.s2, e.n0, e.n1, e.n2, e.n3};
    std::atomic_thread_fence(std::memory_order_acquire);
    return e.seq.load(std::memory_order_relaxed) == seq;
}

void appendToFile(const QString &dir, const QByteArray &bytes) {
    if (bytes.isEmpty())
        return;
    const QString path = QDir(dir).filePath(QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")) + ".jsonl");
    const int fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0)
        return;
    // A crash mid-write leaves a torn line: end it, so the next line stays whole.
    QByteArray buffer;
    struct stat st{};
    char last = '\n';
    if (::fstat(fd, &st) == 0 && st.st_size > 0 && ::pread(fd, &last, 1, st.st_size - 1) == 1 && last != '\n')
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
    ::close(fd);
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

int64_t bootNow() {
    timespec ts;
    clock_gettime(CLOCK_BOOTTIME, &ts);
    return int64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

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

QByteArray sessionLine(const State *s) {
    QJsonObject o = s->info;
    o.insert(QStringLiteral("ev"), QStringLiteral("session"));
    o.insert(QStringLiteral("s"), QString::number(s->hdr->session, 16).rightJustified(8, u'0'));
    o.insert(QStringLiteral("t"), 0);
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
        const double bootAtZeroMs = o.value(QStringLiteral("boot_ms")).toDouble();
        o.insert(QStringLiteral("process_start_ms"), qRound64(startMs - bootAtZeroMs));
    }
    o.remove(QStringLiteral("boot_ms"));
    o.insert(QStringLiteral("crash_recovery"), !s->recovered.empty());
    o.insert(QStringLiteral("ring"), s->fileBacked ? QStringLiteral("file") : QStringLiteral("memory"));
    return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
}

// Lines for what an earlier session recorded and never wrote out, then its ended line.
void recover(const State *s, QByteArray &out) {
    const auto *h = reinterpret_cast<const Header *>(s->recovered.data());
    const auto *events = reinterpret_cast<const Event *>(s->recovered.data() + kEventsOffset);
    std::vector<Copy> pending;
    const Converter c{h->session, h->startNs, s->recovered.data() + kArenaOffset, &out, &pending};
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
    c.expire(INT64_MAX);
    if (lost) {
        c.begin("dropped", last);
        c.num("n", double(lost));
        c.end();
    }
    c.begin("ended", last);
    c.flag("clean", false);
    c.end();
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
        if (seq < idx + 1 && !final)
            break; // a producer is still writing it: the next flush takes it
        Copy copy;
        if (!copyOut(e, idx, &copy)) {
            ++lost;
            continue;
        }
        c.handle(copy, true);
    }
    s->processed = idx;
    c.expire(final ? INT64_MAX : now() - kFrameWithinNs);
    // The header lists only so many waiting inputs; older ones go out now, without a frame.
    if (s->pending.size() > kWaitingMax)
        c.expire(s->pending[s->pending.size() - kWaitingMax - 1].t);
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
    appendToFile(s->dir, out);

    s->hdr->waitingCount = uint32_t(s->pending.size());
    for (size_t i = 0; i < s->pending.size(); ++i)
        s->hdr->waiting[i] = s->pending[i].idx;
    s->hdr->done.store(idx, std::memory_order_release);
    if (final)
        s->hdr->clean = 1;
    s->processedHint.store(idx, std::memory_order_relaxed);
    s->halfWakeSent.store(false, std::memory_order_relaxed);
}

void writerMain(State *s) {
    // The lowest priority: writing out never competes with the window.
    setpriority(PRIO_PROCESS, pid_t(gettid()), 19);
    removeOldFiles(s->dir);
    QByteArray out;
    if (!s->recovered.empty())
        recover(s, out);
    out += sessionLine(s);
    appendToFile(s->dir, out);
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

bool validHeader(const Header *h) {
    return std::memcmp(h->magic, kMagic, sizeof kMagic) == 0 && h->version == kVersion
        && h->capacity == kCapacity && h->eventSize == sizeof(Event) && h->arenaSize == kArenaBytes;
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
    munmap(s->map, kTotalBytes);
    if (s->fd >= 0)
        ::close(s->fd); // and the lock with it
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

bool start(const QString &dir, const QJsonObject &info) {
    if (g_state || dir.isEmpty() || !QDir().mkpath(dir))
        return false;
    auto *s = new State;
    s->dir = dir;
    s->info = info;

    const QByteArray ring = QFile::encodeName(QDir(dir).filePath(QStringLiteral("ring")));
    s->fd = ::open(ring.constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    s->fileBacked = s->fd >= 0 && ::flock(s->fd, LOCK_EX | LOCK_NB) == 0;
    struct stat st{};
    if (s->fileBacked && (::fstat(s->fd, &st) != 0
                          || (size_t(st.st_size) != kTotalBytes && ::ftruncate(s->fd, off_t(kTotalBytes)) != 0)))
        s->fileBacked = false;
    if (s->fileBacked) {
        void *m = mmap(nullptr, kTotalBytes, PROT_READ | PROT_WRITE, MAP_SHARED, s->fd, 0);
        s->map = m == MAP_FAILED ? nullptr : static_cast<char *>(m);
        s->fileBacked = s->map != nullptr;
    }
    if (!s->fileBacked) {
        // Another Chitra records into the file: this one keeps its events in memory only.
        if (s->fd >= 0)
            ::close(s->fd);
        s->fd = -1;
        void *m = mmap(nullptr, kTotalBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            delete s;
            return false;
        }
        s->map = static_cast<char *>(m);
    }
    s->hdr = reinterpret_cast<Header *>(s->map);
    s->events = reinterpret_cast<Event *>(s->map + kEventsOffset);
    s->arena = s->map + kArenaOffset;

    if (s->fileBacked && size_t(st.st_size) == kTotalBytes && validHeader(s->hdr) && !s->hdr->clean)
        s->recovered.assign(s->map, s->map + kTotalBytes);

    // A new session: empty slots (seq 0), no strings but "(full)".
    std::memset(s->map, 0, kArenaOffset);
    std::memcpy(s->hdr->magic, kMagic, sizeof kMagic);
    s->hdr->version = kVersion;
    s->hdr->capacity = kCapacity;
    s->hdr->eventSize = sizeof(Event);
    s->hdr->arenaSize = kArenaBytes;
    s->hdr->session = QRandomGenerator::system()->generate();
    s->hdr->startNs = now();
    const char full[] = "(full)";
    const uint32_t fullLen = sizeof full - 1;
    std::memcpy(s->arena, &fullLen, 4);
    std::memcpy(s->arena + 4, full, fullLen);
    s->hdr->arenaUsed.store(4 + ((fullLen + 3) & ~3u), std::memory_order_release);

    const QDateTime wall = QDateTime::currentDateTime();
    s->info.insert(QStringLiteral("wall"), wall.toOffsetFromUtc(wall.offsetFromUtc()).toString(Qt::ISODateWithMs));
    s->info.insert(QStringLiteral("boot_ms"), double(bootNow() - (now() - s->hdr->startNs)) / 1e6);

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

void input(InputKind kind, uint32_t target, uint32_t key, uint32_t text, bool repeat, int64_t t) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kInput, t, uint8_t(kind), repeat ? 1 : 0, target, key, text);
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

void image(ImageTier tier, ImageFrom from, uint32_t asset, int64_t asked, int64_t decode, int w, int h, bool ok) {
    if (!on())
        return;
    if (Use u; u)
        put(u.s, kImage, asked, uint8_t(tier), uint8_t(uint8_t(from) | (ok ? 16 : 0)), asset, 0, 0,
            us(now() - asked), us(decode), uint32_t(std::max(0, w)), uint32_t(std::max(0, h)));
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
    if (Use u; u)
        put(u.s, kLog, now(), 0, 0, internLocked(u.s, text));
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

} // namespace chitra::rec
