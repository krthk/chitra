// Debug-build GUI-thread watchdog (F0.2): detects GUI event-loop dispatches
// blocked for longer than a threshold (default 16 ms) and captures a backtrace
// of the blocked GUI thread with zero wakeups while idle.
//
// In Release builds (when CHITRA_GUI_WATCHDOG is not defined), every entry
// point compiles to an inline no-op and GuiApplication aliases QGuiApplication
// directly with zero threads, timers, or runtime cost.

#pragma once

#include <QGuiApplication>
#include <QString>
#include <QStringList>
#include <QVector>

namespace chitra {

struct GuiStallRecord {
    QString stage;
    double elapsedMs = 0.0;
    double detectedAtMs = 0.0;
    QStringList backtrace;
};

class GuiWatchdog {
public:
    static constexpr int kDefaultThresholdMs = 16;

    static bool isCompiledIn() {
#ifdef CHITRA_GUI_WATCHDOG
        return true;
#else
        return false;
#endif
    }

#ifdef CHITRA_GUI_WATCHDOG
    // Installs the watchdog on the current (GUI) thread's QAbstractEventDispatcher.
    // Respects CHITRA_WATCHDOG_DISABLE=1 and CHITRA_WATCHDOG_THRESHOLD_MS=<ms>.
    static bool install(int thresholdMs = kDefaultThresholdMs);
    static void uninstall();

    static bool isActive();
    static int thresholdMs();
    static void setStage(const QString &stage);
    static void resetStalls();
    static int stallCount();
    static QVector<GuiStallRecord> stalls();

    // Internal dispatch hooks used by GuiApplication::notify().
    static bool beginDispatch();
    static void endDispatch(bool armedByThisCall);
#else
    static bool install(int = kDefaultThresholdMs) { return false; }
    static void uninstall() {}
    static bool isActive() { return false; }
    static int thresholdMs() { return kDefaultThresholdMs; }
    static void setStage(const QString &) {}
    static void resetStalls() {}
    static int stallCount() { return 0; }
    static QVector<GuiStallRecord> stalls() { return {}; }
#endif
};

#ifdef CHITRA_GUI_WATCHDOG
class GuiApplication : public QGuiApplication {
public:
    using QGuiApplication::QGuiApplication;
    bool notify(QObject *receiver, QEvent *event) override;
};
#else
using GuiApplication = QGuiApplication;
#endif

} // namespace chitra
