// Core tests: the recording (diagnostics.record, recorder.h). Run with `chitra_tests RecorderTests [testFunction...]`.
#include "chitra_test_support.h"
#include "recorder.h"
#include "recordprobe.h"

#include <sys/file.h>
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

QList<QJsonObject> withEv(const QList<QJsonObject> &lines, const QString &ev) {
    QList<QJsonObject> out;
    for (const QJsonObject &o : lines) {
        if (o.value("ev").toString() == ev)
            out << o;
    }
    return out;
}

// Restores an environment variable when the test ends.
struct EnvGuard {
    QByteArray name, old;
    bool had;
    explicit EnvGuard(const char *n) : name(n), old(qgetenv(n)), had(qEnvironmentVariableIsSet(n)) {}
    ~EnvGuard() {
        if (had)
            qputenv(name.constData(), old);
        else
            qunsetenv(name.constData());
    }
};

} // namespace

class RecorderTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void cleanup() {
        rec::holdWriterForTest(false);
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

        // The environment wins over config.toml.
        qputenv("CHITRA_RECORD", "0");
        chitra::Backend off(opts);
        QVERIFY(!off.recordSetting());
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
        rec::qtMessage(QtWarningMsg, "qt.qml", "Main.qml:1: oops");
        rec::sync("downloading");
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
        QCOMPARE(withEv(lines, "log").value(0).value("text").toString(), QString("[12:00:00] sync started"));
        const QJsonObject qt = withEv(lines, "qt").value(0);
        QCOMPARE(qt.value("level").toString(), QString("warning"));
        QCOMPARE(qt.value("category").toString(), QString("qt.qml"));
        QCOMPARE(qt.value("text").toString(), QString("Main.qml:1: oops"));
        QCOMPARE(withEv(lines, "sync").value(0).value("phase").toString(), QString("downloading"));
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
        QVERIFY(a > 1);
        QCOMPARE(rec::intern(u"photoTile"), a);
        QVERIFY(rec::intern(u"photoTile2") != a);
        QCOMPARE(rec::intern(u""), 0u);
        rec::stop();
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
        QTemporaryDir dir;
        const QByteArray ring = QFile::encodeName(QDir(dir.path()).filePath("ring"));
        const int fd = ::open(ring.constData(), O_RDWR | O_CREAT, 0600);
        QVERIFY(fd >= 0);
        const auto closeFd = qScopeGuard([fd] { ::close(fd); });
        QCOMPARE(::flock(fd, LOCK_EX | LOCK_NB), 0);
        QVERIFY(rec::start(dir.path(), {}));
        rec::mark();
        rec::stop();
        const auto lines = recordedLines(dir.path());
        QCOMPARE(lines.first().value("ring").toString(), QString("memory"));
        QCOMPARE(withEv(lines, "mark").size(), 1);
        QCOMPARE(QFileInfo(QString::fromLocal8Bit(ring)).size(), 0); // untouched
    }
};

CHITRA_TEST_CLASS(RecorderTests)

#include "chitra_tests_recorder.moc"
