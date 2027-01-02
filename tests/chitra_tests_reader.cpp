// Core tests: the setting that has best matches checked, and getting the model for it (#994). Run with
// `chitra_tests ReaderTests [testFunction...]`.
#include "chitra_test_support.h"
#include "buildinfo.h"
#include "indexjob.h"
#include "readerjob.h"
#include "searchcontroller.h"

#include <QSemaphore>
#include <QSettings>

#include <sys/file.h>

using Reader = chitra::Backend::Options::Reader;

// A library of six photos that every description finds, in this order, and a worker that has the model or not.
struct ReaderLibrary {
    QTemporaryDir dir;
    chitra::Backend::Options opts = backendOptions(dir);
    QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 30), 6, 1);
    std::unique_ptr<SearchWorker> worker;
    std::unique_ptr<chitra::Backend> backend;

    bool make() {
        opts.reader = Reader::Get;
        opts.powerSupplies = data("power"); // none: mains
        opts.program = SearchWorker::program(opts.dataDir);
        if (!QDir().mkpath(opts.dataDir) || !seedICloudCatalog(data("catalog.db"), rows))
            return false;
        worker = std::make_unique<SearchWorker>(opts.dataDir);
        QStringList ids;
        for (const SyncRow &row : rows)
            ids << row.id;
        worker->find(ids);
        worker->checks({{"likely", QJsonObject{{"icloud:" + ids.last(), 0.9}}}});
        worker->readerIsMissing();
        worker->readerGets({QJsonObject{{"event", "done"}, {"self_check", QJsonArray{0.74, 0.24}}}});
        return true;
    }
    QString data(const QString &path) const { return QDir(opts.dataDir).filePath(path); }
    // A file of the user's in the model's folder, to see that nobody deletes that.
    QString mark() const {
        const QString file = model() + "/mark";
        return QDir().mkpath(model()) && write(file, "x") ? file : QString();
    }
    QString model() const { return data("models/qwen3-vl-reranker-2b"); }
    bool turnOn() { return writeConfig(opts, "[search]\ncheck = true\n"); }
    bool start() {
        backend.reset();
        backend = std::make_unique<chitra::Backend>(opts, nullptr);
        return QTest::qWaitFor([&] { return backend->rowModel()->loadedCount() == rows.size(); }, kWorkerMs);
    }
    QString status() const { return backend->readerJob()->statusText(); }
    // What was asked of the worker about the model: "status" and "get".
    QStringList asked() const {
        QStringList out;
        for (const QString &line : worker->asked()) {
            if (line.startsWith("reader "))
                out << line.section(' ', 1);
        }
        return out;
    }
    // How many photos a check of this search confirmed; -1: it wasn't checked.
    int confirmed(const QString &text) {
        backend->leaveSearch();
        backend->search()->setCheckWait(std::chrono::minutes(10)); // a process may take seconds to start
        backend->search()->run(text);
        if (!QTest::qWaitFor([&] { return !backend->search()->isRunning(); }, kWorkerMs) || backend->totalCount() != rows.size())
            return -2;
        return backend->search()->confirmed();
    }
};

class ReaderTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        letNewChildrenBeStopped();
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates)); // as Translator does
    }

    void saysWhyItCannotBeUsed_data() {
        QTest::addColumn<QJsonObject>("status");
        QTest::addColumn<QVariant>("compatible"); // invalid: as it was last told
        QTest::addColumn<QString>("text");
        const auto cannot = [](const char *reason) { return QJsonObject{{"usable", false}, {"reason", reason}}; };
        QTest::newRow("no GPU") << cannot("no_gpu") << QVariant(false) << "Needs an NVIDIA graphics card.";
        QTest::newRow("old driver") << cannot("old_driver") << QVariant(false) << "Needs NVIDIA driver 580 or newer.";
        QTest::newRow("old GPU") << cannot("old_gpu") << QVariant(false) << "Needs a newer NVIDIA graphics card.";
        QTest::newRow("small GPU") << cannot("gpu_memory") << QVariant(false) << "Needs a graphics card with more memory.";
        // uv's own exit code: what the worker runs on comes with the index, or was there and can be downloaded again.
        QTest::newRow("nothing indexed") << QJsonObject{{"exit", 2}} << QVariant(false) << "Available once your photos are indexed.";
        QTest::newRow("uv's cache was cleaned") << QJsonObject{{"exit", 2}} << QVariant() << "";
        QTest::newRow("broken") << QJsonObject{{"exit", 70}} << QVariant() << "Couldn’t set up checking. See Diagnostics.";
        QTest::newRow("no uv") << QJsonObject() << QVariant(false) << "Needs uv, a free tool that isn’t installed yet.";
        QTest::newRow("usable") << QJsonObject{{"usable", true}, {"ready", false}} << QVariant(true) << "";
        QTest::newRow("here, but off") << QJsonObject{{"usable", true}, {"ready", true}} << QVariant(true) << "";
    }
    void saysWhyItCannotBeUsed() {
        QFETCH(QJsonObject, status);
        QFETCH(QVariant, compatible);
        QFETCH(QString, text);
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.readerStatus(status);
        if (QByteArrayView(QTest::currentDataTag()) == "nothing indexed")
            worker.removeIndex();
        const QByteArray path = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", path); });
        if (status.isEmpty()) {
            qunsetenv("CHITRA_INDEX_WORKER");
            qputenv("PATH", dir.path().toUtf8());
        }
        for (const bool before : {false, true}) {
            QFile::remove(dir.filePath("asked.jsonl"));
            chitra::ReaderJob job({dir.path(), dir.path(), false}, Reader::Get, {}, before);
            QSignalSpy told(&job, &chitra::ReaderJob::compatibleChanged);
            job.look();
            job.look(); // once is enough
            QVERIFY(job.isAsking() && job.isCompatible() == before && job.statusText().isEmpty()); // nothing is said before it is known
            QTRY_VERIFY_WITH_TIMEOUT(!job.isAsking(), kWorkerMs);
            QCOMPARE(job.statusText(), text);
            QCOMPARE(job.hasFailed(), QByteArrayView(QTest::currentDataTag()) == "broken");
            const bool after = compatible.isValid() ? compatible.toBool() : before;
            QCOMPARE(job.isCompatible(), after);
            QCOMPARE(told.count(), after != before ? 1 : 0);
            QCOMPARE(worker.asked(), status.isEmpty() ? QStringList() : QStringList{"reader status"});
        }
        QVERIFY(worker.readers().isEmpty());
    }

    // The demo's folder is thrown away: nothing is asked, and nothing downloaded into it.
    void sampleLibraryIsNotChecked() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.readerIsMissing();
        chitra::ReaderJob job({dir.path(), dir.path(), true}, Reader::Get, {}, true);
        job.setOn(true);
        job.look();
        QVERIFY(!job.isCompatible());
        QCOMPARE(job.statusText(), QString("The sample library can’t be searched by content"));
        chitra::ReaderJob own({dir.path(), dir.path(), false}, Reader::Ask); // asked later, and answered
        own.look();
        QTRY_VERIFY_WITH_TIMEOUT(!own.isAsking(), kWorkerMs);
        QCOMPARE(worker.asked(), QStringList{"reader status"});
        QCOMPARE(job.statusText(), QString("The sample library can’t be searched by content"));
    }

    // Off, as it is by default: nothing is made, asked or checked, at the start and for a search. Turned on, the model is
    // downloaded, and the next search is checked.
    void turnedOnItDownloadsAndThenChecks() {
        ReaderLibrary library;
        QVERIFY(library.make() && write(library.data("settings.ini"), "[search]\ncheck_compatible=true\n") && library.start());
        SearchWorker &worker = *library.worker;
        QCOMPARE(library.confirmed("dogs"), -1);
        QCOMPARE(worker.asked(), QStringList{"describe dogs"});
        QVERIFY(!library.backend->hasReaderJob());

        worker.readerGets({QJsonObject{{"event", "gpu_runtime_download"}},
                           QJsonObject{{"event", "download"}, {"done_bytes", 1'240'000'000}, {"total_bytes", qint64(4'266'562'966)}}});
        worker.holdReader(true);
        QStringList texts;
        QObject::connect(library.backend->readerJob(), &chitra::ReaderJob::changed, library.backend.get(), [&] {
            if (texts.isEmpty() || texts.last() != library.status())
                texts << library.status();
        });
        library.backend->setSetting("search.check", true);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Downloading… 1.2 GB of 4.3 GB"), kWorkerMs);
        QVERIFY(library.backend->readerJob()->isCompatible());
        QCOMPARE(library.asked(), QStringList({"status", "get"}));
        QCOMPARE(library.confirmed("cats"), -1); // not before it is there
        library.backend->readerJob()->look(); // Preferences opens: it is known
        worker.holdReader(false);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(texts.mid(texts.indexOf("Downloading…")), QStringList({"Downloading…", "Downloading… 1.2 GB of 4.3 GB", "Ready"}));
        QCOMPARE(library.confirmed("birds"), 1);
        QCOMPARE(library.asked(), QStringList({"status", "get"}));
        QCOMPARE(library.backend->noticeMessage(), QString());
        QCOMPARE(library.backend->errorMessage(), QString());

        // The search gives up on checks, though the model is there: Preferences says so, until Retry.
        worker.checks({{"code", "checker_missing"}, {"exit", 19}});
        QCOMPARE(library.confirmed("fish"), -1);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Checking stopped after it failed twice."), kWorkerMs);
        QVERIFY(library.backend->readerJob()->hasFailed());
        worker.checks({{"likely", QJsonObject{{"icloud:" + library.rows.last().id, 0.9}}}});
        QCOMPARE(library.confirmed("snow"), -1); // none is tried any more
        library.backend->readerJob()->look();
        QCOMPARE(library.asked(), QStringList({"status", "get", "status"}));
        library.backend->readerJob()->retry();
        QCOMPARE(library.status(), QString("Ready"));
        QCOMPARE(library.confirmed("frost"), 1);
        QCOMPARE(library.asked().size(), 3);
        library.backend->setSetting("search.check", false);
        QCOMPARE(library.status(), QString());
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(library.model()), kWorkerMs);
        QCOMPARE(library.confirmed("rain"), -1);
        library.backend->setSetting("search.check", true);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.confirmed("wind"), 1);
    }

    void startsWithTheSettingOn_data() {
        QTest::addColumn<QJsonObject>("status");
        QTest::addColumn<bool>("offline");
        QTest::addColumn<QStringList>("asked");
        QTest::addColumn<QString>("text");
        const auto here = [](bool ready, bool software) {
            return QJsonObject{{"usable", true}, {"ready", ready}, {"missing_bytes", ready ? 0 : 1000}, {"runtime_downloaded", software}};
        };
        QTest::newRow("ready") << here(true, true) << false << QStringList{"status"} << "Ready";
        QTest::newRow("ready, offline") << here(true, true) << true << QStringList{"status"} << "Ready";
        QTest::newRow("missing") << here(false, true) << false << QStringList{"status", "get"} << "Ready";
        QTest::newRow("uv's cache was cleaned") << here(true, false) << false << QStringList{"status", "get"} << "Ready";
        QTest::newRow("uv's cache is empty") << QJsonObject{{"exit", 2}} << false << QStringList{"status", "get"} << "Ready";
        QTest::newRow("missing, offline") << here(false, true) << true << QStringList{"status"}
                                          << "Couldn’t download. Chitra tries again the next time it starts.";
        QTest::newRow("another computer's settings") << QJsonObject{{"usable", false}, {"reason", "no_gpu"}} << false
                                                     << QStringList{"status"} << "Needs an NVIDIA graphics card.";
    }
    void startsWithTheSettingOn() {
        QFETCH(QJsonObject, status);
        QFETCH(bool, offline);
        QFETCH(QStringList, asked);
        QFETCH(QString, text);
        ReaderLibrary library;
        library.rows = syncRows("s", QDate(2026, 11, 30), 100, 25);
        QVERIFY(library.make() && library.turnOn());
        library.worker->readerStatus(status);
        if (offline)
            library.opts.reader = Reader::Ask;
        QSemaphore rest;
        library.opts.afterLoaderFirstPart = [&rest] { rest.acquire(); };
        library.backend = std::make_unique<chitra::Backend>(library.opts, nullptr);
        const auto release = qScopeGuard([&] { // its thread is done with the semaphore before that goes
            rest.release(100);
            library.backend.reset();
        });
        // The first photos are on screen: nothing else has begun.
        QCOMPARE(library.backend->rowModel()->loadedCount(), chitra::CatalogLoader::kFirstPartRows);
        library.backend->setSetting("slideshow.interval_s", 7); // nor does a setting begin it
        QVERIFY(!library.backend->hasReaderJob());
        rest.release();
        QTRY_VERIFY_WITH_TIMEOUT(library.backend->hasReaderJob(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), text, kWorkerMs);
        QCOMPARE(library.asked(), asked);
        library.worker->find({library.rows[0].id, library.rows[1].id});
        library.worker->checks({{"likely", QJsonObject{{"icloud:" + library.rows[1].id, 0.9}}}});
        library.rows.resize(2);
        QCOMPARE(library.confirmed("dogs"), text == "Ready" ? 1 : -1);
    }

    // The switch turned off ends the download, with every process of it, and deletes what there is of the model and nothing else.
    void turnedOffItStopsAndDeletesTheModel_data() {
        QTest::addColumn<bool>("downloading");
        QTest::newRow("while it downloads") << true;
        QTest::newRow("when it is ready") << false;
    }
    void turnedOffItStopsAndDeletesTheModel() {
        QFETCH(bool, downloading);
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        QStringList others;
        for (const char *name : {"models/siglip2-base-patch16-384/model.onnx", "models/qwen3-vl-reranker-2b-old/reader.onnx", "models/faces.onnx", "index.db"})
            others << library.data(name);
        for (const QString &other : std::as_const(others)) {
            QVERIFY(QDir().mkpath(QFileInfo(other).path()));
            QVERIFY(QFile::exists(other) || write(other, "x"));
        }
        QVERIFY(startThroughAShell(library.dir) && startThroughAShell(library.dir));
        library.worker->holdReader(downloading);
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.worker->readers().size(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(library.model()), kWorkerMs);
        QList<qint64> chain;
        if (downloading) {
            for (qint64 pid = library.worker->readers().first(); pid != QCoreApplication::applicationPid(); pid = SearchWorker::parentOf(pid)) {
                QVERIFY(pid > 1);
                chain << pid;
            }
            QCOMPARE(chain.size(), 3);
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(library.model() + "/revision/making/5"), kWorkerMs); // it writes all the time
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        }
        library.backend->setSetting("search.check", false);
        for (const qint64 pid : std::as_const(chain))
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(library.model()), kWorkerMs);
        QCOMPARE(library.status(), QString());
        library.backend.reset(); // nothing comes after
        QVERIFY(!QFile::exists(library.model()));
        for (const QString &other : std::as_const(others))
            QVERIFY2(QFile::exists(other), qPrintable(other));
    }

    // config.toml says off, or isn't there for a moment, as when an editor saves it: no check and no download goes on, but
    // what was downloaded stays, and on again goes on with it.
    void offInTheFileKeepsTheModel_data() {
        QTest::addColumn<bool>("downloading");
        QTest::addColumn<bool>("gone");
        QTest::newRow("changed") << false << false;
        QTest::newRow("removed") << false << true;
        QTest::newRow("changed while it downloads") << true << false;
        QTest::newRow("removed while it downloads") << true << true;
    }
    void offInTheFileKeepsTheModel() {
        QFETCH(bool, downloading);
        QFETCH(bool, gone);
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        library.worker->holdReader(downloading);
        QVERIFY(library.start());
        const QString file = library.model() + (downloading ? "/revision/model.safetensors.part" : "/revision/ready.json");
        QTRY_COMPARE_WITH_TIMEOUT(library.worker->readers().size(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(file), kWorkerMs);
        if (!downloading) {
            QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
            QCOMPARE(library.confirmed("dogs"), 1);
        }
        QVERIFY(gone ? QFile::remove(library.opts.configPath) : writeConfig(library.opts, "[search]\ncheck = false\n"));
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString(), kWorkerMs);
        QVERIFY(!library.backend->readerJob()->isReady());
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(library.worker->readers().first()), kWorkerMs);
        QCOMPARE(library.confirmed("cats"), -1);
        library.worker->holdReader(false);
        if (downloading) { // the next `get` would make it anew: what turning it off began is over once the app is closed
            library.backend.reset();
            QVERIFY(QFile::exists(file));
            QVERIFY(library.turnOn() && library.start());
        } else {
            QVERIFY(library.turnOn());
        }
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        // The pool has one thread: what turning it off began was over before it was asked again.
        QVERIFY(QFile::exists(library.model() + "/revision/ready.json"));
        QCOMPARE(library.asked(), downloading ? QStringList({"status", "get", "status", "get"}) : QStringList({"status", "get", "status"}));
        QCOMPARE(library.confirmed("birds"), 1);
    }

    // An environment variable says off, for this start or since the last reading of the file.
    void offInTheEnvironmentKeepsTheModel() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        const auto restore = qScopeGuard([] { qunsetenv("CHITRA_SEARCH_CHECK"); });
        qputenv("CHITRA_SEARCH_CHECK", "0");
        QVERIFY(writeConfig(library.opts, "[search]\ncheck = true\n\n"));
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString(), kWorkerMs);
        library.backend.reset(); // what that began is over
        QVERIFY(QFile::exists(library.model() + "/revision/ready.json"));
        QVERIFY(library.start() && !library.backend->hasReaderJob());
        library.backend.reset();
        QVERIFY(QFile::exists(library.model() + "/revision/ready.json"));
    }

    // Off in Preferences, but that can't be saved: the next start has it on, and must not download it again.
    void notDeletedBeforeOffIsSaved_data() {
        QTest::addColumn<bool>("fixed");
        QTest::newRow("never") << false;
        QTest::newRow("once the file is right again") << true;
    }
    void notDeletedBeforeOffIsSaved() {
        QFETCH(bool, fixed);
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QVERIFY(writeConfig(library.opts, "[search]\ncheck = true\nthis is no setting\n")); // no edit of this is safe
        library.backend->setSetting("search.check", false);
        QTRY_VERIFY_WITH_TIMEOUT(!library.backend->debugLogs().filter("Couldn't save the setting").isEmpty(), kWorkerMs);
        QCOMPARE(library.status(), QString());
        if (fixed) {
            QVERIFY(QFile::exists(library.model()));
            QVERIFY(library.turnOn()); // what waited is saved into it
            QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(library.model()), kWorkerMs);
            return;
        }
        library.backend.reset();
        QVERIFY(QFile::exists(library.model() + "/revision/ready.json"));
        QVERIFY(library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "get", "status"}));
    }

    // On again before that is saved: it wasn't meant.
    void offAndOnAtOnceKeepsTheModel() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        library.backend->setSetting("search.check", false);
        library.backend->setSetting("search.check", true);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "get", "status"}));
        QCOMPARE(library.confirmed("dogs"), 1);
    }

    // The folder may be a link to another disk, where the user has more.
    void onlyALinkToTheModelIsDeleted() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        const QString elsewhere = library.dir.filePath("elsewhere");
        QVERIFY(QDir().mkpath(elsewhere) && write(elsewhere + "/photo.jpg", "x") && QDir().mkpath(library.data("models")));
        QVERIFY(QFile::link(elsewhere, library.model()));
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QVERIFY(QFile::exists(elsewhere + "/revision/ready.json"));
        library.backend->setSetting("search.check", false);
        QTRY_VERIFY_WITH_TIMEOUT(!QFileInfo(library.model()).isSymLink(), kWorkerMs);
        library.backend.reset();
        QVERIFY(QFile::exists(elsewhere + "/photo.jpg"));
        QVERIFY(QFile::exists(elsewhere + "/revision/ready.json"));
    }

    // Off, deleted and on again: nothing is asked, or downloaded, before the deletion is over.
    void offAndOnDownloadsAfterTheDeletion_data() {
        QTest::addColumn<bool>("downloading");
        QTest::newRow("while it downloads") << true;
        QTest::newRow("when it is ready") << false;
    }
    void offAndOnDownloadsAfterTheDeletion() {
        QFETCH(bool, downloading);
        ReaderLibrary library; // without an app
        QVERIFY(library.make());
        chitra::ReaderJob job({library.opts.dataDir, library.opts.cacheDir, false}, Reader::Get);
        library.worker->holdReader(downloading);
        job.setOn(true);
        if (downloading)
            QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(library.model() + "/revision/making/5"), kWorkerMs);
        else
            QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Ready"), kWorkerMs);
        const QString mark = library.mark();
        QVERIFY(QFile::exists(mark));
        job.setOn(false); // it is killed here, still writing
        job.removeModel();
        job.setOn(true);
        library.worker->holdReader(false);
        QCOMPARE(job.statusText(), QString("Preparing…"));
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "get", "status", "get"}));
        QVERIFY(QFile::exists(library.model() + "/revision/ready.json"));
        QVERIFY(!QFile::exists(mark));
    }
    // The same while the deletion waits for the lock, here until it gives up.
    void offAndOnWaitsForTheLock() {
        ReaderLibrary library;
        QVERIFY(library.make());
        chitra::ReaderJob job({library.opts.dataDir, library.opts.cacheDir, false}, Reader::Get);
        QSignalSpy logged(&job, &chitra::ReaderJob::logged);
        job.setOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Ready"), kWorkerMs);
        QFile lock(library.data("reader.lock"));
        QVERIFY(lock.open(QIODevice::ReadWrite));
        QTRY_COMPARE_WITH_TIMEOUT(flock(lock.handle(), LOCK_EX | LOCK_NB), 0, kWorkerMs);
        logged.clear();
        job.setOn(false);
        job.removeModel();
        job.setOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(library.asked().size(), 3, 2 * kWorkerMs);
        QCOMPARE(logged.count(), 1); // before it was asked
        QVERIFY(logged[0][0].toString().contains("another program is getting it ready"));
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "get", "status"}));
    }

    // Without the index's software it can't be used, until an index run of the app has brought that.
    void getsItOnceTheIndexIsThere() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        library.worker->removeIndex();
        library.worker->readerStatus({{"exit", 2}});
        library.worker->status({{"index", "missing"}, {"provider", "cpu"}, {"pending", 6}});
        library.worker->build({});
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Available once your photos are indexed."), kWorkerMs);
        library.worker->readerIsMissing();
        library.worker->makeIndex();
        library.backend->indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(library.backend->indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(library.backend->indexJob()->start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "status", "get"}));
        // Only then: another run asks nothing.
        QTRY_VERIFY_WITH_TIMEOUT(!library.backend->isIndexRunning(), kWorkerMs);
        library.backend->indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(library.backend->indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(library.backend->indexJob()->start());
        QTRY_VERIFY_WITH_TIMEOUT(!library.backend->isIndexRunning(), kWorkerMs);
        QVERIFY(!library.backend->readerJob()->isAsking());
        QCOMPARE(library.status(), QString("Ready"));
    }

    // uv's cache is empty, so it ran without knowing that there is no such graphics card.
    void aComputerWithoutAGraphicsCardIsToldSo() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        library.worker->readerStatus({{"exit", 2}});
        library.worker->readerFails("gpu_unavailable", 20, 0, {{"usable", false}, {"reason", "no_gpu"}});
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Needs an NVIDIA graphics card."), kWorkerMs);
        QVERIFY(!library.backend->readerJob()->hasFailed());
        QCOMPARE(library.asked(), QStringList({"status", "get", "status"}));
    }

    // Checks failed, and then it couldn't be used for a while: once it can be, nothing is left of that.
    void failedChecksAreForgottenOnceItCannotBeUsed() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        library.worker->readerStatus({{"usable", false}, {"reason", "old_driver"}});
        library.worker->checks({{"code", "checker_missing"}, {"exit", 19}});
        QCOMPARE(library.confirmed("dogs"), -1);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Needs NVIDIA driver 580 or newer."), kWorkerMs);
        library.worker->readerIsReady();
        library.worker->checks({{"likely", QJsonObject{{"icloud:" + library.rows.last().id, 0.9}}}});
        library.backend->readerJob()->look();
        QTRY_VERIFY_WITH_TIMEOUT(!library.backend->readerJob()->isAsking(), kWorkerMs);
        QCOMPARE(library.status(), QString("Ready"));
        QCOMPARE(library.confirmed("cats"), 1);
    }

    // Turned on before it is known whether it can be used.
    void turnedOnBeforeTheAnswer() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.readerStatus({{"usable", false}, {"reason", "no_gpu"}});
        worker.hold(true);
        chitra::ReaderJob job({dir.path(), dir.path(), false}, Reader::Get);
        job.look();
        QCOMPARE(job.statusText(), QString());
        job.setOn(true);
        QCOMPARE(job.statusText(), QString("Preparing…"));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Needs an NVIDIA graphics card."), kWorkerMs);
        QVERIFY(!job.isCompatible());
        QVERIFY(worker.readers().isEmpty());
    }

    // Closed right after: the save goes on without the window, and so does what follows from it.
    void closedRightAfterTurningItOffItIsDeleted() {
        ReaderLibrary library;
        QThreadPool *pool = nullptr;
        library.opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        QVERIFY(library.make() && library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QSemaphore busy;
        const auto release = qScopeGuard([&] {
            busy.release(100);
            library.backend.reset();
        });
        for (int i = 0; i < pool->maxThreadCount(); ++i)
            pool->start([&busy] { busy.acquire(); });
        library.backend->setSetting("search.check", false);
        QVERIFY(readFile(library.opts.configPath).contains("check = true")); // it waits
        busy.release(pool->maxThreadCount());
        library.backend.reset();
        QVERIFY(!readFile(library.opts.configPath).contains("check = true"));
        QVERIFY(!QFile::exists(library.model()));
    }

    // The model was deleted by hand: the next check says so, and it is downloaded again.
    void deletedByHandItIsDownloadedAgain() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QVERIFY(QDir(library.model()).removeRecursively());
        library.worker->checks({{"code", "checker_missing"}, {"exit", 19}});
        library.worker->holdReader(true);
        QCOMPARE(library.confirmed("dogs"), -1);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Downloading…"), kWorkerMs);
        library.worker->checks({{"likely", QJsonObject{{"icloud:" + library.rows.last().id, 0.9}}}});
        library.worker->holdReader(false);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "get", "status", "get"}));
        QCOMPARE(library.confirmed("cats"), 1);
    }

    // A driver that hangs: the worker is given up on and killed, and Retry asks again.
    void aQuestionWithoutAnAnswerIsGivenUp() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.readerIsMissing();
        worker.hold(true);
        chitra::ReaderJob job({dir.path(), dir.path(), false}, Reader::Get);
        job.setAnswerWait(std::chrono::minutes(10));
        job.look();
        QTRY_COMPARE_WITH_TIMEOUT(worker.readerQuestions().size(), 1, kWorkerMs);
        QVERIFY(job.isAsking());
        job.setAnswerWait(std::chrono::milliseconds(0)); // the time is over
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Couldn’t set up checking. See Diagnostics."), kWorkerMs);
        QVERIFY(job.hasFailed());
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.readerQuestions().first()), kWorkerMs);
        worker.hold(false);
        job.setAnswerWait(chitra::ReaderJob::kAnswerWait);
        job.retry();
        QVERIFY(job.isAsking() && !job.hasFailed());
        QTRY_VERIFY_WITH_TIMEOUT(!job.isAsking(), kWorkerMs);
        QCOMPARE(job.statusText(), QString());
        QVERIFY(job.isCompatible() && !job.hasFailed());
        QCOMPARE(worker.asked(), QStringList({"reader status", "reader status"}));
    }

    // The index got ready while the worker was asked, which was before that.
    void anIndexDuringTheQuestionHasItAskedAgain() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.removeIndex();
        worker.readerStatus({{"exit", 2}});
        worker.hold(true);
        chitra::ReaderJob job({dir.path(), dir.path(), false}, Reader::Get);
        job.look();
        QTRY_COMPARE_WITH_TIMEOUT(worker.readerQuestions().size(), 1, kWorkerMs);
        worker.makeIndex();
        job.indexChanged();
        worker.hold(false);
        QTRY_VERIFY_WITH_TIMEOUT(!job.isAsking(), kWorkerMs);
        QCOMPARE(job.statusText(), QString());
        QCOMPARE(worker.asked(), QStringList({"reader status", "reader status"}));
    }

    // Turned off as the worker starts: it can't be killed yet, and goes on to make its files. They are deleted all the same.
    void turnedOffAsItStartsNothingIsLeft() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.readerIsMissing();
        worker.readerGets({});
        worker.holdReaderStart(true);
        worker.holdReader(true);
        const QString model = dir.filePath("models/qwen3-vl-reranker-2b");
        QVERIFY(QDir().mkpath(model));
        chitra::ReaderJob job({dir.path(), dir.path(), false}, Reader::Get);
        job.setOn(true);
        QProcess *run = nullptr;
        for (QDeadlineTimer wait(kWorkerMs); !run && !wait.hasExpired(); run = job.findChild<QProcess *>(QString(), Qt::FindDirectChildrenOnly))
            QCoreApplication::processEvents();
        QVERIFY(run);
        QCOMPARE(run->state(), QProcess::Starting);
        job.setOn(false);
        job.removeModel();
        // The window is busy, and so doesn't hear that it has started.
        const auto comes = [](const auto &is) {
            for (QDeadlineTimer wait(kWorkerMs); !is() && !wait.hasExpired();)
                QThread::msleep(1);
            return is();
        };
        QVERIFY(comes([&] { return worker.readers().size() == 1; }));
        QVERIFY(QFile::exists(model)); // not touched before the worker is gone
        worker.holdReaderStart(false);
        QVERIFY(comes([&] { return QFile::exists(model + "/revision/model.safetensors.part"); }));
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.readers().first()), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(model), kWorkerMs);

        worker.holdReader(false);
        job.setOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Ready"), kWorkerMs);
        QCOMPARE(worker.asked(), QStringList({"reader status", "reader get", "reader status", "reader get"}));
    }

    // The driver hangs in the self-check, say: it is given up on and killed, what is there stays, and Retry goes on.
    void aRunThatSaysNothingIsGivenUp() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.readerIsMissing();
        worker.readerGets({QJsonObject{{"event", "start"}, {"stage", "reader"}}});
        worker.holdReader(true);
        chitra::ReaderJob job({dir.path(), dir.path(), false}, Reader::Get);
        job.setOn(true);
        const QString part = dir.filePath("models/qwen3-vl-reranker-2b/revision/model.safetensors.part");
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(part), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Preparing…"), kWorkerMs);
        job.setSilence(std::chrono::milliseconds(0)); // the time is over
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Couldn’t set up checking. See Diagnostics."), kWorkerMs);
        QVERIFY(job.hasFailed());
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.readers().first()), kWorkerMs);
        QVERIFY(QFile::exists(part));
        job.setSilence(chitra::ReaderJob::kSilence);
        worker.holdReader(false);
        job.retry();
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Ready"), kWorkerMs);
        QCOMPARE(worker.asked(), QStringList({"reader status", "reader get", "reader status", "reader get"}));
    }

    // Packages of 2.4 GB can take an hour, and uv says nothing meanwhile.
    void aSilentDownloadOfPackagesIsWaitedFor() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.readerStatus({{"usable", true}, {"ready", false}, {"missing_bytes", 0}, {"runtime_downloaded", true}}); // so it begins with "Preparing…"
        worker.readerGets({QJsonObject{{"event", "gpu_runtime_download"}}});
        worker.holdReader(true);
        chitra::ReaderJob job({dir.path(), dir.path(), false}, Reader::Get);
        job.setOn(true);
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Downloading…"), kWorkerMs);
        job.setSilence(std::chrono::milliseconds(0));
        QCoreApplication::processEvents();
        worker.holdReader(false);
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Ready"), kWorkerMs);
    }

    // It rests as the index does, but not when the user wants it.
    void lowBatteryPutsTheDownloadOff() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        const QString battery = library.data("power/BAT0/");
        QVERIFY(QDir().mkpath(battery) && write(battery + "type", "Battery") && write(battery + "status", "Discharging") && write(battery + "capacity", "10"));
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("The battery is low. Chitra tries again the next time it starts."), kWorkerMs);
        library.backend->readerJob()->look();
        QCOMPARE(library.asked(), QStringList{"status"});
        library.backend->readerJob()->retry();
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "status", "get"}));
        library.backend->setSetting("search.check", false);
        QTRY_VERIFY_WITH_TIMEOUT(!QFile::exists(library.model()), kWorkerMs);
        library.backend->setSetting("search.check", true);
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
    }

    // `reader get` in a terminal: what it writes isn't deleted under it.
    void turnedOffItLeavesAnotherProcessAlone() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn() && library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QFile lock(library.data("reader.lock"));
        QVERIFY(lock.open(QIODevice::ReadWrite));
        QTRY_COMPARE_WITH_TIMEOUT(flock(lock.handle(), LOCK_EX | LOCK_NB), 0, kWorkerMs);
        library.backend->setSetting("search.check", false);
        QTRY_COMPARE_WITH_TIMEOUT(library.backend->debugLogs().filter("another program is getting it ready").size(), 1, kWorkerMs);
        QVERIFY(QFile::exists(library.model()));
    }

    void failureIsToldAndTriedAgain_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<int>("exit");
        QTest::addColumn<QString>("text");
        QTest::addColumn<bool>("remembered");
        const QString download = "Couldn’t download. Chitra tries again the next time it starts.";
        const QString gpu = "Couldn’t set up checking on this graphics card. See Diagnostics.";
        const QString broken = "Couldn’t set up checking. See Diagnostics.";
        QTest::newRow("no network") << "download_failed" << 13 << download << false;
        QTest::newRow("uv can't download") << "" << 1 << download << false;
        QTest::newRow("full disk") << "no_space" << 22 << "Not enough disk space: needs 5.1 GB free." << false;
        QTest::newRow("full disk, of unknown need") << "no_space" << 22 << "Not enough disk space." << false;
        QTest::newRow("full GPU") << "gpu_busy" << 21 << "The graphics card is busy. Chitra tries again the next time it starts." << false;
        QTest::newRow("wrong answers") << "self_check_failed" << 23 << gpu << true;
        QTest::newRow("GPU fails") << "gpu_unavailable" << 20 << gpu << false;
        QTest::newRow("a bug") << "internal" << 70 << broken << false;
        QTest::newRow("crash") << "" << 139 << broken << false;
    }
    void failureIsToldAndTriedAgain() {
        QFETCH(QString, code);
        QFETCH(int, exit);
        QFETCH(QString, text);
        QFETCH(bool, remembered);
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        if (code.isEmpty())
            library.worker->readerGets({}, exit);
        else
            library.worker->readerFails(code, exit, QByteArrayView(QTest::currentDataTag()) == "full disk" ? 5'100'000'000 : 0);
        // A GPU that fails: whether there is one that will do is asked once more.
        const QStringList first = code == "gpu_unavailable" ? QStringList({"status", "get", "status"}) : QStringList({"status", "get"});
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), text, kWorkerMs);
        QCOMPARE(library.asked(), first);
        QCOMPARE(library.backend->debugLogs().filter("Getting the model that checks photos ready failed").filter(code).size(), 1);
        QCOMPARE(library.backend->errorMessage(), QString()); // only Preferences says so
        QCOMPARE(library.backend->noticeMessage(), QString());
        library.backend->readerJob()->look(); // Preferences opens: no work of its own
        QCOMPARE(library.status(), text);
        QVERIFY(library.backend->readerJob()->hasFailed());

        // At the next start, unless it would only fail again.
        library.worker->readerGets({});
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), remembered ? text : QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), first + (remembered ? QStringList{"status"} : QStringList({"status", "get"})));
        if (!remembered)
            return;
        // Another version may do better.
        library.backend.reset();
        const QString settings = library.data("settings.ini");
        QCOMPARE(QSettings(settings, QSettings::IniFormat).value("search/check_broken").toString(), chitra::buildVersion());
        QSettings(settings, QSettings::IniFormat).setValue("search/check_broken", "0.0.1");
        library.worker->readerFails(code, exit);
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), text, kWorkerMs);
        QCOMPARE(library.asked().count("get"), 2);
    }

    // Retry runs it again at once, also what is remembered, and deletes nothing.
    void retryGoesOn_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<int>("exit");
        QTest::addColumn<bool>("restarted");
        QTest::newRow("no network") << "download_failed" << 13 << false;
        QTest::newRow("full disk") << "no_space" << 22 << false;
        QTest::newRow("full GPU") << "gpu_busy" << 21 << false;
        QTest::newRow("GPU fails") << "gpu_unavailable" << 20 << false;
        QTest::newRow("a bug") << "internal" << 70 << false;
        QTest::newRow("wrong answers") << "self_check_failed" << 23 << false;
        QTest::newRow("wrong answers, before the restart") << "self_check_failed" << 23 << true;
    }
    void retryGoesOn() {
        QFETCH(QString, code);
        QFETCH(int, exit);
        QFETCH(bool, restarted);
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        library.worker->readerFails(code, exit);
        const auto failed = [&] { return library.backend->readerJob()->hasFailed(); };
        QVERIFY(library.start());
        QTRY_VERIFY_WITH_TIMEOUT(failed(), kWorkerMs);
        if (restarted) {
            QVERIFY(library.start());
            QTRY_VERIFY_WITH_TIMEOUT(failed(), kWorkerMs);
        }
        const QStringList before = library.asked();
        const QString mark = library.mark();
        library.worker->readerGets({});
        library.backend->readerJob()->retry();
        QCOMPARE(library.status(), QString("Preparing…"));
        library.backend->readerJob()->retry(); // once is enough
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), before + QStringList({"status", "get"}));
        QVERIFY(QFile::exists(mark));
        QCOMPARE(library.confirmed("dogs"), 1);
        library.backend.reset();
        QVERIFY(!QSettings(library.data("settings.ini"), QSettings::IniFormat).contains("search/check_broken"));
    }

    // The worker's own command, in a terminal.
    void anotherProcessDownloadsIt() {
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        library.worker->readerFails("locked", 14);
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.backend->debugLogs().filter("(locked)").size(), 1, kWorkerMs);
        QCOMPARE(library.status(), QString("Downloading…"));
        QVERIFY(library.backend->readerJob()->isCompatible());
        library.worker->readerIsReady(); // it is done
        library.backend->readerJob()->look();
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
        QCOMPARE(library.asked(), QStringList({"status", "get", "status"}));
        QCOMPARE(library.confirmed("dogs"), 1);
    }

    void downloadEndsWithTheApp_data() {
        QTest::addColumn<bool>("killed");
        QTest::newRow("closed") << false;
        QTest::newRow("killed") << true;
    }
    void downloadEndsWithTheApp() {
        QFETCH(bool, killed);
        ReaderLibrary library;
        QVERIFY(library.make() && library.turnOn());
        library.worker->holdReader(true);
        QProcess app;
        if (killed) {
            QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
            environment.insert("CHITRA_TEST_APP_FOLDER", library.dir.path());
            app.setProcessEnvironment(environment);
            app.start(QCoreApplication::applicationFilePath(), {"ReaderTests", "appToBeKilled"});
        } else {
            QVERIFY(startThroughAShell(library.dir) && startThroughAShell(library.dir)); // they pass no signal on, as uv does
            QVERIFY(library.start());
        }
        QTRY_COMPARE_WITH_TIMEOUT(library.worker->readers().size(), 1, 2 * kWorkerMs);
        const qint64 reader = library.worker->readers().first();
        QVERIFY(SearchWorker::lives(reader));
        const QString part = library.model() + "/revision/model.safetensors.part";
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(part), kWorkerMs); // which comes after that
        if (killed)
            app.kill();
        else
            library.backend.reset();
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(reader), kWorkerMs);
        if (killed)
            QTRY_COMPARE_WITH_TIMEOUT(app.state(), QProcess::NotRunning, kWorkerMs);
        QVERIFY(QFile::exists(part)); // the next start goes on with it
        library.worker->holdReader(false);
        QVERIFY(library.start());
        QTRY_COMPARE_WITH_TIMEOUT(library.status(), QString("Ready"), kWorkerMs);
    }
    // The app of the test above, in a process of its own.
    void appToBeKilled() {
        const QString folder = qEnvironmentVariable("CHITRA_TEST_APP_FOLDER");
        if (folder.isEmpty())
            return; // nothing to test by itself
        chitra::Backend::Options opts = backendOptions(folder);
        opts.reader = Reader::Get;
        chitra::Backend backend(opts, nullptr);
        QTest::qWait(4 * kWorkerMs);
    }
};

CHITRA_TEST_CLASS(ReaderTests)

#include "chitra_tests_reader.moc"
