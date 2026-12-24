// One executable holds a suite's test classes (chitra_tests, chitra_ui_tests). Each class
// registers itself with CHITRA_TEST_CLASS, and run() picks which of them to run:
//   <exe> ClassName [Qt Test arguments]   that class
//   <exe> [options] testFunction[:tag]... each function, in the class that has it
//   <exe> [options]                       every class
#pragma once

#include <QList>
#include <QObject>

#include <functional>

namespace chitra_test_runner {

struct TestClass {
    const char *name;
    std::function<QObject *()> create;
};

inline QList<TestClass> &testClasses() {
    static QList<TestClass> classes;
    return classes;
}

struct Registration {
    Registration(const char *name, std::function<QObject *()> create) {
        testClasses().append({name, std::move(create)});
    }
};

// After the application object; returns the exit status, non-zero if any class failed.
int run(int argc, char *argv[]);

} // namespace chitra_test_runner

// Once per test class, at file scope. CMake finds this line to give the class its CTest entry.
#define CHITRA_TEST_CLASS(Class) \
    static const chitra_test_runner::Registration registration##Class(#Class, []() -> QObject * { return new Class; });
