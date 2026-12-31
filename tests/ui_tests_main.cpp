// Click-through UI tests: the chitra_ui_tests executable. Every class registers itself (test_runner.h).
#include "ui_test_support.h"

#ifdef CHITRA_TEST_CAN_PACE
#include <qpa/qwindowsysteminterface_p.h>

// CHITRA_TEST_PACE_MS=N: the app gets N ms before each click and key press, so what it does by itself is done by then.
// A test that only passes when it acts sooner fails here on every machine, not now and then on a slow one.
// Here and not in an event filter: by then Qt has already marked the button as pressed or let go.
class Pace : public QWindowSystemEventHandler {
public:
    explicit Pace(int ms) : m_ms(ms) {}
    int waits = 0;

    bool sendEvent(QWindowSystemInterfacePrivate::WindowSystemEvent *event) override {
        if (isAction(event) && !m_waiting && AtSpeed::count == 0) {
            m_waiting = true;
            ++waits;
            QTest::qWait(m_ms);
            m_waiting = false;
        }
        return QWindowSystemEventHandler::sendEvent(event);
    }

private:
    // The first letter of a word is one, the others aren't: a word is typed in one go.
    bool isAction(QWindowSystemInterfacePrivate::WindowSystemEvent *event) {
        if (event->type == QWindowSystemInterfacePrivate::Mouse) {
            m_typing = false;
            return static_cast<QWindowSystemInterfacePrivate::MouseEvent *>(event)->buttonType != QEvent::MouseMove;
        }
        if (event->type != QWindowSystemInterfacePrivate::Key)
            return false;
        const auto *key = static_cast<QWindowSystemInterfacePrivate::KeyEvent *>(event);
        if (key->keyType != QEvent::KeyPress)
            return false;
        const bool letter = !key->unicode.isEmpty() && key->unicode.at(0).isLetterOrNumber();
        return !(std::exchange(m_typing, letter) && letter);
    }

    const int m_ms;
    bool m_waiting = false;
    bool m_typing = false;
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
    std::printf("pace: waited %d times %d ms\n", pace.waits, paceMs);
    return result;
#else
    std::fprintf(stderr, "CHITRA_TEST_PACE_MS needs Qt's private headers (Qt6::GuiPrivate) at build time\n");
    return 1;
#endif
}
