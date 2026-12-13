#include "guiwatchdog.h"

#ifdef CHITRA_GUI_WATCHDOG

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QEvent>
#include <QMutex>
#include <QMutexLocker>
#include <QObject>
#include <QThread>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

#include <cxxabi.h>
#include <dlfcn.h>
#if defined(__GLIBC__)
#include <execinfo.h>
#endif
#include <pthread.h>
#include <signal.h>
#include <time.h>

namespace chitra {

namespace {

constexpr int kMaxFrames = 32;
constexpr int kMaxStoredStalls = 64;
constexpr int kSignalNum = SIGUSR2;

int64_t monotonicNowNs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

struct SignalCaptureSlot {
    std::atomic<int> state{0}; // 0=idle, 1=requested, 2=captured
    void *frames[kMaxFrames]{};
    int count = 0;
};

SignalCaptureSlot g_capture;

void watchdogSignalHandler(int) {
    // Strictly async-signal-safe: no allocations, no locks, no stdio.
    if (g_capture.state.load(std::memory_order_acquire) != 1)
        return;
#if defined(__GLIBC__)
    g_capture.count = ::backtrace(g_capture.frames, kMaxFrames);
#else
    g_capture.count = 0;
#endif
    g_capture.state.store(2, std::memory_order_release);
}

QStringList symbolizeFrames(void *const *frames, int count) {
    QStringList out;
    if (count <= 0)
        return out;

#if defined(__GLIBC__)
    char **rawSyms = ::backtrace_symbols(frames, count);
#else
    char **rawSyms = nullptr;
#endif
    out.reserve(count);

    for (int i = 0; i < count; ++i) {
        Dl_info info{};
        QString line;
        if (::dladdr(frames[i], &info) && info.dli_sname) {
            int status = -1;
            char *demangled = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status);
            const char *sym = (status == 0 && demangled) ? demangled : info.dli_sname;
            const auto offset = reinterpret_cast<uintptr_t>(frames[i]) - reinterpret_cast<uintptr_t>(info.dli_saddr);
            const char *mod = info.dli_fname ? std::strrchr(info.dli_fname, '/') : nullptr;
            const char *modName = mod ? (mod + 1) : (info.dli_fname ? info.dli_fname : "?");
            line = QStringLiteral("%1 + 0x%2 (%3)")
                       .arg(QString::fromUtf8(sym))
                       .arg(QString::number(offset, 16))
                       .arg(QString::fromUtf8(modName));
            std::free(demangled);
        } else if (rawSyms && rawSyms[i]) {
            line = QString::fromUtf8(rawSyms[i]);
        } else {
            line = QStringLiteral("0x%1").arg(QString::number(reinterpret_cast<uintptr_t>(frames[i]), 16));
        }

        // Skip our own signal handler frame so top frames show the offending GUI stack.
        if (i < 2 && line.contains(QLatin1String("watchdogSignalHandler")))
            continue;
        out.append(line);
    }

    std::free(rawSyms);
    return out;
}

class WatchdogState {
public:
    bool start(int requestedThresholdMs) {
        QMutexLocker apiLock(&m_lifecycleMutex);
        if (m_active.load(std::memory_order_acquire))
            return true;

        if (qEnvironmentVariable("CHITRA_WATCHDOG_DISABLE") == QLatin1String("1"))
            return false;

        auto *dispatcher = QAbstractEventDispatcher::instance();
        if (!dispatcher)
            return false;

        int threshold = requestedThresholdMs > 0 ? requestedThresholdMs : GuiWatchdog::kDefaultThresholdMs;
        if (qEnvironmentVariableIsSet("CHITRA_WATCHDOG_THRESHOLD_MS")) {
            bool ok = false;
            const int envVal = qEnvironmentVariableIntValue("CHITRA_WATCHDOG_THRESHOLD_MS", &ok);
            if (ok && envVal > 0)
                threshold = envVal;
        }

#if defined(__GLIBC__)
        // Warm up glibc's unwinder (libgcc_s) on the GUI thread before installing
        // the signal handler so ::backtrace() inside SIGUSR2 never triggers dlopen.
        void *warmup[4]{};
        (void)::backtrace(warmup, 4);
#endif

        m_thresholdMs = threshold;
        m_thresholdNs = int64_t(threshold) * 1000000LL;
        m_guiQThread.store(QThread::currentThread(), std::memory_order_release);
        m_guiThread = ::pthread_self();
        m_busySinceNs.store(0, std::memory_order_release);
        m_dispatchSeq.store(0, std::memory_order_release);
        m_reportedSeq.store(0, std::memory_order_release);
        m_stop.store(false, std::memory_order_release);
        m_parked.store(false, std::memory_order_release);
        g_capture.state.store(0, std::memory_order_release);

        {
            QMutexLocker dataLock(&m_dataMutex);
            m_stage = QStringLiteral("app");
            m_stalls.clear();
            m_totalStalls = 0;
        }

        struct sigaction sa{};
        sa.sa_handler = watchdogSignalHandler;
        sigemptyset(&sa.sa_mask);
        // SA_RESTART ensures blocking syscalls (poll/read/futex) resume transparently.
        sa.sa_flags = SA_RESTART;
        if (::sigaction(kSignalNum, &sa, &m_oldAction) != 0)
            return false;
        m_signalInstalled = true;

        // Disarm whenever the GUI event loop (or a nested modal loop) enters poll().
        m_blockConn = QObject::connect(dispatcher, &QAbstractEventDispatcher::aboutToBlock,
                                       dispatcher, [this] { endActiveDispatch(); }, Qt::DirectConnection);

        m_active.store(true, std::memory_order_release);
        m_thread = std::thread([this] { runMonitor(); });
        return true;
    }

    void stop() {
        QMutexLocker apiLock(&m_lifecycleMutex);
        if (!m_active.load(std::memory_order_acquire))
            return;

        QObject::disconnect(m_blockConn);
        m_active.store(false, std::memory_order_release);
        m_guiQThread.store(nullptr, std::memory_order_release);
        m_busySinceNs.store(0, std::memory_order_release);
        m_stop.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(m_sleepMutex);
            m_cv.notify_all();
        }
        if (m_thread.joinable())
            m_thread.join();

        if (m_signalInstalled) {
            ::sigaction(kSignalNum, &m_oldAction, nullptr);
            m_signalInstalled = false;
        }
        g_capture.state.store(0, std::memory_order_release);
    }

    bool isActive() const { return m_active.load(std::memory_order_acquire); }
    int thresholdMs() const { return m_thresholdMs; }

    void setStage(const QString &stage) {
        QMutexLocker lock(&m_dataMutex);
        m_stage = stage;
    }

    void resetStalls() {
        QMutexLocker lock(&m_dataMutex);
        m_stalls.clear();
        m_totalStalls = 0;
        if (m_busySinceNs.load(std::memory_order_acquire) != 0) {
            m_dispatchSeq.fetch_add(1, std::memory_order_release);
            m_busySinceNs.store(monotonicNowNs(), std::memory_order_seq_cst);
        }
    }

    int stallCount() const {
        QMutexLocker lock(&m_dataMutex);
        return m_totalStalls;
    }

    QVector<GuiStallRecord> stalls() const {
        QMutexLocker lock(&m_dataMutex);
        return m_stalls;
    }

    bool beginDispatch() {
        if (!m_active.load(std::memory_order_relaxed))
            return false;
        if (QThread::currentThread() != m_guiQThread.load(std::memory_order_relaxed))
            return false;
        // If already armed by an enclosing notify() (without an intervening nested poll()),
        // keep the outer dispatch start timestamp.
        if (m_busySinceNs.load(std::memory_order_relaxed) != 0)
            return false;

        const int64_t now = monotonicNowNs();
        m_dispatchSeq.fetch_add(1, std::memory_order_release);
        // Dekker seq_cst pair with runMonitor() prevents lost wakeups.
        m_busySinceNs.store(now, std::memory_order_seq_cst);
        if (m_parked.load(std::memory_order_seq_cst)) {
            std::lock_guard<std::mutex> lock(m_sleepMutex);
            m_cv.notify_one();
        }
        return true;
    }

    void endDispatch(bool armedByThisCall) {
        if (!armedByThisCall)
            return;
        endActiveDispatch();
    }

private:
    void endActiveDispatch() {
        const int64_t since = m_busySinceNs.exchange(0, std::memory_order_acq_rel);
        if (since <= 0)
            return;
        const int64_t elapsedNs = monotonicNowNs() - since;
        if (elapsedNs <= m_thresholdNs)
            return;

        const uint64_t seq = m_dispatchSeq.load(std::memory_order_acquire);
        const double elapsedMs = double(elapsedNs) / 1e6;
        if (m_reportedSeq.load(std::memory_order_acquire) == seq) {
            QMutexLocker lock(&m_dataMutex);
            if (!m_stalls.isEmpty())
                m_stalls.last().elapsedMs = elapsedMs;
        } else if (m_reportedSeq.exchange(seq, std::memory_order_acq_rel) != seq) {
            void *frames[kMaxFrames]{};
#if defined(__GLIBC__)
            const int count = ::backtrace(frames, kMaxFrames);
#else
            const int count = 0;
#endif
            recordAndLogStall(elapsedMs, elapsedMs, symbolizeFrames(frames, count));
        }
    }

    void runMonitor() {
        while (!m_stop.load(std::memory_order_acquire)) {
            const int64_t since = m_busySinceNs.load(std::memory_order_acquire);
            if (since == 0) {
                // Park indefinitely with zero wakeups while the GUI thread is idle in poll().
                std::unique_lock<std::mutex> lock(m_sleepMutex);
                m_parked.store(true, std::memory_order_seq_cst);
                if (m_busySinceNs.load(std::memory_order_seq_cst) == 0 && !m_stop.load(std::memory_order_acquire)) {
                    m_cv.wait(lock, [this] {
                        return m_stop.load(std::memory_order_acquire)
                            || m_busySinceNs.load(std::memory_order_acquire) != 0;
                    });
                }
                m_parked.store(false, std::memory_order_release);
                continue;
            }

            const uint64_t seq = m_dispatchSeq.load(std::memory_order_acquire);
            if (m_reportedSeq.load(std::memory_order_acquire) == seq) {
                std::unique_lock<std::mutex> lock(m_sleepMutex);
                m_cv.wait_for(lock, std::chrono::milliseconds(m_thresholdMs), [this] {
                    return m_stop.load(std::memory_order_acquire);
                });
                continue;
            }

            const int64_t now = monotonicNowNs();
            const int64_t deadline = since + m_thresholdNs;
            if (now < deadline) {
                std::unique_lock<std::mutex> lock(m_sleepMutex);
                m_cv.wait_for(lock, std::chrono::nanoseconds(deadline - now), [this] {
                    return m_stop.load(std::memory_order_acquire);
                });
                continue;
            }

            const int64_t checkSince = m_busySinceNs.load(std::memory_order_acquire);
            const uint64_t checkSeq = m_dispatchSeq.load(std::memory_order_acquire);
            if (checkSince == 0 || checkSeq != seq)
                continue;

            const double detectedMs = double(monotonicNowNs() - checkSince) / 1e6;
            if (detectedMs <= double(m_thresholdMs))
                continue;

            if (m_reportedSeq.exchange(seq, std::memory_order_acq_rel) == seq)
                continue;

            void *capturedFrames[kMaxFrames]{};
            int capturedCount = 0;
            g_capture.count = 0;
            g_capture.state.store(1, std::memory_order_release);
            if (::pthread_kill(m_guiThread, kSignalNum) == 0) {
                const int64_t waitEnd = monotonicNowNs() + 50000000LL; // 50 ms cap
                while (g_capture.state.load(std::memory_order_acquire) != 2
                       && monotonicNowNs() < waitEnd
                       && !m_stop.load(std::memory_order_acquire)) {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
                if (g_capture.state.load(std::memory_order_acquire) == 2) {
                    capturedCount = std::min(g_capture.count, kMaxFrames);
                    std::memcpy(capturedFrames, g_capture.frames, size_t(capturedCount) * sizeof(void *));
                }
            }
            g_capture.state.store(0, std::memory_order_release);

            recordAndLogStall(detectedMs, detectedMs, symbolizeFrames(capturedFrames, capturedCount));
        }
    }

    void recordAndLogStall(double elapsedMs, double detectedAtMs, const QStringList &frames) {
        QString stage;
        {
            QMutexLocker lock(&m_dataMutex);
            stage = m_stage;
            ++m_totalStalls;
            if (m_stalls.size() < kMaxStoredStalls) {
                GuiStallRecord rec;
                rec.stage = stage;
                rec.elapsedMs = elapsedMs;
                rec.detectedAtMs = detectedAtMs;
                rec.backtrace = frames;
                m_stalls.append(std::move(rec));
            }
        }

        // Write via stderr without touching Qt's logging mutex (deadlock-free).
        QByteArray msg = QStringLiteral("[GuiWatchdog] WARNING: GUI thread blocked for >= %1 ms (observed %2 ms, stage=%3)\n")
                             .arg(m_thresholdMs)
                             .arg(elapsedMs, 0, 'f', 1)
                             .arg(stage)
                             .toUtf8();
        const int limit = std::min<int>(frames.size(), 16);
        for (int i = 0; i < limit; ++i) {
            msg.append(QStringLiteral("  #%1 %2\n").arg(i).arg(frames.at(i)).toUtf8());
        }
        std::fwrite(msg.constData(), 1, size_t(msg.size()), stderr);
        std::fflush(stderr);
    }

    QMutex m_lifecycleMutex;
    mutable QMutex m_dataMutex;
    std::mutex m_sleepMutex;
    std::condition_variable m_cv;
    std::thread m_thread;
    std::atomic<QThread *> m_guiQThread{nullptr};
    pthread_t m_guiThread{};
    struct sigaction m_oldAction{};
    bool m_signalInstalled = false;

    QMetaObject::Connection m_blockConn;

    int m_thresholdMs = GuiWatchdog::kDefaultThresholdMs;
    int64_t m_thresholdNs = int64_t(GuiWatchdog::kDefaultThresholdMs) * 1000000LL;
    std::atomic<bool> m_active{false};
    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_parked{false};
    std::atomic<int64_t> m_busySinceNs{0};
    std::atomic<uint64_t> m_dispatchSeq{0};
    std::atomic<uint64_t> m_reportedSeq{0};

    QString m_stage = QStringLiteral("app");
    QVector<GuiStallRecord> m_stalls;
    int m_totalStalls = 0;
};

WatchdogState &instance() {
    static WatchdogState s;
    return s;
}

} // namespace

bool GuiWatchdog::install(int thresholdMs) { return instance().start(thresholdMs); }
void GuiWatchdog::uninstall() { instance().stop(); }
bool GuiWatchdog::isActive() { return instance().isActive(); }
int GuiWatchdog::thresholdMs() { return instance().thresholdMs(); }
void GuiWatchdog::setStage(const QString &stage) { instance().setStage(stage); }
void GuiWatchdog::resetStalls() { instance().resetStalls(); }
int GuiWatchdog::stallCount() { return instance().stallCount(); }
QVector<GuiStallRecord> GuiWatchdog::stalls() { return instance().stalls(); }
bool GuiWatchdog::beginDispatch() { return instance().beginDispatch(); }
void GuiWatchdog::endDispatch(bool armedByThisCall) { instance().endDispatch(armedByThisCall); }

bool GuiApplication::notify(QObject *receiver, QEvent *event) {
    const bool armed = GuiWatchdog::beginDispatch();
    struct Guard {
        bool armed;
        ~Guard() { GuiWatchdog::endDispatch(armed); }
    } guard{armed};
    return QGuiApplication::notify(receiver, event);
}

} // namespace chitra

#endif // CHITRA_GUI_WATCHDOG
