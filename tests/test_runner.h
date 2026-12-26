// One executable holds a suite's test classes (chitra_tests, chitra_ui_tests). Each class
// registers itself with CHITRA_TEST_CLASS, and run() picks which of them to run:
//   <exe> ClassName [Qt Test arguments]   that class
//   <exe> ClassName --part k/n [...]      every n-th of its functions, from the k-th: CTest
//                                         runs a long class as n entries side by side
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
// TMPDIR is a folder of this run's own while it lasts; the next run removes it if this one dies.
int run(int argc, char *argv[]);

} // namespace chitra_test_runner

// Once per test class, at file scope. CMake finds this line to give the class its CTest entry.
#define CHITRA_TEST_CLASS(Class) \
    static const chitra_test_runner::Registration registration##Class(#Class, []() -> QObject * { return new Class; });

// The same, for a class that would near CTest's hang guard as one entry (docs/qa.md): CMake and
// scripts/qa.py read the number of parts from this line. A new function needs nothing: every
// function is in exactly one part by its place in the class.
#define CHITRA_TEST_CLASS_IN_PARTS(Class, parts) CHITRA_TEST_CLASS(Class)
