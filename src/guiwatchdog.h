// Debug-build GUI-thread watchdog (F0.2): a backtrace of the GUI thread whenever one event-loop dispatch takes longer
// than a threshold (16 ms by default), with zero wakeups while idle. Without CHITRA_GUI_WATCHDOG (Release) every entry
// point is an inline no-op and GuiApplication is QGuiApplication.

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
