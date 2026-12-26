#include "test_runner.h"

#include <QDir>
#include <QFileInfo>
#include <QMetaMethod>
#include <QTemporaryDir>
#include <QtTest>

#include <algorithm>
#include <cstdio>
#include <memory>
#include <optional>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace chitra_test_runner {
namespace {

// A temporary folder is removed by the object that made it, which a killed or crashed run
// never gets to do. So a run keeps everything temporary, its child processes' too, inside a
// folder of its own, which it holds locked, and first removes the folders no run holds any
// more. The kernel drops the lock however a process ends.
class RunDirectory {
public:
    RunDirectory() {
        const QDir temp(QDir::tempPath());
        for (const QString &name : temp.entryList({"chitra-run-*"}, QDir::Dirs | QDir::NoSymLinks)) {
            const QString left = temp.filePath(name);
            const int fd = lock(left, LOCK_NB);
            if (fd < 0)
                continue;
            QDir(left).removeRecursively();
            ::close(fd);
        }
        // Another run may remove the new folder before it is locked: then make another.
        do {
            unlock();
            m_dir.emplace(temp.filePath("chitra-run-XXXXXX"));
            if (!m_dir->isValid())
                return; // the tests report it themselves
            m_lock = lock(m_dir->path(), 0);
        } while (!QFileInfo::exists(m_dir->path()));
        if (m_lock >= 0) // an unlocked folder is another run's to remove: stay out of it
            qputenv("TMPDIR", QFile::encodeName(m_dir->path()));
    }
    ~RunDirectory() {
        m_dir.reset(); // while still locked
        unlock();
    }
    Q_DISABLE_COPY_MOVE(RunDirectory)

private:
    // The folder's descriptor, holding its lock, or -1. Also -1 for a link or another user's
    // folder: in a shared temporary directory those are not a run's to remove.
    static int lock(const QString &path, int flags) {
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        struct stat info;
        if (fd >= 0 && ::fstat(fd, &info) == 0 && info.st_uid == ::getuid() && ::flock(fd, LOCK_EX | flags) == 0)
            return fd;
        if (fd >= 0)
            ::close(fd);
        return -1;
    }
    void unlock() {
        if (m_lock >= 0)
            ::close(m_lock);
        m_lock = -1;
    }

    std::optional<QTemporaryDir> m_dir;
    int m_lock = -1;
};

// Qt Test's own rule for what is a test function: a private void() slot that is no fixture
// or data function. Inherited ones count.
QList<QByteArray> testFunctions(const QObject &object) {
    QList<QByteArray> names;
    const QMetaObject *meta = object.metaObject();
    for (int i = 0; i < meta->methodCount(); ++i) {
        const QMetaMethod method = meta->method(i);
        const QByteArray name = method.name();
        if (method.methodType() != QMetaMethod::Slot || method.access() != QMetaMethod::Private
            || method.parameterCount() != 0 || method.returnMetaType() != QMetaType::fromType<void>()
            || name.startsWith("_q_") || name.endsWith("_data") || name == "initTestCase"
            || name == "cleanupTestCase" || name == "init" || name == "cleanup")
            continue;
        names << name;
    }
    return names;
}

// Qt Test options whose value is the next argument.
bool takesValue(const QByteArray &option) {
    static const QList<QByteArray> options{"-o", "-eventdelay", "-keydelay", "-mousedelay", "-maxwarnings",
                                           "-repeat", "-perfcounter", "-minimumvalue", "-minimumtotal",
                                           "-iterations", "-median"};
    return options.contains(option);
}

// Each qExec overwrites its -o file, so with several classes each gets a file of its own:
// report.xml,junitxml becomes report__ClassName.xml,junitxml.
QByteArray reportFor(const QByteArray &argument, const char *className) {
    const int comma = argument.lastIndexOf(',');
    const QByteArray path = comma < 0 ? argument : argument.left(comma);
    if (path == "-")
        return argument;
    const int slash = path.lastIndexOf('/');
    int dot = path.lastIndexOf('.');
    if (dot <= slash + 1)
        dot = path.size();
    return path.left(dot) + "__" + className + path.mid(dot) + (comma < 0 ? QByteArray() : argument.mid(comma));
}

// "k/n" of --part, adding that part's functions to the arguments: every n-th, from the k-th.
// False when that is no part of the class: qExec without any function would run them all.
bool addPart(const TestClass &testClass, const QByteArray &spec, QList<QByteArray> &arguments) {
    const QList<QByteArray> numbers = spec.split('/');
    if (numbers.size() != 2)
        return false;
    bool isPart = false, isCount = false;
    const int part = numbers[0].toInt(&isPart), parts = numbers[1].toInt(&isCount);
    const std::unique_ptr<QObject> object(testClass.create());
    const QList<QByteArray> functions = testFunctions(*object);
    if (!isPart || !isCount || part < 1 || part > parts || part > functions.size())
        return false;
    for (int i = part - 1; i < functions.size(); i += parts)
        arguments << functions[i];
    return true;
}

int exec(const TestClass &testClass, QList<QByteArray> arguments) {
    QList<char *> argv;
    for (QByteArray &argument : arguments)
        argv << argument.data();
    argv << nullptr;
    const std::unique_ptr<QObject> object(testClass.create());
    return QTest::qExec(object.get(), int(arguments.size()), argv.data());
}

} // namespace

int run(int argc, char *argv[]) {
    const RunDirectory runDirectory;
    QList<TestClass> classes = testClasses();
    // Registration order is link order; names don't depend on it.
    std::sort(classes.begin(), classes.end(),
              [](const TestClass &a, const TestClass &b) { return qstrcmp(a.name, b.name) < 0; });
    const QByteArray program = argv[0];

    if (argc > 1) {
        for (const TestClass &testClass : std::as_const(classes)) {
            if (qstrcmp(argv[1], testClass.name) != 0)
                continue;
            const bool inParts = argc > 2 && qstrcmp(argv[2], "--part") == 0;
            QList<QByteArray> arguments{program};
            for (int i = inParts ? 4 : 2; i < argc; ++i)
                arguments << argv[i];
            if (inParts && (argc < 4 || !addPart(testClass, argv[3], arguments))) {
                std::fprintf(stderr, "%s has no part %s\n", testClass.name, argc < 4 ? "" : argv[3]);
                return 1;
            }
            return exec(testClass, arguments);
        }
    }

    QList<QByteArray> options, wanted;
    bool list = false, allTags = false, help = false;
    for (int i = 1; i < argc; ++i) {
        const QByteArray argument = argv[i];
        if (!argument.startsWith('-')) {
            wanted << argument;
            continue;
        }
        list = list || argument == "-functions";
        allTags = allTags || argument == "-datatags";
        help = help || argument == "-help" || argument == "--help";
        options << argument;
        if (takesValue(argument) && i + 1 < argc)
            options << argv[++i];
    }

    QList<QList<QByteArray>> available;
    for (const TestClass &testClass : std::as_const(classes)) {
        const std::unique_ptr<QObject> object(testClass.create());
        available << testFunctions(*object);
    }

    // Qt's own -functions and -datatags exit after one class.
    if (list) {
        for (const QList<QByteArray> &names : std::as_const(available))
            for (const QByteArray &name : names)
                std::printf("%s()\n", name.constData());
        return 0;
    }
    if (help) {
        std::printf("Test classes (give one as the first argument to run only it):\n");
        for (const TestClass &testClass : std::as_const(classes))
            std::printf("  %s\n", testClass.name);
        std::fflush(stdout);
        return exec(classes.first(), {program, "-help"});
    }
    if (allTags) {
        std::fprintf(stderr, "-datatags lists one class at a time: give a class name first\n");
        return 1;
    }

    QList<QList<QByteArray>> selected(classes.size());
    bool unknown = false;
    for (const QByteArray &spec : std::as_const(wanted)) {
        const int colon = spec.indexOf(':');
        const QByteArray name = colon < 0 ? spec : spec.left(colon);
        bool found = false;
        for (int c = 0; c < classes.size(); ++c) {
            if (available[c].contains(name)) {
                selected[c] << spec;
                found = true;
            }
        }
        if (!found) {
            std::fprintf(stderr, "No test class has a function %s (see -functions and -help)\n", name.constData());
            unknown = true;
        }
    }
    if (unknown)
        return 1;

    QList<int> running;
    for (int c = 0; c < classes.size(); ++c)
        if (wanted.isEmpty() || !selected[c].isEmpty())
            running << c;

    int failures = 0;
    QByteArrayList failed;
    for (int c : std::as_const(running)) {
        QList<QByteArray> arguments{program};
        for (int i = 0; i < options.size(); ++i) {
            arguments << options[i];
            if (running.size() > 1 && options[i] == "-o" && i + 1 < options.size())
                arguments << reportFor(options[++i], classes[c].name);
        }
        arguments << selected[c];
        if (const int result = exec(classes[c], arguments)) {
            failures += result;
            failed << classes[c].name;
        }
    }
    if (running.size() > 1) {
        std::printf("%d of %d test classes failed%s%s\n", int(failed.size()), int(running.size()),
                    failed.isEmpty() ? "" : ": ", failed.join(", ").constData());
    }
    return std::min(failures, 127);
}

} // namespace chitra_test_runner
