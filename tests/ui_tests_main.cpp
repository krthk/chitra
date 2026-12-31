// Click-through UI tests: the chitra_ui_tests executable. Every class registers itself (test_runner.h).
#include "ui_test_support.h"

// Some distributions package Qt's private headers apart: without them everything but the paced run works.
#if __has_include(<qpa/qwindowsysteminterface_p.h>)
#define CHITRA_TEST_CAN_PACE
#include <qpa/qwindowsysteminterface_p.h>

// CHITRA_TEST_PACE_MS=N: the app gets N ms before each click and key press, so what it does by itself is done by then.
// A test that only passes when it acts sooner fails here on every machine, not now and then on a slow one.
// Here and not in an event filter: by then Qt has already marked the button as pressed or let go.
class Pace : public QWindowSystemEventHandler {
public:
    explicit Pace(int ms) : m_ms(ms) {}

    bool sendEvent(QWindowSystemInterfacePrivate::WindowSystemEvent *event) override {
        if (isAction(event) && !m_waiting && AtSpeed::count == 0) {
            m_waiting = true;
            ++AtSpeed::waits;
            QTest::qWait(m_ms);
            m_waiting = false;
        }
        return QWindowSystemEventHandler::sendEvent(event);
    }

private:
    static bool isAction(QWindowSystemInterfacePrivate::WindowSystemEvent *event) {
        if (event->type == QWindowSystemInterfacePrivate::Mouse)
            return static_cast<QWindowSystemInterfacePrivate::MouseEvent *>(event)->buttonType != QEvent::MouseMove;
        return event->type == QWindowSystemInterfacePrivate::Key
            && static_cast<QWindowSystemInterfacePrivate::KeyEvent *>(event)->keyType == QEvent::KeyPress;
    }

    const int m_ms;
    bool m_waiting = false;
};
#endif

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi, true);
    QTEST_SET_MAIN_SOURCE_PATH
    const int paceMs = qEnvironmentVariableIntValue("CHITRA_TEST_PACE_MS");
    if (paceMs <= 0)
        return chitra_test_runner::run(argc, argv);
#ifdef CHITRA_TEST_CAN_PACE
    Pace pace(paceMs);
    QWindowSystemInterfacePrivate::installWindowSystemEventHandler(&pace);
    const int result = chitra_test_runner::run(argc, argv);
    QWindowSystemInterfacePrivate::removeWindowSystemEventhandler(&pace);
    std::printf("pace: waited %d times %d ms\n", AtSpeed::waits, paceMs);
    return result;
#else
    std::fprintf(stderr, "CHITRA_TEST_PACE_MS needs Qt's private headers (Qt6::GuiPrivate) at build time\n");
    return 1;
#endif
}
