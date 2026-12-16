// Single instance (F0.5), proven with real processes: this test is the running
// instance and launches itself again as the "second launch". Needs a session bus,
// which CMake gives it with dbus-run-session.

#include <QCoreApplication>
#include <QDBusConnection>
#include <QProcess>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QtTest>

#include "singleinstance.h"

#include <pwd.h>
#include <unistd.h>

using chitra::SingleInstance;

namespace {

// Child modes: `--claim` exits 0 when it became the instance, 2 when the name was taken;
// `--forward TOKEN URI...` exits 0 when the running instance accepted the hand-over, 1 otherwise.
int runChild(const QStringList &args) {
    if (args.value(1) == QLatin1String("--claim")) {
        SingleInstance instance;
        return instance.claim() ? 0 : 2;
    }
    return SingleInstance::forward(args.mid(3), args.value(2)) ? 0 : 1;
}

} // namespace

class SingleInstanceTests : public QObject {
    Q_OBJECT
    QTemporaryDir m_dataHome;

    // Starts a copy of this test binary without blocking this process's event loop,
    // which has to answer the child's D-Bus call.
    std::unique_ptr<QProcess> launch(const QStringList &args) {
        auto process = std::make_unique<QProcess>();
        process->setProcessChannelMode(QProcess::ForwardedChannels);
        process->start(QCoreApplication::applicationFilePath(), args);
        return process;
    }

    static int finish(QProcess &process) {
        if (!process.waitForFinished(15000)) {
            process.kill();
            return -1;
        }
        return process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -2;
    }

private slots:
    void initTestCase() {
        if (!QDBusConnection::sessionBus().isConnected())
            QSKIP("no session bus (run under dbus-run-session)");
        QVERIFY(m_dataHome.isValid());
        // Children inherit this: all of them name the same catalog, apart from any real one.
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
    }

    void nameIsScopedToTheDataDirectory() {
        const QString here = SingleInstance::serviceName();
        qputenv("XDG_DATA_HOME", (m_dataHome.path() + QStringLiteral("/other")).toUtf8());
        const QString other = SingleInstance::serviceName();
        qputenv("XDG_DATA_HOME", m_dataHome.path().toUtf8());
        QVERIFY(here.startsWith(QLatin1String("org.chitra.Chitra.")));
        QVERIFY(here != other);
        QCOMPARE(SingleInstance::serviceName(), here);
    }

    void onlyTheAccountsOwnCatalogGetsThePlainName() {
        // serviceName() only reads paths: nothing here touches the real catalog.
        const QByteArray savedHome = qgetenv("HOME");
        const QByteArray savedData = qgetenv("XDG_DATA_HOME");
        const QByteArray accountHome = getpwuid(getuid())->pw_dir;

        // The installed app: the login's home, XDG_DATA_HOME unset or pointing at the default.
        qputenv("HOME", accountHome);
        qunsetenv("XDG_DATA_HOME");
        const QString installed = SingleInstance::serviceName();
        qputenv("XDG_DATA_HOME", accountHome + "/.local/share/");
        const QString installedExplicit = SingleInstance::serviceName();
        // A QA run: a private HOME, so the same relative path names another catalog.
        qputenv("HOME", m_dataHome.path().toUtf8());
        qunsetenv("XDG_DATA_HOME");
        const QString privateHome = SingleInstance::serviceName();

        qputenv("HOME", savedHome);
        qputenv("XDG_DATA_HOME", savedData);
        QCOMPARE(installed, QStringLiteral("org.chitra.Chitra"));
        QCOMPARE(installedExplicit, QStringLiteral("org.chitra.Chitra"));
        QVERIFY(privateHome.startsWith(QLatin1String("org.chitra.Chitra.i")));
        QVERIFY(SingleInstance::serviceName().startsWith(QLatin1String("org.chitra.Chitra.i")));
    }

    void launchWithNobodyRunningHasNothingToForwardTo() {
        auto second = launch({QStringLiteral("--forward"), QString(), QStringLiteral("file:///x")});
        QCOMPARE(finish(*second), 1);
    }

    void secondProcessCannotClaimTheName() {
        SingleInstance running;
        QVERIFY(running.claim());
        auto second = launch({QStringLiteral("--claim")});
        QCOMPARE(finish(*second), 2);
    }

    void relaunchWithFilesReachesTheRunningInstance() {
        SingleInstance running;
        QVERIFY(running.claim());
        QSignalSpy opened(&running, &SingleInstance::openRequested);
        QSignalSpy activated(&running, &SingleInstance::activateRequested);

        const QStringList uris = {QStringLiteral("file:///tmp/a%20b.jpg"), QStringLiteral("file:///tmp/c.mov")};
        auto second = launch(QStringList{QStringLiteral("--forward"), QStringLiteral("tok-123")} + uris);
        QVERIFY(opened.wait(15000));
        QCOMPARE(finish(*second), 0);

        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.at(0).at(0).toStringList(), uris);
        QCOMPARE(opened.at(0).at(1).toString(), QStringLiteral("tok-123"));
        // The window is brought forward with the same token.
        QCOMPARE(activated.size(), 1);
        QCOMPARE(activated.at(0).at(0).toString(), QStringLiteral("tok-123"));
    }

    void relaunchWithoutFilesJustActivates() {
        SingleInstance running;
        QVERIFY(running.claim());
        QSignalSpy opened(&running, &SingleInstance::openRequested);
        QSignalSpy activated(&running, &SingleInstance::activateRequested);

        auto second = launch({QStringLiteral("--forward"), QStringLiteral("tok-9")});
        QVERIFY(activated.wait(15000));
        QCOMPARE(finish(*second), 0);

        QCOMPARE(activated.at(0).at(0).toString(), QStringLiteral("tok-9"));
        QCOMPARE(opened.size(), 0);
    }

    void aSuccessorCanClaimOnceTheInstanceIsGone() {
        {
            SingleInstance first;
            QVERIFY(first.claim());
        }
        auto next = launch({QStringLiteral("--claim")});
        QCOMPARE(finish(*next), 0);
    }

    void argumentsBecomeAbsoluteUris() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile photo(dir.filePath(QStringLiteral("a b.jpg")));
        QVERIFY(photo.open(QIODevice::WriteOnly));
        photo.close();

        const QStringList uris = chitra::urisFromArguments(
            {QStringLiteral("-x"), QStringLiteral("a b.jpg"), QStringLiteral("missing.jpg"),
             QStringLiteral("https://example.com/p.jpg")},
            dir.path());
        QCOMPARE(uris, (QStringList{QUrl::fromLocalFile(photo.fileName()).toString(QUrl::FullyEncoded),
                                    QStringLiteral("https://example.com/p.jpg")}));
    }
};

int main(int argc, char *argv[]) {
    QCoreApplication app(argc, argv);
    const QStringList args = app.arguments();
    if (args.value(1) == QLatin1String("--claim") || args.value(1) == QLatin1String("--forward"))
        return runChild(args);
    SingleInstanceTests tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "single_instance_tests.moc"
