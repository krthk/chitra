// Click-through UI tests: the chitra_ui_tests executable. Every class registers itself (test_runner.h).
#include "ui_test_support.h"

int main(int argc, char *argv[]) {
    QGuiApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi, true);
    QTEST_SET_MAIN_SOURCE_PATH
    return chitra_test_runner::run(argc, argv);
}
