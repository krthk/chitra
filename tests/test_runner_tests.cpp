// The dispatcher that chitra_tests and chitra_ui_tests share (test_runner.h), tested on two
// small classes of its own: this program runs itself as their suite and reads what came out.
#include "test_runner.h"

#include <QProcess>
#include <QTemporaryDir>
#include <QtTest>

#include <cstdio>

namespace {
const char kAsSuite[] = "CHITRA_TEST_RUNNER_AS_SUITE";
const char kHold[] = "CHITRA_TEST_RUNNER_HOLD";
}

class AlphaFixture : public QObject {
    Q_OBJECT
private slots:
    // Asked to, holds a temporary folder, says where, and waits to be told to go on.
    void passes() {
        if (!qEnvironmentVariableIsSet(kHold))
            return;
        const QTemporaryDir held;
        std::printf("holding %s\n", qPrintable(held.path()));
        std::fflush(stdout);
        std::getchar();
    }
    void rows_data() {
        QTest::addColumn<int>("n");
        QTest::newRow("one") << 1;
        QTest::newRow("two") << 2;
    }
    void rows() {
        QFETCH(int, n);
        QVERIFY(n > 0);
    }
};
CHITRA_TEST_CLASS(AlphaFixture)

class BetaFixture : public QObject {
    Q_OBJECT
private slots:
    void works() {}
    void fails() { QFAIL("meant to fail"); }
};
CHITRA_TEST_CLASS(BetaFixture)

class TestRunnerTests : public QObject {
    Q_OBJECT

    struct Run {
        int exitCode = -1;
        QByteArray out, err;
        // What ran, as the text report names it: "AlphaFixture::rows(two)".
        QStringList ran() const {
            QStringList names;
            for (const QByteArray &line : out.split('\n')) {
                if (!line.startsWith("PASS   : ") && !line.startsWith("FAIL!  : "))
                    continue;
                const QByteArray name = line.mid(9).split(' ').first();
                if (!name.endsWith("::initTestCase()") && !name.endsWith("::cleanupTestCase()"))
                    names << QString::fromUtf8(name);
            }
            return names;
        }
    };

    static QProcessEnvironment suiteEnvironment() {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(kAsSuite, "1");
        return env;
    }

    static Run suite(const QStringList &arguments, const QProcessEnvironment &env = suiteEnvironment()) {
        QProcess process;
        process.setProcessEnvironment(env);
        process.start(QCoreApplication::applicationFilePath(), arguments);
        Run run;
        if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
            return run;
        run.exitCode = process.exitCode();
        run.out = process.readAllStandardOutput();
        run.err = process.readAllStandardError();
        return run;
    }

    // Starts a run that stops in passes() holding a temporary folder, and returns that folder.
    static QString startHolding(QProcess &process, const QString &temp) {
        QProcessEnvironment env = suiteEnvironment();
        env.insert(kHold, "1");
        env.insert("TMPDIR", temp);
        process.setProcessEnvironment(env);
        process.start(QCoreApplication::applicationFilePath(), {"passes"});
        QByteArray out;
        while (process.waitForReadyRead(60000)) {
            out += process.readAllStandardOutput();
            const int start = out.indexOf("holding ");
            const int end = start < 0 ? -1 : out.indexOf('\n', start);
            if (end >= 0)
                return QString::fromUtf8(out.mid(start + 8, end - start - 8));
        }
        return {};
    }

private slots:
    // A killed run never gets to remove its temporary folders; the next one does, and leaves
    // those of a run that is still going.
    void theNextRunRemovesWhatAKilledRunLeft() {
        const QTemporaryDir temp;
        QVERIFY(temp.isValid());
        QProcess killed, running;
        const QString left = startHolding(killed, temp.path());
        const QString held = startHolding(running, temp.path());
        QVERIFY(left.startsWith(temp.path()));
        QVERIFY(held.startsWith(temp.path()));
        killed.kill();
        QVERIFY(killed.waitForFinished(60000));
        QVERIFY(QDir(left).exists());

        QProcessEnvironment env = suiteEnvironment();
        env.insert("TMPDIR", temp.path());
        QCOMPARE(suite({"works"}, env).exitCode, 0);
        QVERIFY(!QDir(left).exists());
        QVERIFY(QDir(held).exists());

        running.write("\n");
        QVERIFY(running.waitForFinished(60000));
        QCOMPARE(running.exitCode(), 0);
        QCOMPARE(QDir(temp.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList());
    }

    void aClassNameRunsThatClassOnly() {
        const Run all = suite({"AlphaFixture"});
        QCOMPARE(all.exitCode, 0);
        QCOMPARE(all.ran(), QStringList({"AlphaFixture::passes()", "AlphaFixture::rows(one)", "AlphaFixture::rows(two)"}));

        const Run one = suite({"BetaFixture", "works"});
        QCOMPARE(one.exitCode, 0);
        QCOMPARE(one.ran(), QStringList{"BetaFixture::works()"});
    }

    void functionsRunInTheClassThatHasThem() {
        const Run run = suite({"works", "rows:two", "passes"});
        QCOMPARE(run.exitCode, 0);
        QCOMPARE(run.ran(), QStringList({"AlphaFixture::rows(two)", "AlphaFixture::passes()", "BetaFixture::works()"}));
    }

    void aFailureInAnyClassFailsTheRun() {
        const Run everything = suite({});
        QVERIFY(everything.exitCode > 0);
        QCOMPARE(everything.ran(), QStringList({"AlphaFixture::passes()", "AlphaFixture::rows(one)", "AlphaFixture::rows(two)",
                                                "BetaFixture::works()", "BetaFixture::fails()"}));
        QVERIFY2(everything.out.contains("1 of 2 test classes failed: BetaFixture"), everything.out.constData());

        // Also when the class that fails runs before one that passes, and when it runs alone.
        QVERIFY(suite({"fails", "passes"}).exitCode > 0);
        QVERIFY(suite({"BetaFixture"}).exitCode > 0);
        QCOMPARE(suite({"passes", "works"}).exitCode, 0);
    }

    void thePartsOfAClassRunEveryFunctionOnce() {
        const Run first = suite({"AlphaFixture", "--part", "1/2"});
        QCOMPARE(first.exitCode, 0);
        QCOMPARE(first.ran(), QStringList{"AlphaFixture::passes()"});
        const Run second = suite({"AlphaFixture", "--part", "2/2"});
        QCOMPARE(second.exitCode, 0);
        QCOMPARE(second.ran(), QStringList({"AlphaFixture::rows(one)", "AlphaFixture::rows(two)"}));
        QVERIFY(suite({"BetaFixture", "--part", "2/2"}).exitCode > 0); // fails() is its second
    }

    void aPartThatIsNoneRunsNothing() {
        // The third of three parts of two functions is empty: that must not run the whole class.
        for (const char *spec : {"3/3", "0/2", "3/2", "1", "a/b", ""}) {
            const Run run = suite({"AlphaFixture", "--part", spec});
            QCOMPARE(run.exitCode, 1);
            QCOMPARE(run.ran(), QStringList());
        }
        QCOMPARE(suite({"AlphaFixture", "--part"}).exitCode, 1);
    }

    void anUnknownFunctionRunsNothing() {
        const Run run = suite({"passes", "noSuchTest"});
        QCOMPARE(run.exitCode, 1);
        QCOMPARE(run.ran(), QStringList());
        QVERIFY2(run.err.contains("noSuchTest"), run.err.constData());
    }

    void severalClassesWriteAReportEach() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto report = [&](const QString &name) {
            QFile file(dir.filePath(name));
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        };
        QVERIFY(suite({"-o", dir.filePath("all.xml") + ",junitxml"}).exitCode > 0);
        QVERIFY(!QFile::exists(dir.filePath("all.xml"))); // each class would have overwritten it
        QVERIFY(report("all__AlphaFixture.xml").contains("name=\"passes\""));
        QVERIFY(!report("all__AlphaFixture.xml").contains("name=\"works\""));
        QVERIFY(report("all__BetaFixture.xml").contains("name=\"works\""));
        QVERIFY(report("all__BetaFixture.xml").contains("name=\"fails\""));

        // One class: the name that was given, whichever way the class was chosen.
        QCOMPARE(suite({"-o", dir.filePath("function.xml") + ",junitxml", "passes"}).exitCode, 0);
        QVERIFY(report("function.xml").contains("name=\"passes\""));
        QCOMPARE(suite({"AlphaFixture", "-o", dir.filePath("class.xml") + ",junitxml"}).exitCode, 0);
        QVERIFY(report("class.xml").contains("name=\"rows(two)\""));
    }

    void functionsListsEveryClass() {
        const Run run = suite({"-functions"});
        QCOMPARE(run.exitCode, 0);
        QCOMPARE(run.out.trimmed().split('\n'), QByteArrayList({"passes()", "rows()", "works()", "fails()"}));
    }
};

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    if (qEnvironmentVariableIsSet(kAsSuite))
        return chitra_test_runner::run(argc, argv);
    TestRunnerTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "test_runner_tests.moc"
