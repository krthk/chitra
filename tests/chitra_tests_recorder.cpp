// Core tests: the recording (diagnostics.record, recorder.h). Run with `chitra_tests RecorderTests [testFunction...]`.
#include "chitra_test_support.h"
#include "recorder.h"
#include "recordprobe.h"
#include "thumbimageprovider.h"

#include <QQmlApplicationEngine>
#include <QSet>

#include <csignal>
#include <thread>

#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

namespace rec = chitra::rec;

namespace {

bool writeText(const QString &path, const QByteArray &data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}

// Every line the recording wrote to dir, oldest file first.
QList<QJsonObject> recordedLines(const QString &dir) {
    QList<QJsonObject> out;
    QDir d(dir);
    for (const QString &name : d.entryList({"*.jsonl"}, QDir::Files, QDir::Name)) {
        QFile f(d.filePath(name));
        if (!f.open(QIODevice::ReadOnly))
            continue;
        for (const QByteArray &line : f.readAll().split('\n')) {
            if (!line.isEmpty())
                out << QJsonDocument::fromJson(line).object();
        }
    }
    return out;
}

// Holds the put() of the thread that set t_gate, before or after it takes its slot (t_gateAfterClaim),
// until released. The hook is set with setPutPauseHookForTest(holdAtGate).
struct PutGate {
    std::atomic<bool> held{false}, released{false};
};
// How the held producer and the one that laps it meet, in aProducerInAnotherEventsSlotDropsItsOwn.
enum Order { Lapped, EarlierWriting, WriterFirst, TwoLaps };

thread_local PutGate *t_gate = nullptr;
thread_local bool t_gateAfterClaim = false;

void holdAtGate(uint64_t, bool claimed) {
    PutGate *gate = t_gate;
    if (!gate || claimed != t_gateAfterClaim)
        return;
    t_gate = nullptr; // one put
    gate->held = true;
    while (!gate->released)
        std::this_thread::yield();
}

// The codes of the busy events that rec::busy(t0 + code ms, (code + 1) us) recorded, and how many
// were dropped. Fails if one came out torn: its time and duration from two different events.
struct BusyCodes {
    QSet<qint64> codes;
    qint64 dropped = 0;
    QString torn;
};

QList<QJsonObject> withEv(const QList<QJsonObject> &lines, const QString &ev);

BusyCodes busyCodes(const QList<QJsonObject> &lines) {
    BusyCodes out;
    double offset = -1;
    for (const QJsonObject &o : withEv(lines, "busy")) {
        const qint64 code = qRound64(o.value("ms").toDouble() * 1000) - 1;
        const double t = o.value("t").toDouble() - double(code);
        if (offset < 0)
            offset = t;
        if (std::abs(t - offset) >= 0.01 && out.torn.isEmpty())
            out.torn = QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Compact));
        out.codes.insert(code);
    }
    for (const QJsonObject &o : withEv(lines, "dropped"))
        out.dropped += o.value("n").toInteger();
    return out;
}

QList<QJsonObject> withEv(const QList<QJsonObject> &lines, const QString &ev) {
    QList<QJsonObject> out;
    for (const QJsonObject &o : lines) {
        if (o.value("ev").toString() == ev)
            out << o;
    }
    return out;
}

QString todayFile(const QString &dir) {
    return QDir(dir).filePath(QDate::currentDate().toString("yyyy-MM-dd") + ".jsonl");
}

// Where the ring for the recording directory dir is: in XDG_RUNTIME_DIR, which these tests
// point at a directory of their own.
QDir ringDir(const QString &dir) { return QDir(rec::ringDirectory(dir)); }

QStringList recoverFiles(const QString &dir) {
    return ringDir(dir).entryList({"ring.recover.*"}, QDir::Files);
}

} // namespace

class RecorderTests : public ChitraTestBase {
    Q_OBJECT

    QTemporaryDir m_runtime;
    const QByteArray m_oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    const bool m_hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");

private slots:
    // The rings go in a runtime directory of the tests' own, removed with it.
    void init() {
        QVERIFY(m_runtime.isValid());
        qputenv("XDG_RUNTIME_DIR", m_runtime.path().toUtf8());
    }

    void cleanupTestCase() {
        if (m_hadRuntime)
            qputenv("XDG_RUNTIME_DIR", m_oldRuntime);
        else
            qunsetenv("XDG_RUNTIME_DIR");
    }

    void cleanup() {
        rec::holdWriterForTest(false);
        rec::skipRecoveryForTest(false);
        rec::finish(); // a failed test mustn't leave a recording running for the next
    }

    // Off by default: nothing starts, nothing is written, and the hooks record nothing.
    void offRecordsNothing() {
        EnvGuard record("CHITRA_RECORD"), recordDir("CHITRA_RECORD_DIR");
        qunsetenv("CHITRA_RECORD");
        QTemporaryDir dir;
        const QString recDir = QDir(dir.path()).filePath("recording");
        qputenv("CHITRA_RECORD_DIR", recDir.toUtf8());
        chitra::Backend backend(backendOptions(dir));
        QVERIFY(!backend.recordSetting());
        QVERIFY(!rec::startIfWanted(backend));
        QVERIFY(!rec::on());
        QVERIFY(!backend.recording());
        QCOMPARE(rec::intern(u"anything"), 0u);
        rec::mark();
        rec::notice("ignored");
        rec::flushSoon("test");
        backend.markRecording();
        QCOMPARE(backend.noticeMessage(), QString());
        rec::finish();
        QVERIFY(!QFileInfo::exists(recDir));
    }

    // diagnostics.record = true starts it with the next Backend (and CHITRA_RECORD=1 too).
    void settingStartsIt() {
        EnvGuard record("CHITRA_RECORD"), recordDir("CHITRA_RECORD_DIR");
        qunsetenv("CHITRA_RECORD");
        QTemporaryDir dir;
        const QString recDir = QDir(dir.path()).filePath("recording");
        qputenv("CHITRA_RECORD_DIR", recDir.toUtf8());
        const auto opts = backendOptions(dir);
        QVERIFY(writeConfig(opts, "[diagnostics]\nrecord = true\n"));
        {
            chitra::Backend backend(opts);
            QVERIFY(backend.recordSetting());
            QVERIFY(rec::startIfWanted(backend));
            QVERIFY(rec::on());
            QVERIFY(backend.recording());
            QVERIFY(!rec::startIfWanted(backend)); // one at a time
            backend.markRecording();
            QCOMPARE(backend.noticeMessage(), QString("Marked. What just happened is kept for review."));
            rec::finish();
            QVERIFY(!rec::on());
        }
        const auto lines = recordedLines(recDir);
        QVERIFY(lines.size() >= 3);
        QCOMPARE(lines.first().value("ev").toString(), QString("session"));
        QCOMPARE(lines.first().value("version").toString(), QString(CHITRA_VERSION));
        QCOMPARE(lines.first().value("ring").toString(), QString("file"));
        QCOMPARE(lines.first().value("crash_recovery").toBool(), false);
        QVERIFY(lines.first().value("process_start_ms").toDouble() <= 0);
        QVERIFY(lines.first().value("cpus").toInt() > 0);
        QCOMPARE(withEv(lines, "mark").size(), 1);
        QCOMPARE(withEv(lines, "notice").size(), 0); // the probe isn't installed: no window
        QCOMPARE(lines.last().value("ev").toString(), QString("quit"));

        // The environment wins over config.toml. The commands read the same (they have no Backend).
        QVERIFY(rec::configured(opts.configPath));
        qputenv("CHITRA_RECORD", "0");
        chitra::Backend off(opts);
        QVERIFY(!off.recordSetting());
        QVERIFY(!rec::configured(opts.configPath));
    }

    // `chitra index-after-close`: its start, and its end with why and how long, from when it began.
    void indexRunIsRecorded() {
        QTemporaryDir dir;
        const QString recDir = QDir(dir.path()).filePath("rec");
        QVERIFY(rec::start(recDir, QJsonObject{{"proc", "index"}, {"version", "9.9"}}));
        const int64_t began = rec::now() - int64_t(90) * 60 * 1000000000; // longer than us() holds
        rec::indexRun(0, nullptr);
        rec::indexRun(began, "asked_to_stop");
        rec::stop();
        const auto lines = recordedLines(recDir);
        QCOMPARE(lines.first().value("proc").toString(), QString("index"));
        const auto runs = withEv(lines, "index");
        QCOMPARE(runs.size(), 2);
        QCOMPARE(runs[0].value("state").toString(), QString("start"));
        QVERIFY(!runs[0].contains("why"));
        QCOMPARE(runs[1].value("state").toString(), QString("end"));
        QCOMPARE(runs[1].value("why").toString(), QString("asked_to_stop"));
        QVERIFY(runs[1].value("ms").toDouble() >= 90 * 60 * 1000);
        QVERIFY(runs[1].value("t").toDouble() < 0); // when it began: before this session's start
    }

    // A click's t is its release and it carries the press's own latency: the longer of the
    // two is its frame_ms. A press without a release takes no later frame.
    void clickKeepsTheLongerHalf() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        const int64_t t0 = rec::now() + 5000000000; // ahead, so none expires before its frame
        const auto ms = [t0](int64_t n) { return t0 + n * 1000000; };
        const auto click = [](int64_t at, uint32_t pressMicros, bool released = true) {
            rec::input(rec::InputKind::Click, 0, 0, 0, false, at, pressMicros, released);
        };
        click(ms(0), 0); // nothing drawn on press
        rec::inputFrame(ms(12));
        click(ms(100), 30000); // nothing drawn on release
        click(ms(2000), 5000); // the release's work is the longer
        rec::inputFrame(ms(2040));
        click(ms(3000), 0); // neither
        click(ms(5000), 0, false); // no release: the next input's frame isn't its own
        click(ms(5100), 7000, false);
        rec::inputFrame(ms(5500));
        rec::stop();
        QList<QJsonValue> took;
        for (const QJsonObject &o : withEv(recordedLines(dir.path()), "input"))
            took << o.value("frame_ms");
        // In the order written: a press without a release at once, the click at 3000 after them.
        QCOMPARE(took.size(), 6);
        QCOMPARE(took.at(0).toDouble(), 12.0);
        QCOMPARE(took.at(1).toDouble(), 30.0);
        QCOMPARE(took.at(2).toDouble(), 40.0);
        QVERIFY(took.at(3).isNull()); // unreleased, drew nothing
        QCOMPARE(took.at(4).toDouble(), 7.0);
        QVERIFY(took.at(5).isNull()); // released, neither half drew
    }

    // A press goes into the ring as it happens, for a crash's sake; its click replaces it, and
    // no frame drawn during the hold resolves it.
    void aPressWaitsForItsClick() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        const int64_t t0 = rec::now() + 5000000000;
        const auto ms = [t0](int64_t n) { return t0 + n * 1000000; };
        rec::inputPress(rec::InputKind::Click, rec::intern(u"sidebar/navRecent"), ms(0));
        rec::inputFrame(ms(5)); // drawn during the hold
        rec::input(rec::InputKind::Click, rec::intern(u"sidebar/navRecent"), 0, 0, false, ms(300), 5000, true,
                   300000);
        rec::inputFrame(ms(310));
        rec::stop();
        const auto inputs = withEv(recordedLines(dir.path()), "input");
        QCOMPARE(inputs.size(), 1);
        QCOMPARE(inputs.first().value("frame_ms").toDouble(), 10.0);
    }

    // A crash before the release still shows the press that came before it.
    void aPressBeforeACrashIsRecovered() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        const int64_t t0 = rec::now() + 5000000000;
        rec::inputPress(rec::InputKind::Click, rec::intern(u"grid/photoTile"), t0);
        rec::flushSoon("test");
        QTRY_COMPARE(withEv(recordedLines(dir.path()), "mem").size(), 1);
        QCOMPARE(withEv(recordedLines(dir.path()), "input").size(), 0); // still waiting
        rec::abandonForTest();
        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        const auto inputs = withEv(recordedLines(dir.path()), "input");
        QCOMPARE(inputs.size(), 1);
        QCOMPARE(inputs.first().value("target").toString(), QString("grid/photoTile"));
        QVERIFY(inputs.first().value("frame_ms").isNull());
    }

    // Each kind of event comes out as its line, with its fields.
    void writesTypedEvents() {
        QTemporaryDir dir;
        const QString recDir = QDir(dir.path()).filePath("rec");
        QVERIFY(QDir().mkpath(recDir));
        // Files from more than 90 days ago go at start; newer ones stay.
        QVERIFY(writeText(QDir(recDir).filePath("2001-01-01.jsonl"), "{}\n"));
        const QString recent = QDate::currentDate().addDays(-3).toString("yyyy-MM-dd") + ".jsonl";
        QVERIFY(writeText(QDir(recDir).filePath(recent), "{\"ev\":\"old\"}\n"));

        QVERIFY(rec::start(recDir, QJsonObject{{"version", "9.9"}, {"exe", "/nowhere/chitra"}}));
        QVERIFY(rec::on());
        QVERIFY(!rec::start(recDir, {}));
        const int64_t t0 = rec::now();
        const uint32_t target = rec::intern(u"sidebar/navAll");
        rec::milestone(rec::Milestone::QmlLoaded, t0);
        rec::input(rec::InputKind::Click, target, 0, 0, false, t0);
        rec::input(rec::InputKind::Key, rec::intern(u"gridArea"), rec::intern(u"!"), rec::intern(u"!"), true, t0 + 1000000);
        rec::inputFrame(t0 + 12500000); // 12.5 ms after the click
        rec::input(rec::InputKind::Wheel, target, 0, 0, false, t0 + 20000000); // no frame follows
        rec::frames(t0, 30, 500000000, 2, 40000000, 144000);
        rec::busy(t0, 9500000);
        rec::view(rec::intern(u"album"), rec::intern(u"album-1"), true, 7, rec::intern(u"beach"));
        rec::image(rec::ImageTier::Display, rec::ImageFrom::Download, rec::intern(u"icloud|a1"), rec::now() - 40000000,
                   3000000, 2560, 1707, true);
        rec::notice("Synced \"just now\"\n");
        rec::error("Couldn’t sync.");
        rec::log("[12:00:00] sync started");
        rec::log("[12:00:07] sync started"); // the same text, apart from the time stamp
        rec::image(rec::ImageTier::Thumb, rec::ImageFrom::Disk, rec::intern(u"icloud|a2"), rec::now(), 1000000, 0, 0,
                   false, true);
        rec::qtMessage(QtWarningMsg, "qt.qml", "Main.qml:1: oops");
        rec::sync("downloading");
        rec::shelf("close", "outside");
        rec::shelf("pick", "person");
        rec::shelf("open", {});
        rec::focus(rec::Focus::Inactive);
        rec::mark();
        rec::stop();
        QVERIFY(!rec::on());

        QVERIFY(!QFileInfo::exists(QDir(recDir).filePath("2001-01-01.jsonl")));
        QVERIFY(QFileInfo::exists(QDir(recDir).filePath(recent)));
        QList<QJsonObject> lines = recordedLines(recDir);
        lines.removeIf([](const QJsonObject &o) { return o.value("ev").toString() == "old"; });
        QCOMPARE(lines.first().value("ev").toString(), QString("session"));
        QCOMPARE(lines.first().value("version").toString(), QString("9.9"));
        QCOMPARE(lines.first().value("installed").toBool(), false);
        const QString session = lines.first().value("s").toString();
        QCOMPARE(session.size(), 8);
        for (const QJsonObject &o : lines) {
            QCOMPARE(o.value("s").toString(), session);
            QVERIFY2(o.value("t").isDouble(), qPrintable(o.value("ev").toString()));
        }
        QCOMPARE(lines.last().value("ev").toString(), QString("quit"));

        QCOMPARE(withEv(lines, "milestone").value(0).value("name").toString(), QString("qml_loaded"));
        const auto inputs = withEv(lines, "input");
        QCOMPARE(inputs.size(), 3);
        QJsonObject click, key, wheel;
        for (const QJsonObject &o : inputs)
            (o.value("kind").toString() == "click" ? click : o.value("kind").toString() == "key" ? key : wheel) = o;
        QCOMPARE(click.value("target").toString(), QString("sidebar/navAll"));
        QCOMPARE(click.value("frame_ms").toDouble(), 12.5);
        QVERIFY(!click.contains("key"));
        QCOMPARE(key.value("target").toString(), QString("gridArea"));
        QCOMPARE(key.value("key").toString(), QString("!"));
        QCOMPARE(key.value("text").toString(), QString("!"));
        QCOMPARE(key.value("repeat").toBool(), true);
        QCOMPARE(key.value("frame_ms").toDouble(), 11.5);
        QCOMPARE(wheel.value("kind").toString(), QString("wheel"));
        QVERIFY(wheel.value("frame_ms").isNull());
        QCOMPARE(wheel.value("t").toDouble() - click.value("t").toDouble(), 20.0);

        const QJsonObject frames = withEv(lines, "frames").value(0);
        QCOMPARE(frames.value("n").toInt(), 30);
        QCOMPARE(frames.value("ms").toDouble(), 500.0);
        QCOMPARE(frames.value("late").toInt(), 2);
        QCOMPARE(frames.value("worst_ms").toDouble(), 40.0);
        QCOMPARE(frames.value("hz").toDouble(), 144.0);
        QCOMPARE(withEv(lines, "busy").value(0).value("ms").toDouble(), 9.5);
        const QJsonObject view = withEv(lines, "view").value(0);
        QCOMPARE(view.value("view").toString(), QString("album"));
        QCOMPARE(view.value("album").toString(), QString("album-1"));
        QCOMPARE(view.value("viewer").toBool(), true);
        QCOMPARE(view.value("index").toInt(), 7);
        QCOMPARE(view.value("search").toString(), QString("beach"));
        const QJsonObject image = withEv(lines, "image").value(0);
        QCOMPARE(image.value("tier").toString(), QString("display"));
        QCOMPARE(image.value("from").toString(), QString("download"));
        QCOMPARE(image.value("asset").toString(), QString("icloud|a1"));
        QVERIFY(image.value("ms").toDouble() >= 40);
        QCOMPARE(image.value("decode_ms").toDouble(), 3.0);
        QCOMPARE(image.value("w").toInt(), 2560);
        QCOMPARE(image.value("h").toInt(), 1707);
        QCOMPARE(image.value("ok").toBool(), true);
        const QJsonObject notice = withEv(lines, "notice").value(0);
        QCOMPARE(notice.value("text").toString(), QString("Synced \"just now\"\n")); // escaped, and back
        QCOMPARE(notice.value("len").toInt(), 18);
        QCOMPARE(withEv(lines, "error").value(0).value("text").toString(), QString("Couldn’t sync."));
        const auto logs = withEv(lines, "log");
        QCOMPARE(logs.size(), 2);
        QCOMPARE(logs.at(0).value("text").toString(), QString("sync started"));
        QCOMPARE(logs.at(1).value("text").toString(), QString("sync started"));
        const QJsonObject placeholder = withEv(lines, "image").value(1);
        QCOMPARE(placeholder.value("asset").toString(), QString("icloud|a2"));
        QCOMPARE(placeholder.value("ok").toBool(), false);
        QCOMPARE(placeholder.value("placeholder").toBool(), true);
        QVERIFY(!image.contains("placeholder"));
        const QJsonObject qt = withEv(lines, "qt").value(0);
        QCOMPARE(qt.value("level").toString(), QString("warning"));
        QCOMPARE(qt.value("category").toString(), QString("qt.qml"));
        QCOMPARE(qt.value("text").toString(), QString("Main.qml:1: oops"));
        QCOMPARE(withEv(lines, "sync").value(0).value("phase").toString(), QString("downloading"));
        const auto shelf = withEv(lines, "shelf");
        QCOMPARE(shelf.size(), 3);
        QCOMPARE(shelf.value(0).value("reason").toString(), QString("outside"));
        QCOMPARE(shelf.value(1).value("kind").toString(), QString("person"));
        QCOMPARE(shelf.value(2).value("action").toString(), QString("open"));
        QVERIFY(!shelf.value(2).contains("reason") && !shelf.value(2).contains("kind"));
        QCOMPARE(withEv(lines, "focus").value(0).value("state").toString(), QString("inactive"));
        QCOMPARE(withEv(lines, "mark").size(), 1);
        const QJsonObject mem = withEv(lines, "mem").value(0);
        QVERIFY(mem.value("rss_mb").toDouble() > 0);
        QVERIFY(mem.value("hwm_mb").toDouble() >= mem.value("rss_mb").toDouble());
        QVERIFY(mem.value("user_s").isDouble());
        QCOMPARE(mem.value("reason").toString(), QString("quit"));
        QVERIFY(withEv(lines, "ended").isEmpty());
        QVERIFY(withEv(lines, "dropped").isEmpty());
    }

    // Interning gives one id per text, 0 for none.
    void internDedups() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        const uint32_t a = rec::intern(u"photoTile");
        QVERIFY(a > 0);
        QCOMPARE(rec::intern(u"photoTile"), a);
        QVERIFY(rec::intern(u"photoTile2") != a);
        QCOMPARE(rec::intern(u""), 0u);
        rec::stop();
    }

    // #715: quick thumbnails and previews are counted by how long they took, without an event each.
    void quickLoadsAreCounted() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        const auto ago = [](int ms) { return rec::now() - ms * 1000000LL; };
        for (int i = 0; i < 1000; ++i)
            rec::load(rec::ImageTier::Thumb, rec::ImageFrom::Disk, ago(18));
        rec::load(rec::ImageTier::Thumb, rec::ImageFrom::Disk, ago(600000));
        rec::load(rec::ImageTier::Preview, rec::ImageFrom::Memory, ago(0));
        rec::load(rec::ImageTier::Display, rec::ImageFrom::Disk, ago(18)); // has its own event
        const uint64_t flushes = rec::flushesForTest();
        rec::flushSoon("test");
        QTRY_VERIFY(rec::flushesForTest() > flushes);
        rec::load(rec::ImageTier::Thumb, rec::ImageFrom::Disk, ago(100));
        rec::stop();
        QStringList got;
        for (const QJsonObject &o : withEv(recordedLines(dir.path()), "loads"))
            got << o.value("tier").toString() + ' ' + o.value("from").toString() + ' '
                       + QJsonDocument(o.value("ms").toObject()).toJson(QJsonDocument::Compact);
        // Since the last line, and not in all.
        QCOMPARE(got, QStringList({R"(thumb disk {"1024-2048":1,"16-24":1000})", R"(preview memory {"0-1":1})",
                                   R"(thumb disk {"96-128":1})"}));
        QCOMPARE(withEv(recordedLines(dir.path()), "image").size(), 0);
    }

    // A writer that falls behind loses the oldest events and says how many.
    void overflowCountsDropped() {
        QTemporaryDir dir;
        rec::holdWriterForTest(true);
        QVERIFY(rec::start(dir.path(), {}));
        const uint32_t capacity = rec::capacityForTest();
        const int64_t t0 = rec::now();
        for (uint32_t i = 0; i < capacity + 100; ++i)
            rec::busy(t0 + i, 9000000 + i * 1000);
        rec::stop();
        const auto lines = recordedLines(dir.path());
        const auto dropped = withEv(lines, "dropped");
        QCOMPARE(dropped.size(), 1);
        QCOMPARE(dropped.first().value("n").toInt(), 100);
        const auto busy = withEv(lines, "busy");
        QCOMPARE(busy.size(), int(capacity));
        // The newest are kept: the first left is the 101st recorded.
        QCOMPARE(busy.first().value("ms").toDouble(), 9.1);
    }

    // A session that didn't stop: the next start writes out what it recorded and never wrote,
    // once, with its own session and strings, then says it ended without quitting.
    void crashRecovery() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("Written before the crash");
        rec::flushSoon("test");
        QTRY_COMPARE(withEv(recordedLines(dir.path()), "notice").size(), 1);
        // An input still waiting for its frame when the ring was written out (stamped ahead, so
        // a slow writer can't take it for one that never got a frame).
        const int64_t t0 = rec::now() + 5000000000;
        rec::input(rec::InputKind::Click, rec::intern(u"grid/photoTile"), 0, 0, false, t0);
        rec::flushSoon("test");
        QTRY_COMPARE(withEv(recordedLines(dir.path()), "mem").size(), 2);
        rec::inputFrame(t0 + 30000000);
        rec::error("Lost in the crash");
        const QString first = recordedLines(dir.path()).first().value("s").toString();
        rec::abandonForTest();
        QVERIFY(!rec::on());
        QCOMPARE(withEv(recordedLines(dir.path()), "error").size(), 0);

        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("After");
        rec::stop();
        const auto lines = recordedLines(dir.path());
        const auto sessions = withEv(lines, "session");
        QCOMPARE(sessions.size(), 2);
        QCOMPARE(sessions.at(0).value("crash_recovery").toBool(), false);
        QCOMPARE(sessions.at(1).value("crash_recovery").toBool(), true);
        const QString second = sessions.at(1).value("s").toString();
        QVERIFY(first != second);

        const auto notices = withEv(lines, "notice");
        QCOMPARE(notices.size(), 2);
        QCOMPARE(notices.at(0).value("text").toString(), QString("Written before the crash"));
        QCOMPARE(notices.at(1).value("s").toString(), second);
        const auto errors = withEv(lines, "error");
        QCOMPARE(errors.size(), 1);
        QCOMPARE(errors.first().value("text").toString(), QString("Lost in the crash"));
        QCOMPARE(errors.first().value("s").toString(), first);
        const auto inputs = withEv(lines, "input");
        QCOMPARE(inputs.size(), 1);
        QCOMPARE(inputs.first().value("target").toString(), QString("grid/photoTile"));
        QCOMPARE(inputs.first().value("frame_ms").toDouble(), 30.0);
        QCOMPARE(inputs.first().value("s").toString(), first);
        const auto ended = withEv(lines, "ended");
        QCOMPARE(ended.size(), 1);
        QCOMPARE(ended.first().value("s").toString(), first);
        QCOMPARE(ended.first().value("clean").toBool(), false);
        // In order: what the first session left, its end, then the new session.
        QVERIFY(lines.indexOf(ended.first()) < lines.indexOf(sessions.at(1)));
        QCOMPARE(withEv(lines, "quit").size(), 1);

        // A clean stop leaves nothing to recover.
        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        const auto after = recordedLines(dir.path());
        QCOMPARE(withEv(after, "ended").size(), 1);
        QCOMPARE(withEv(after, "session").last().value("crash_recovery").toBool(), false);
        QVERIFY(recoverFiles(dir.path()).isEmpty());
    }

    // A crash while the last one is still being written out loses neither: the first moved
    // aside as ring.recover.*, which the next start writes out too, then deletes.
    void recoveryOutlivesASecondCrash() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("First session");
        rec::abandonForTest();
        rec::skipRecoveryForTest(true); // the second crashes before writing the first out
        QVERIFY(rec::start(dir.path(), {}));
        QCOMPARE(recoverFiles(dir.path()).size(), 1);
        rec::notice("Second session");
        rec::abandonForTest();
        rec::skipRecoveryForTest(false);
        QCOMPARE(withEv(recordedLines(dir.path()), "notice").size(), 0);

        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        const auto lines = recordedLines(dir.path());
        QStringList notices;
        for (const QJsonObject &o : withEv(lines, "notice"))
            notices << o.value("text").toString();
        notices.sort();
        QCOMPARE(notices, QStringList({"First session", "Second session"}));
        QCOMPARE(withEv(lines, "ended").size(), 2);
        QCOMPARE(withEv(lines, "session").size(), 3); // the second's own, and the first's from its ring
        QVERIFY(recoverFiles(dir.path()).isEmpty());
        QCOMPARE(ringDir(dir.path()).entryList({"ring*"}, QDir::Files), QStringList()); // written out in full
    }

    // A session that crashed before it wrote anything still gets its session line.
    void sessionLineSurvivesAnEarlyCrash() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(todayFile(dir.path()))); // a directory where the file goes: no write works
        QVERIFY(rec::start(dir.path(), {{"version", "early"}}));
        rec::notice("Before anything was written");
        rec::abandonForTest();
        QVERIFY(QDir(todayFile(dir.path())).removeRecursively());

        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        const auto lines = recordedLines(dir.path());
        const auto sessions = withEv(lines, "session");
        QCOMPARE(sessions.size(), 2);
        QCOMPARE(sessions.at(0).value("version").toString(), QString("early"));
        const QString first = sessions.at(0).value("s").toString();
        QCOMPARE(withEv(lines, "notice").value(0).value("s").toString(), first);
        QCOMPARE(withEv(lines, "ended").value(0).value("s").toString(), first);
        QVERIFY(lines.indexOf(sessions.at(0)) < lines.indexOf(withEv(lines, "notice").value(0)));
    }

    // A write that fails loses nothing: the lines wait for the next write, and the ring isn't
    // marked written, so a crash before then recovers them.
    void failedWritesAreKept() {
        QTemporaryDir dir;
        const auto flushed = [] {
            const uint64_t n = rec::flushesForTest();
            rec::flushSoon("test");
            QTRY_VERIFY(rec::flushesForTest() > n);
        };
        QVERIFY(QDir().mkpath(todayFile(dir.path())));
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("While the disk refused");
        flushed();
        QVERIFY(QDir(todayFile(dir.path())).removeRecursively());
        rec::notice("Once it took them");
        flushed();
        auto lines = recordedLines(dir.path());
        QCOMPARE(lines.value(0).value("ev").toString(), QString("session"));
        QCOMPARE(withEv(lines, "notice").size(), 2);
        QCOMPARE(withEv(lines, "notice").value(0).value("text").toString(), QString("While the disk refused"));
        QCOMPARE(withEv(lines, "mem").size(), 2);

        // Refused again, then a crash: the next start writes them out from the ring.
        QVERIFY(QFile::rename(todayFile(dir.path()), todayFile(dir.path()) + ".kept"));
        QVERIFY(QDir().mkpath(todayFile(dir.path())));
        rec::notice("Then the crash");
        flushed();
        rec::abandonForTest();
        QVERIFY(QDir(todayFile(dir.path())).removeRecursively());
        QVERIFY(QFile::rename(todayFile(dir.path()) + ".kept", todayFile(dir.path())));
        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        lines = recordedLines(dir.path());
        QStringList notices;
        for (const QJsonObject &o : withEv(lines, "notice"))
            notices << o.value("text").toString();
        QCOMPARE(notices, QStringList({"While the disk refused", "Once it took them", "Then the crash"}));
        QCOMPARE(withEv(lines, "ended").size(), 1);
    }

    // The ring's whole file is allocated at start, so a disk that fills later can't fault it.
    void ringIsAllocated() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(ringDir(dir.path()).filePath("ring")).constData(), &st), 0);
        QVERIFY(st.st_size > 0);
        QVERIFY2(qint64(st.st_blocks) * 512 >= qint64(st.st_size), qPrintable(QString::number(st.st_blocks)));
        rec::stop();
    }

    // The ring is on tmpfs, in the runtime directory, not beside the lines on the disk: one
    // for each recording directory, the same at every start, gone once written out in full.
    void ringIsInTheRuntimeDirectory() {
        QTemporaryDir dir, other;
        const QString ring = rec::ringDirectory(dir.path());
        QVERIFY2(ring.startsWith(m_runtime.path() + "/chitra/recording-"), qPrintable(ring));
        QCOMPARE(rec::ringDirectory(dir.path() + "/"), ring);
        QVERIFY(rec::ringDirectory(other.path()) != ring);
        QVERIFY(rec::start(dir.path(), {}));
        QVERIFY(QFile::exists(ring + "/ring"));
        QVERIFY(QFile::exists(ring + "/lock"));
        rec::mark();
        rec::stop();
        QCOMPARE(QDir(dir.path()).entryList(QDir::Files), QStringList({todayFile(dir.path()).section('/', -1)}));
        QVERIFY(!QFile::exists(ring + "/ring"));
        const auto lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "session").value(0).value("ring").toString(), QString("file"));
        QCOMPARE(withEv(lines, "mark").size(), 1);
    }

    // Without a runtime directory (unset, or not a path from the root) the ring is memory.
    void noRuntimeDirectoryRecordsInMemory() {
        for (const QByteArray &runtime : {QByteArray(), QByteArray("relative/run")}) {
            QTemporaryDir dir;
            if (runtime.isNull())
                qunsetenv("XDG_RUNTIME_DIR");
            else
                qputenv("XDG_RUNTIME_DIR", runtime);
            QVERIFY(rec::ringDirectory(dir.path()).isEmpty());
            QVERIFY(rec::start(dir.path(), {}));
            rec::mark();
            rec::stop();
            const auto lines = recordedLines(dir.path());
            QCOMPARE(withEv(lines, "session").value(0).value("ring").toString(), QString("memory"));
            QCOMPARE(withEv(lines, "mark").size(), 1);
        }
        QVERIFY(!QDir("relative").exists());
    }

    // No room for the ring: it lives in memory instead, and the rest works.
    void noRoomRecordsInMemory() {
        QTemporaryDir dir;
        rlimit before{};
        QCOMPARE(::getrlimit(RLIMIT_FSIZE, &before), 0);
        const auto oldSignal = std::signal(SIGXFSZ, SIG_IGN);
        const auto restore = qScopeGuard([&] {
            ::setrlimit(RLIMIT_FSIZE, &before);
            std::signal(SIGXFSZ, oldSignal);
        });
        rlimit small = before;
        small.rlim_cur = 1 << 20; // files no bigger than 1 MiB: the ring doesn't fit
        QCOMPARE(::setrlimit(RLIMIT_FSIZE, &small), 0);
        QVERIFY(rec::start(dir.path(), {}));
        rec::mark();
        rec::stop();
        ::setrlimit(RLIMIT_FSIZE, &before);
        const auto lines = recordedLines(dir.path());
        QCOMPARE(lines.value(0).value("ring").toString(), QString("memory"));
        QCOMPARE(withEv(lines, "mark").size(), 1);
        QCOMPARE(ringDir(dir.path()).entryList({"ring.*"}, QDir::Files), QStringList()); // nothing half made
    }

    // A long session keeps every text right: the strings move to the other half of their
    // space as one fills, rather than running out.
    void textsOutlastTheirSpace() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        const QString pad(900, u'x');
        // About 1.6 MB of distinct text, more than all the space; a half fills in 3 rounds.
        constexpr int rounds = 12, perRound = 150;
        for (int r = 0; r < rounds; ++r) {
            for (int i = 0; i < perRound; ++i)
                rec::notice(QStringLiteral("%1 %2 ").arg(r).arg(i) + pad);
            const uint64_t n = rec::flushesForTest();
            rec::flushSoon("test");
            QTRY_VERIFY(rec::flushesForTest() > n);
        }
        rec::stop();
        const auto lines = recordedLines(dir.path());
        QVERIFY(withEv(lines, "strings_full").isEmpty());
        const auto notices = withEv(lines, "notice");
        QCOMPARE(notices.size(), rounds * perRound);
        for (int k = 0; k < notices.size(); ++k) {
            const QString want = QStringLiteral("%1 %2 ").arg(k / perRound).arg(k % perRound) + pad;
            QCOMPARE(notices.at(k).value("text").toString(), want);
        }
    }

    // Texts that find no room say so, once.
    void fullStringsSaySoOnce() {
        QTemporaryDir dir;
        rec::holdWriterForTest(true); // nothing wakes the writer to move the texts on
        QVERIFY(rec::start(dir.path(), {}));
        const QString pad(1900, u'y');
        for (int i = 0; i < 400; ++i) // 800 KB with no write-out between: past a half
            rec::notice(QString::number(i) + pad);
        rec::stop();
        const auto lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "strings_full").size(), 1);
        QCOMPARE(withEv(lines, "notice").last().value("text").toString(), QString("(full)"));
        QCOMPARE(withEv(lines, "notice").first().value("text").toString(), QString("0") + pad);
    }

    // Producers on several threads while the writer reads: every event comes out whole, or
    // is counted as dropped. (A torn read would mix two events' fields.)
    void eventsStayWholeWhileWritten() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        constexpr int threads = 4, each = 20000;
        const int64_t t0 = rec::now();
        std::vector<std::thread> producers;
        for (int i = 0; i < threads; ++i) {
            producers.emplace_back([i, t0] {
                for (int k = 0; k < each; ++k) {
                    const int64_t code = int64_t(i) * 100000 + k;
                    rec::busy(t0 + code * 1000000, (code + 1) * 1000);
                }
            });
        }
        for (std::thread &p : producers)
            p.join();
        rec::stop();
        const auto lines = recordedLines(dir.path());
        qint64 seen = 0;
        double offset = -1;
        for (const QJsonObject &o : withEv(lines, "busy")) {
            const qint64 code = qRound64(o.value("ms").toDouble() * 1000) - 1;
            const double t = o.value("t").toDouble() - double(code);
            if (offset < 0)
                offset = t;
            QVERIFY2(std::abs(t - offset) < 0.01, qPrintable(QJsonDocument(o).toJson(QJsonDocument::Compact)));
            ++seen;
        }
        for (const QJsonObject &o : withEv(lines, "dropped"))
            seen += o.value("n").toInteger();
        QCOMPARE(seen, qint64(threads) * each);
    }

    // A producer that finds its slot taken never waits and never writes into another event: lapped
    // before it took the slot, it drops its event and the newer one stays whole; finding an earlier
    // producer still writing there, it drops its own, and the writer goes on past it while recording,
    // also if it got there first, and whichever of two drops in that slot is noted last (#753).
    void aProducerInAnotherEventsSlotDropsItsOwn_data() {
        QTest::addColumn<int>("order");
        QTest::newRow("lapped before it took the slot") << int(Lapped);
        QTest::newRow("an earlier one still writing there") << int(EarlierWriting);
        QTest::newRow("the writer at the gap before its note") << int(WriterFirst);
        QTest::newRow("two laps, the older drop noted last") << int(TwoLaps);
    }
    void aProducerInAnotherEventsSlotDropsItsOwn() {
        QFETCH(int, order);
        // A guard against a hang, ten times a write-out of the whole ring under the sanitizer, on a starved
        // CPU; a failed QTRY waits twice as long again, within the test function timeout.
        static constexpr int kSlow = 60000;
        constexpr int64_t kHeldCode = 999999;
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        rec::holdWriterForTest(true); // only the test's wakes, and a noted drop's
        rec::setPutPauseHookForTest(holdAtGate);
        const int64_t t0 = rec::now();
        const int64_t cap = rec::capacityForTest();
        const auto busy = [t0](int64_t code) { rec::busy(t0 + code * 1000000, (code + 1) * 1000); };
        const auto written = [&dir] { return busyCodes(recordedLines(dir.path())); };
        // A noted drop wakes the writer itself, which may begin a write-out before the events behind the
        // gap: the second of two that the test asks for begins after them.
        const auto writeOut = [] {
            for (int round = 0; round < 2; ++round) {
                const uint64_t n = rec::flushesForTest();
                rec::flushSoon("test");
                QTRY_VERIFY_WITH_TIMEOUT(rec::flushesForTest() > n, kSlow);
            }
        };
        PutGate first, last; // the held event's put; the last put of the first lap, in its slot
        std::atomic<bool> lapped{false}, lappedAgain{false};
        std::thread held, lapping, lappingAgain;
        const auto cleanup = qScopeGuard([&] {
            first.released = last.released = true;
            if (held.joinable())
                held.join();
            for (std::thread *thread : {&lapping, &lappingAgain})
                if (thread->joinable())
                    thread->join();
            rec::setPutPauseHookForTest(nullptr);
            rec::holdWriterForTest(false);
            rec::stop();
        });
        held = std::thread([&] {
            t_gate = &first;
            t_gateAfterClaim = order != Lapped;
            busy(kHeldCode);
        });
        QTRY_VERIFY(first.held.load());
        // On a thread of its own, so that a put() that waits fails the test rather than hanging it.
        const bool holdLast = order == WriterFirst || order == TwoLaps;
        lapping = std::thread([&] {
            for (int64_t code = 1; code <= cap; ++code) {
                if (code == cap && holdLast)
                    t_gate = &last;
                busy(code);
            }
            lapped = true;
        });
        if (holdLast)
            QTRY_VERIFY_WITH_TIMEOUT(last.held.load(), kSlow);
        else
            QTRY_VERIFY_WITH_TIMEOUT(lapped.load(), kSlow);
        if (order == TwoLaps) {
            lappingAgain = std::thread([&] {
                for (int64_t code = cap + 1; code <= 2 * cap; ++code)
                    busy(code); // the last of these is dropped and noted first
                lappedAgain = true;
            });
            QTRY_VERIFY_WITH_TIMEOUT(lappedAgain.load(), kSlow);
            last.released = true;
            lapping.join(); // the first lap's drop, noted last
        }
        const int64_t after = (order == TwoLaps ? 2 * cap : cap) + 1;
        busy(after); // behind the gap
        if (order == Lapped) {
            first.released = true; // it gives up its event, and the newer one in its slot stays
            held.join();
        }
        writeOut();
        if (order == WriterFirst) {
            QVERIFY(!written().codes.contains(after)); // stopped at the gap, not noted yet
            const uint64_t n = rec::flushesForTest();
            last.released = true; // noted now: the writer is woken and goes on
            QTRY_VERIFY_WITH_TIMEOUT(rec::flushesForTest() > n, kSlow);
        }
        BusyCodes got = written(); // the earlier producer may still be writing
        QVERIFY2(got.torn.isEmpty(), qPrintable(got.torn));
        QVERIFY(got.codes.contains(after));
        QCOMPARE(got.codes.contains(cap), order == Lapped); // the newer event, or dropped for the earlier one

        first.released = last.released = true;
        if (held.joinable())
            held.join();
        if (lapping.joinable())
            lapping.join();
        rec::stop();
        got = written();
        QVERIFY2(got.torn.isEmpty(), qPrintable(got.torn));
        QVERIFY(!got.codes.contains(kHeldCode)); // lapped: its slot was let go of meanwhile
        QCOMPARE(got.codes.size() + got.dropped, after + 1);
    }

    // What the app's start says, loading its QML included, is recorded: the message handler
    // goes in with the recording, and comes out with it.
    void startHearsQtMessages() {
        EnvGuard record("CHITRA_RECORD"), recordDir("CHITRA_RECORD_DIR");
        QTemporaryDir dir;
        const QString recDir = QDir(dir.path()).filePath("recording");
        qputenv("CHITRA_RECORD", "1");
        qputenv("CHITRA_RECORD_DIR", recDir.toUtf8());
        chitra::Backend backend(backendOptions(dir));
        QVERIFY(rec::startIfWanted(backend));
        qWarning("Main.qml:7: a synthetic load warning");
        rec::finish();
        qWarning("after the recording");
        const auto qt = withEv(recordedLines(recDir), "qt");
        QCOMPARE(qt.size(), 1);
        QCOMPARE(qt.first().value("text").toString(), QString("Main.qml:7: a synthetic load warning"));
    }

    // A mark doesn't push away an error the user hasn't read yet.
    void markKeepsAnError() {
        EnvGuard record("CHITRA_RECORD"), recordDir("CHITRA_RECORD_DIR");
        QTemporaryDir dir;
        const QString recDir = QDir(dir.path()).filePath("recording");
        qputenv("CHITRA_RECORD", "1");
        qputenv("CHITRA_RECORD_DIR", recDir.toUtf8());
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("m", QDate(2025, 3, 16), 1, 15)));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QVERIFY(rec::startIfWanted(backend));
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 15);
        backend.selectAll();
        backend.beginDragOut(10); // offline: an error
        QTRY_VERIFY(!backend.errorMessage().isEmpty());
        const QString error = backend.errorMessage();
        backend.markRecording();
        QCOMPARE(backend.errorMessage(), error);
        QCOMPARE(backend.noticeMessage(), QString());
        rec::finish();
        QCOMPARE(withEv(recordedLines(recDir), "mark").size(), 1);
    }

    // A file that couldn't be decoded is shown as a stand-in, and recorded as one: not ok.
    void placeholderImagesAreRecorded() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(write(dir.filePath("broken.png"), "not an image"));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
        }
        QVERIFY(execSql(dbPath, ("INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
                                 "INSERT INTO upload_queue (upload_id, path, state, created_ms) VALUES"
                                 " (2, '" + dir.filePath("broken.png") + "', 'queued', 1),"
                                 " (3, '" + dir.filePath("clip.mov") + "', 'queued', 1);"
                                 "INSERT INTO masters (source_id, master_id, filename, item_type) VALUES"
                                 " ('upload', 'u2', 'broken.png', 'image'), ('upload', 'u3', 'clip.mov', 'video');"
                                 "INSERT INTO assets (source_id, asset_id, master_id, local_day) VALUES"
                                 " ('upload', 'u2', 'u2', 20250912), ('upload', 'u3', 'u3', 20250912);").toUtf8()));
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        std::unique_ptr<chitra::ThumbImageProvider> provider(backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        const QString recDir = dir.filePath("recording");
        QVERIFY(rec::start(recDir, {}));
        for (const char *id : {"upload%7Cu2", "icloud%7Cnever-synced", "upload%7Cu3"}) {
            auto thumb = requestImage(provider.get(), QStringLiteral("thumb/%1?r=0").arg(id), QSize(64, 64));
            const std::unique_ptr<QQuickTextureFactory> tile(thumb->textureFactory());
            QVERIFY2(tile, id); // the grid still gets its stand-in
        }
        rec::stop();
        QMap<QString, QJsonObject> images;
        for (const QJsonObject &o : withEv(recordedLines(recDir), "image"))
            images.insert(o.value("asset").toString(), o);
        for (const char *asset : {"upload|u2", "icloud|never-synced"}) {
            QVERIFY2(images.contains(asset), asset);
            QCOMPARE(images.value(asset).value("ok").toBool(), false);
            QCOMPARE(images.value(asset).value("placeholder").toBool(), true);
            QCOMPARE(images.value(asset).value("tier").toString(), QString("thumb"));
        }
        // A video waiting to upload has no still to show: its stand-in is expected, and counted as a quick load.
        QVERIFY(!images.value("upload|u3").value("placeholder").toBool());
        const QList<QJsonObject> loads = withEv(recordedLines(recDir), "loads");
        QCOMPARE(loads.size(), 1);
        QCOMPARE(loads.first().value("tier").toString(), QString("thumb"));
        int n = 0;
        for (const QJsonValue &count : loads.first().value("ms").toObject())
            n += count.toInt();
        QCOMPARE(n, 1);
    }

    // Frames as bursts: a pause ends one, a slow frame doesn't, a long one goes out in parts.
    void frameBursts() {
        constexpr int64_t ms = 1000000;
        constexpr int64_t frame = 16666667; // 60 Hz
        rec::FrameBursts bursts;
        rec::FrameBursts::Burst done;
        int64_t t = 1000 * ms;
        // The next frame swaps dt after the last; making it took `took` (-1: unknown).
        const auto next = [&](int64_t dt, int64_t took) {
            t += dt;
            return bursts.swapped(t, took < 0 ? 0 : t - took, 60000, &done);
        };
        QVERIFY(!next(0, -1));
        for (int i = 1; i < 10; ++i)
            QVERIFY(!next(frame, 5 * ms));
        // A frame 300 ms late, 250 ms of which went into making it: the same burst, late.
        QVERIFY(!next(300 * ms, 250 * ms));
        for (int i = 0; i < 5; ++i)
            QVERIFY(!next(frame, 5 * ms));
        const int64_t lastOfFirst = t;
        // A pause (the frame after it was quick to make): the burst is over.
        QVERIFY(next(500 * ms, 5 * ms));
        QCOMPARE(done.start, 1000 * ms);
        QCOMPARE(done.frames, 16u);
        QCOMPARE(done.duration, lastOfFirst - 1000 * ms);
        QCOMPARE(done.late, 1u);
        QCOMPARE(done.worst, 300 * ms);
        // Without the frame's start, a long gap ends the burst too.
        for (int i = 0; i < 4; ++i)
            QVERIFY(!next(frame, -1));
        QVERIFY(next(300 * ms, -1));
        QCOMPARE(done.frames, 5u);
        QCOMPARE(done.late, 0u);
        // Playback that never pauses goes out every 1000 frames.
        const int64_t playback = t;
        int parts = 0;
        for (int i = 1; i <= 2500; ++i) {
            if (next(frame, 5 * ms)) {
                ++parts;
                QCOMPARE(done.frames, 1000u);
                QCOMPARE(done.start, playback + (parts - 1) * 999 * frame);
            }
        }
        QCOMPARE(parts, 2);
        QVERIFY(next(500 * ms, -1)); // ends the playback's last part
        QCOMPARE(done.frames, 503u);
        // A flurry of fewer than 3 frames is no burst.
        QVERIFY(!next(frame, -1));
        QVERIFY(!next(500 * ms, -1));

        // The first frame at any time (its gap from nothing is huge): no overflow, nothing late.
        rec::FrameBursts fresh;
        const int64_t far = INT64_MAX / 2;
        constexpr int64_t frame240 = 4166667;
        QVERIFY(!fresh.swapped(far, 0, 240000, &done));
        for (int i = 1; i < 5; ++i)
            QVERIFY(!fresh.swapped(far + i * frame240, 0, 240000, &done));
        QVERIFY(!fresh.swapped(far + 4 * frame240 + 7 * ms, 0, 240000, &done)); // late at 240 Hz
        QVERIFY(fresh.swapped(far + 4 * frame240 + 507 * ms, 0, 240000, &done));
        QCOMPARE(done.frames, 6u);
        QCOMPARE(done.late, 1u);
        QVERIFY(!fresh.swapped(INT64_MAX, 0, 0, &done)); // a rate of 0 Hz is no division by zero
    }

    // A line a crash cut off doesn't swallow the next session's first line.
    void tornLineStaysApart() {
        QTemporaryDir dir;
        const QString today = QDir(dir.path()).filePath(QDate::currentDate().toString("yyyy-MM-dd") + ".jsonl");
        QVERIFY(writeText(today, "{\"ev\":\"input\",\"s\":\"0000"));
        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        QFile f(today);
        QVERIFY(f.open(QIODevice::ReadOnly));
        const QList<QByteArray> lines = f.readAll().split('\n');
        QCOMPARE(lines.value(0), QByteArray("{\"ev\":\"input\",\"s\":\"0000"));
        QCOMPARE(QJsonDocument::fromJson(lines.value(1)).object().value("ev").toString(), QString("session"));
    }

    // Another process records into the ring: this one keeps its events in memory, and says so.
    void heldRingRecordsInMemory() {
        // A session that crashed leaves its ring to recover.
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("Left in the ring");
        rec::abandonForTest();
        const QString ring = ringDir(dir.path()).filePath("ring");
        const QByteArray before = readFile(ring);

        // Another Chitra records here: this one keeps its events in memory, and says so, and
        // leaves every ring file as it is.
        const int fd = ::open(QFile::encodeName(ringDir(dir.path()).filePath("lock")).constData(), O_RDWR | O_CREAT, 0600);
        QVERIFY(fd >= 0);
        auto closeFd = qScopeGuard([fd] { ::close(fd); });
        QCOMPARE(::flock(fd, LOCK_EX | LOCK_NB), 0);
        QVERIFY(rec::start(dir.path(), {}));
        rec::mark();
        rec::stop();
        auto lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "session").last().value("ring").toString(), QString("memory"));
        QCOMPARE(withEv(lines, "mark").size(), 1);
        QVERIFY(withEv(lines, "notice").isEmpty());
        QVERIFY(readFile(ring) == before); // untouched
        QCOMPARE(ringDir(dir.path()).entryList({"ring*"}, QDir::Files), QStringList({"ring"}));

        // Once it's gone, the next start recovers the ring.
        closeFd.dismiss();
        ::close(fd);
        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "notice").value(0).value("text").toString(), QString("Left in the ring"));
        QCOMPARE(withEv(lines, "session").last().value("ring").toString(), QString("file"));
    }

    // The texts' half fills before anything else wakes the writer (unique asset keys, a ring
    // far from half full): the writer is woken to move on to the other half, and nothing is
    // lost to "(full)".
    void fillingTextsWakeTheWriter() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        const QString pad(900, u'z');
        int k = 0;
        for (int round = 0; round < 3; ++round) {
            const uint64_t n = rec::flushesForTest();
            for (int i = 0; i < 450; ++i, ++k) // about 410 KB: past three quarters of a half
                rec::notice(QString::number(k) + pad);
            QTRY_VERIFY(rec::flushesForTest() > n); // woken by the texts alone
        }
        rec::stop();
        const auto lines = recordedLines(dir.path());
        QVERIFY(withEv(lines, "strings_full").isEmpty());
        const auto notices = withEv(lines, "notice");
        QCOMPARE(notices.size(), k);
        for (int i = 0; i < k; ++i)
            QCOMPARE(notices.at(i).value("text").toString(), QString::number(i) + pad);
    }

    // A write that fails part way (the file may grow only so far) is cut back off, so the
    // lines written again later appear once.
    void partialWritesAreCutBack() {
        QTemporaryDir dir;
        const auto flushed = [] {
            const uint64_t n = rec::flushesForTest();
            rec::flushSoon("test");
            QTRY_VERIFY(rec::flushesForTest() > n);
        };
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("first");
        flushed();
        const qint64 size = QFileInfo(todayFile(dir.path())).size();
        QVERIFY(size > 0);
        rlimit before{};
        QCOMPARE(::getrlimit(RLIMIT_FSIZE, &before), 0);
        const auto oldSignal = std::signal(SIGXFSZ, SIG_IGN);
        const auto restore = qScopeGuard([&] {
            ::setrlimit(RLIMIT_FSIZE, &before);
            std::signal(SIGXFSZ, oldSignal);
        });
        rlimit small = before;
        small.rlim_cur = rlim_t(size + 500); // room for some of the next lines, not all
        QCOMPARE(::setrlimit(RLIMIT_FSIZE, &small), 0);
        for (int i = 0; i < 20; ++i)
            rec::notice(QStringLiteral("line %1 ").arg(i) + QString(100, u'w'));
        flushed();
        QCOMPARE(QFileInfo(todayFile(dir.path())).size(), size); // cut back
        ::setrlimit(RLIMIT_FSIZE, &before);
        rec::stop();
        const auto notices = withEv(recordedLines(dir.path()), "notice");
        QCOMPARE(notices.size(), 21);
        for (int i = 0; i < 20; ++i)
            QCOMPARE(notices.at(i + 1).value("text").toString(), QStringLiteral("line %1 ").arg(i) + QString(100, u'w'));
    }

    // Writes that keep failing give their lines up past 8 MiB: the session line stays, and
    // the next write that works says how many were given up.
    void givenUpLinesAreCounted() {
        QTemporaryDir dir;
        const auto flushed = [] {
            const uint64_t n = rec::flushesForTest();
            rec::flushSoon("test");
            QTRY_VERIFY(rec::flushesForTest() > n);
        };
        QVERIFY(QDir().mkpath(todayFile(dir.path())));
        QVERIFY(rec::start(dir.path(), {{"version", "given-up"}}));
        const QString text = QString(1900, u'v'); // one text: the lines are long, the strings few
        for (int round = 0; round < 2; ++round) { // about 6 MB a round
            for (int i = 0; i < 3000; ++i)
                rec::notice(text);
            flushed();
        }
        QVERIFY(QDir(todayFile(dir.path())).removeRecursively());
        rec::notice("after");
        flushed();
        rec::stop();
        const auto lines = recordedLines(dir.path());
        QCOMPARE(lines.value(0).value("ev").toString(), QString("session"));
        QCOMPARE(lines.value(0).value("version").toString(), QString("given-up"));
        const auto dropped = withEv(lines, "dropped");
        QCOMPARE(dropped.size(), 1);
        QCOMPARE(dropped.first().value("reason").toString(), QString("write"));
        QCOMPARE(dropped.first().value("n").toInt(), 6000 + 2); // the notices and two mem lines
        QCOMPARE(lines.indexOf(dropped.first()), 1);
        const auto notices = withEv(lines, "notice");
        QCOMPARE(notices.size(), 1);
        QCOMPARE(notices.first().value("text").toString(), QString("after"));
    }

    // The writer woken by the texts filling, whose write then failed, is woken again by the
    // next text once writes work: the texts move on rather than run out.
    void textsWakeTheWriterAgainAfterAFailedWrite() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(todayFile(dir.path()))); // no write works
        QVERIFY(rec::start(dir.path(), {}));
        const QString pad(900, u'q');
        uint64_t n = rec::flushesForTest();
        int k = 0;
        for (; k < 450; ++k) // past three quarters of a half
            rec::notice(QString::number(k) + pad);
        QTRY_VERIFY(rec::flushesForTest() > n); // woken; the write failed
        QVERIFY(QDir(todayFile(dir.path())).removeRecursively());
        n = rec::flushesForTest();
        rec::notice(QString::number(k++) + pad);
        QTRY_VERIFY(rec::flushesForTest() > n); // woken again by one more
        for (int end = k + 400; k < end; ++k) // fits only if the texts moved to the other half
            rec::notice(QString::number(k) + pad);
        rec::stop();
        const auto lines = recordedLines(dir.path());
        QVERIFY(withEv(lines, "strings_full").isEmpty());
        const auto notices = withEv(lines, "notice");
        QCOMPARE(notices.size(), k);
        for (int i = 0; i < k; ++i)
            QCOMPARE(notices.at(i).value("text").toString(), QString::number(i) + pad);
    }

    // An unfinished ring that can't be moved aside stays where it is, and this start records
    // in memory; the next start that can move it recovers it.
    void ringThatCantMoveStays() {
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("Left in the ring");
        rec::abandonForTest();
        const QString ring = ringDir(dir.path()).filePath("ring");
        const QByteArray before = readFile(ring);
        quint32 session = 0;
        std::memcpy(&session, before.constData() + 24, 4); // Header::session
        const QString aside = ringDir(dir.path()).filePath(QStringLiteral("ring.recover.%1").arg(session, 8, 16, QLatin1Char('0')));
        QVERIFY(QDir().mkpath(aside + "/in-the-way")); // a directory there: the rename fails
        QVERIFY(rec::start(dir.path(), {}));
        rec::mark();
        rec::stop();
        auto lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "session").last().value("ring").toString(), QString("memory"));
        QCOMPARE(withEv(lines, "mark").size(), 1);
        QVERIFY(readFile(ring) == before);
        QCOMPARE(ringDir(dir.path()).entryList({"ring*"}, QDir::Files), QStringList({"ring"})); // no ring.new

        QVERIFY(QDir(aside).removeRecursively());
        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "notice").value(0).value("text").toString(), QString("Left in the ring"));
    }

    // A ring that is there but can't be read isn't replaced unread: it waits for a start that can.
    void unreadableRingStays() {
        if (::geteuid() == 0)
            QSKIP("root reads any file");
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("Left in the ring");
        rec::abandonForTest();
        const QString ring = ringDir(dir.path()).filePath("ring");
        const QByteArray before = readFile(ring);
        QVERIFY(QFile::setPermissions(ring, QFileDevice::Permissions()));
        QVERIFY(rec::start(dir.path(), {}));
        rec::mark();
        rec::stop();
        QVERIFY(QFile::setPermissions(ring, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        auto lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "session").last().value("ring").toString(), QString("memory"));
        QVERIFY(readFile(ring) == before);

        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        lines = recordedLines(dir.path());
        QCOMPARE(withEv(lines, "notice").value(0).value("text").toString(), QString("Left in the ring"));
    }

    // What Backend said before the probe attached (the recording starts before the QML loads)
    // is recorded once when it does: the notice showing, and the Diagnostics log so far.
    void probeRecordsWhatCameBefore() {
        EnvGuard record("CHITRA_RECORD"), recordDir("CHITRA_RECORD_DIR");
        QTemporaryDir dir;
        const QString recDir = QDir(dir.path()).filePath("recording");
        qputenv("CHITRA_RECORD", "1");
        qputenv("CHITRA_RECORD_DIR", recDir.toUtf8());
        chitra::Backend backend(backendOptions(dir));
        QVERIFY(rec::startIfWanted(backend));
        backend.refreshNow(); // a line in the Diagnostics log
        backend.markRecording();
        const QString notice = backend.noticeMessage();
        QVERIFY(!notice.isEmpty());
        const QStringList logs = backend.debugLogs();
        QVERIFY(!logs.isEmpty());
        QQmlApplicationEngine engine; // no window: the probe hears Backend only
        rec::install(engine, backend);
        rec::finish();
        const auto lines = recordedLines(recDir);
        const auto notices = withEv(lines, "notice");
        QCOMPARE(notices.size(), 1);
        QCOMPARE(notices.first().value("text").toString(), notice);
        QStringList logged;
        for (const QJsonObject &o : withEv(lines, "log"))
            logged << o.value("text").toString();
        QCOMPARE(logged.size(), logs.size());
        QVERIFY2(logs.last().endsWith(logged.last()), qPrintable(logged.last()));
    }

    // A ring left to recover that can't be read now stays for a later start; a file that
    // isn't a ring goes.
    void unreadableRecoverFilesStay() {
        if (::geteuid() == 0)
            QSKIP("root reads any file");
        QTemporaryDir dir;
        QVERIFY(rec::start(dir.path(), {}));
        rec::notice("In the ring");
        rec::abandonForTest();
        rec::skipRecoveryForTest(true);
        QVERIFY(rec::start(dir.path(), {})); // moves the ring aside, and crashes before reading it
        rec::abandonForTest();
        rec::skipRecoveryForTest(false);
        const QStringList left = recoverFiles(dir.path());
        QCOMPARE(left.size(), 1);
        const QString recover = ringDir(dir.path()).filePath(left.first());
        QVERIFY(QFile::setPermissions(recover, QFileDevice::Permissions()));
        QVERIFY(writeText(ringDir(dir.path()).filePath("ring.recover.junk"), "not a ring"));

        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        QCOMPARE(recoverFiles(dir.path()), left);
        QVERIFY(withEv(recordedLines(dir.path()), "notice").isEmpty());

        QVERIFY(QFile::setPermissions(recover, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QVERIFY(rec::start(dir.path(), {}));
        rec::stop();
        QVERIFY(recoverFiles(dir.path()).isEmpty());
        QCOMPARE(withEv(recordedLines(dir.path()), "notice").value(0).value("text").toString(), QString("In the ring"));
    }
};

CHITRA_TEST_CLASS(RecorderTests)

#include "chitra_tests_recorder.moc"
