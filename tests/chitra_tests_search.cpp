// Core tests: search. Run with `chitra_tests SearchTests [testFunction...]`.
#include "chitra_test_support.h"
#include "source_dir.h"
#include "autoindex.h"
#include "basemap.h"
#include "bestmatches.h"
#include "indexjob.h"
#include "peoplecontroller.h"
#include "searchcontroller.h"
#include "searchsuggestions.h"
#include "syncbridge.h"
#include "townnames.h"
#include "workerhelper.h"

#include <algorithm>
#include <random>

// What starts the helper for the index in this folder.
static chitra::indexworker::Command helperCommand(const QTemporaryDir &dir) {
    return chitra::IndexQuestion::prepare(chitra::DescriptionHelper::arguments(), {dir.path(), dir.path()}).command;
}

static chitra::indexworker::Command checkCommand(const QTemporaryDir &dir) {
    return chitra::IndexQuestion::prepare(chitra::CheckHelper::arguments(), {dir.path(), dir.path()}).command;
}

// The photos by how they score for what SearchWorker::find() was given, with what the reader said of some.
static QJsonObject searchChecked(const QTemporaryDir &dir, const chitra::query::Page &page, const QHash<QString, chitra::Likely> *checked) {
    chitra::query::Catalog catalog(dir.path(), dir.path());
    chitra::IndexReader index(dir.path());
    chitra::query::IndexSearch wanted;
    const qfloat16 vector[4] = {qfloat16(1.f), {}, {}, {}};
    wanted.vector = QByteArray(reinterpret_cast<const char *>(vector), sizeof(vector));
    QString error;
    return catalog.open(&error) && index.open(false) ? catalog.search({}, page, index, wanted, &error, checked) : QJsonObject();
}

static QStringList idsOf(const QJsonObject &result) {
    QStringList ids;
    for (const QJsonValue &asset : result["assets"].toArray())
        ids << asset["id"].toString();
    return ids;
}

// Puts a process between the app and the worker, as uv is. Unlike uv it passes no signal on. Called again, one more.
// Each adds its process id to "between.pids" as it starts.
static bool startThroughAShell(const QTemporaryDir &dir) {
    const QString shell = dir.filePath("between");
    qputenv("CHITRA_INDEX_WORKER", '"' + shell.toUtf8() + "\" " + qgetenv("CHITRA_INDEX_WORKER"));
    return write(shell, "#!/bin/sh\necho $$ >> \"$0.pids\"\n\"$@\"\nexit $?\n") && QFile::setPermissions(shell, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

// The worker and the two shells it was started through, once all three run: each start may take long by itself.
static bool waitForChain(const QTemporaryDir &dir, const SearchWorker &worker, QList<qint64> *chain) {
    const auto shells = [&] {
        QFile file(dir.filePath("between.pids"));
        return file.open(QIODevice::ReadOnly) ? file.readAll().split('\n') : QList<QByteArray>{{}};
    };
    for (const int started : {1, 2}) {
        if (!QTest::qWaitFor([&] { return shells().size() > started; }, kWorkerMs))
            return false;
        *chain << shells().at(started - 1).toLongLong();
    }
    if (!QTest::qWaitFor([&] { return worker.helpers().size() == 1; }, kWorkerMs))
        return false;
    *chain << worker.helpers().first();
    return SearchWorker::parentOf(chain->at(2)) == chain->at(1) && SearchWorker::parentOf(chain->at(1)) == chain->at(0);
}

// A library of 30 photos, 25 of which are found for every description, and a window on it whose best matches are checked.
struct CheckedLibrary {
    QTemporaryDir dir;
    chitra::Backend::Options opts = backendOptions(dir);
    QVector<SyncRow> rows;
    std::unique_ptr<SearchWorker> worker;
    std::unique_ptr<chitra::Backend> backend;
    QList<int> ranking; // rows, best first
    QDate today{2026, 6, 1};

    bool make() {
        opts.today = [this] { return today; };
        rows = syncRows("s", QDate(2025, 1, 30), 30, 1);
        if (!QDir().mkpath(opts.dataDir) || !seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows))
            return false;
        worker = std::make_unique<SearchWorker>(opts.dataDir);
        for (int place = 0; place < 25; ++place)
            ranking << (place * 7 + 3) % 30;
        rank();
        confirm({});
        backend = std::make_unique<chitra::Backend>(opts, nullptr);
        setWait(std::chrono::minutes(10));
        backend->search()->setChecking(true);
        // With the counts too: they tell the search of a change, which forgets what was checked.
        return QTest::qWaitFor([&] { return backend->rowModel()->loadedCount() == 30 && backend->wholeLibraryCount() == 30; }, kWorkerMs);
    }
    void rank() {
        QStringList ids;
        for (const int row : ranking)
            ids << rows[row].id;
        worker->find(ids);
    }
    QString key(int place) const { return "icloud:" + rows[ranking[place]].id; }
    // How likely the photos at these places of the ranking answer a question; the others don't.
    // Long, but where the bound is tested: a process may take seconds to start.
    void setWait(std::chrono::milliseconds wait) { search()->setCheckWait(wait); }
    // Lets the check that is held answer, and waits until the app has read that.
    bool letCheckAnswer() {
        QSignalSpy read(search()->findChild<QProcess *>(), &QProcess::readyReadStandardOutput); // after the app's own slot
        worker->holdChecks(false);
        return read.wait(kWorkerMs);
    }
    void confirm(const QMap<int, double> &ps) {
        QJsonObject likely;
        for (int place = 0; place < ranking.size(); ++place)
            likely.insert(key(place), ps.value(place, 0.1));
        worker->checks({{"likely", likely}});
    }
    chitra::SearchController *search() const { return backend->search(); }
    // Writes to the catalog, which is then read again: a day has passed.
    bool change(const QByteArray &sql) {
        today = today.addDays(1);
        const bool written = execSql(QDir(opts.dataDir).filePath("catalog.db"), sql);
        backend->refreshNow();
        return written;
    }
    bool ends() const { return QTest::qWaitFor([&] { return !search()->isRunning(); }, kWorkerMs); }
    // What a search shows: the places in the ranking of its photos, after each heading.
    QString run(const QString &text) {
        backend->leaveSearch();
        search()->run(text);
        return ends() ? shown() : QString("still running");
    }
    QString shown() const {
        if (backend->activeView() != "search" || !search()->problem().isEmpty())
            return backend->activeView() + ' ' + search()->problem();
        const chitra::PhotoRowModel &model = *backend->rowModel();
        QStringList out;
        for (int row = 0; row < model.rowCount(); ++row) {
            const auto at = model.rowAt(row);
            if (at.isHeader)
                out << '[' + model.index(row).data(chitra::PhotoRowModel::HeaderLabelRole).toString() + ']';
            for (int i = at.startIndex; !at.isHeader && i < at.startIndex + at.count; ++i)
                out << QString::number(placeOf(model.compositeKeyAt(i)));
        }
        return out.join(' ');
    }
    qsizetype placeOf(const QString &compositeKey) const {
        for (int place = 0; place < ranking.size(); ++place) {
            if (rows[ranking[place]].id == compositeKey.section('|', 1))
                return place;
        }
        return -1;
    }
    static QString places(int from, int to, const QList<int> &without = {}) {
        QStringList out;
        for (int place = from; place < to; ++place) {
            if (!without.contains(place))
                out << QString::number(place);
        }
        return out.join(' ');
    }
    // The texts checked so far.
    QStringList checks() const {
        QStringList out;
        for (const QString &asked : worker->asked()) {
            if (asked.startsWith("check "))
                out << asked.section(' ', 1, 1);
        }
        return out;
    }
    QStringList logged() const { return backend->debugLogs().filter("Search not checked"); }
};

// The town each photo is named by (#744), by its id.
static QHash<QString, QString> townsIn(const QString &dbPath) {
    QHash<QString, QString> towns;
    sqlite3 *db = nullptr;
    sqlite3_stmt *rows = nullptr;
    if (sqlite3_open_v2(dbPath.toUtf8().constData(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
        && sqlite3_prepare_v2(db, "SELECT a.asset_id, t.town FROM asset_towns t LEFT JOIN assets a ON a.rowid = t.asset_row",
                              -1, &rows, nullptr) == SQLITE_OK) {
        while (sqlite3_step(rows) == SQLITE_ROW)
            towns.insert(QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(rows, 0))),
                         QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(rows, 1))));
    }
    sqlite3_finalize(rows);
    sqlite3_close(db);
    return towns;
}

// What SQLite does for each statement of the connections opened while this is here, in steps of its virtual machine:
// the same on every machine, however busy.
class SqlWork {
public:
    SqlWork() { sqlite3_auto_extension(reinterpret_cast<void (*)()>(watch)); }
    ~SqlWork() { sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(watch)); }
    // Since the last call, by the statements with this in them.
    static qint64 steps(const char *part = "") {
        const QMutexLocker locker(&s_mutex);
        qint64 sum = 0;
        for (const auto &[sql, count] : std::exchange(s_done, {})) {
            if (sql.contains(part))
                sum += count;
        }
        return sum;
    }
    // And how many of them ran.
    static qsizetype runs(const char *part) {
        const QMutexLocker locker(&s_mutex);
        const auto done = std::exchange(s_done, {});
        return std::count_if(done.cbegin(), done.cend(), [&](const auto &one) { return one.first.contains(part); });
    }

private:
    static int watch(sqlite3 *db, char **, const sqlite3_api_routines *) {
        return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, [](unsigned, void *, void *statement, void *) {
            auto *done = static_cast<sqlite3_stmt *>(statement);
            const QMutexLocker locker(&s_mutex); // the shelf counts on a thread of its own
            s_done.append({sqlite3_sql(done), sqlite3_stmt_status(done, SQLITE_STMTSTATUS_VM_STEP, 1)});
            return 0;
        }, nullptr);
    }
    static inline QMutex s_mutex;
    static inline QVector<std::pair<QByteArray, qint64>> s_done;
};

class SearchTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void searchReadsWhatWasTyped_data() {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<QString>("locale");
        const auto row = [](const char *name, const QString &typed, const QString &expected, const QString &locale = "en_US") {
            QTest::newRow(name) << typed << expected << locale;
        };
        row("description", "beach at sunset", "text(beach at sunset)");
        row("full name", "anna berg", "person(Anna Berg)");
        row("shared first name", "Anna", "person(Anna Berg|Anna Lind)");
        row("only first name", "ben on the beach", "person(Ben Ode) text(on the beach)");
        row("whole words", "bend annabel", "text(bend annabel)");
        row("name inside a sentence", "Anna Berg, Ben's birthday cake", "person(Anna Berg) person(Ben Ode) text(birthday cake)");
        row("only joining words left", "Anna Lind and Ben in 2021", "date(20210101-20211231) person(Anna Lind) person(Ben Ode)");
        row("title is no first name", "dr lunch", "text(dr lunch)");
        row("twice", "ben Ben", "person(Ben Ode)");
        row("unspaced script", QStringLiteral("\u82b1\u5b50\u306e\u8a95\u751f\u65e5"), QStringLiteral("person(\u82b1\u5b50) text(\u306e\u8a95\u751f\u65e5)"));
        row("year", "2019 snow", "date(20190101-20191231) text(snow)");
        row("month", "snow February 2020", "date(20200201-20200229) text(snow)");
        row("day", "2020-02-03", "date(20200203-20200203)");
        row("next year", "2027", "date(20270101-20271231)");
        row("too late", "2028", "text(2028)");
        row("too early", "1899 map", "text(1899 map)");
        row("short number", "route 66", "text(route 66)");
        row("german month", QStringLiteral("M\u00e4rz 2020"), "date(20200301-20200331)", "de_DE");
        row("english month in german", "March 2020", "date(20200301-20200331)", "de_DE");
        row("spanish month", "junio de 2021", "date(20210601-20210630)", "es_ES");
        row("japanese month", QStringLiteral("2021\u5e746\u6708"), "date(20210601-20210630)", "ja_JP");
        row("quoted", "\"green market\" Ben", "person(Ben Ode) words(green market)");
        row("quoted number and name", "\"ben 2019\"", "words(ben 2019)");
        row("curly quotes", QStringLiteral("\u201cexit\u201d door"), "words(exit) text(door)");
        row("open quote", "\"exit door", "text(\"exit door)");
        row("empty quotes", "\" \"", "");
        row("quotes part names", "anna \"x\" berg", "person(Anna Berg|Anna Lind) words(x) text(berg)");
        row("nothing", "   ", "");
    }
    void searchReadsWhatWasTyped() {
        QFETCH(QString, typed);
        QFETCH(QString, expected);
        QFETCH(QString, locale);
        const QStringList names{"Anna Berg", "Anna Lind", "Ben Ode", "Dr. Kay", QStringLiteral("\u82b1\u5b50")};
        QCOMPARE(described(parseSearch(typed, {}, names, QLocale(locale), 2026)), expected);
    }

    void searchAddsToTheChipsAndKeepsPlainWords() {
        const QStringList names{"Ben Ode", "Rose"};
        const QLocale en(QLocale::English);
        const auto first = parseSearch("Ben 2019", {}, names, en, 2026);
        // A new date replaces the old one; the same person isn't added twice.
        const auto second = parseSearch("ben 2020 snow", first.chips, names, en, 2026);
        QCOMPARE(described(second), QString("date(20200101-20201231) person(Ben Ode) text(snow)"));
        // Names inside one another: the longest, and what is left of it is nobody else.
        const QStringList nested{"Maria", "Anna Maria", QStringLiteral("\u592a\u90ce"), QStringLiteral("\u5c71\u7530\u592a\u90ce")};
        const auto read = [&](const QString &typed) { return described(parseSearch(typed, {}, nested, en, 2026)); };
        QCOMPARE(read(QStringLiteral("\u5c71\u7530\u592a\u90ce\u306e\u5199\u771f")),
                 QStringLiteral("person(\u5c71\u7530\u592a\u90ce) text(\u306e\u5199\u771f)"));
        QCOMPARE(read(QStringLiteral("\u592a\u90ce\u3068\u5c71\u7530\u592a\u90ce")),
                 QStringLiteral("person(\u592a\u90ce) person(\u5c71\u7530\u592a\u90ce)"));
        QCOMPARE(read("Anna Maria at sea"), QString("person(Anna Maria) text(at sea)"));
        QCOMPARE(read("maria and anna maria"), QString("person(Anna Maria) person(Maria)"));
        // Words turned back into text describe the picture, also where they'd be a name or a year.
        QCOMPARE(described(parseSearch("rose garden", {}, names, en, 2026)), QString("person(Rose) text(garden)"));
        QCOMPARE(described(parseSearch("rose garden", {}, names, en, 2026, {"rose"})), QString("text(rose garden)"));
        QCOMPARE(described(parseSearch("rose Rose", {}, names, en, 2026, {"rose"})), QString("person(Rose) text(rose)"));
    }

    // #566: places, albums, kinds and cameras, and words that can be several of these.
    static chitra::SearchNames everyName() {
        using Chip = chitra::SearchChip;
        chitra::SearchNames names;
        for (const char *person : {"Rose Carter", "Ben Okafor", "Japan Jones"})
            names.addPerson(person);
        names.addPerson(QStringLiteral("\u82b1\u5b50"));
        names.add({"Japan"}, {Chip::Place, "Japan", {}, {}, 0, 0, 7});
        names.add({"Georgia"}, {Chip::Place, "Georgia", {}, {}, 0, 0, 8});
        names.add({"Georgia"}, {Chip::Place, "Georgia, United States", {}, {}, 0, 0, 9});
        names.add({QStringLiteral("C\u00f4te d\u2019Azur"), "cote d'azur"}, {Chip::Place, QStringLiteral("C\u00f4te d\u2019Azur"), {}, {}, 0, 0, 10});
        names.add({"Japan"}, {Chip::Album, "Japan", {}, {"a1"}});
        names.add({"Japan Trip 2024"}, {Chip::Album, "Japan Trip 2024", {}, {"a2"}});
        names.add({"Kyoto & Nara"}, {Chip::Album, "Kyoto & Nara", {}, {"a3"}});
        names.add({"Beach"}, {Chip::Album, "Beach", {}, {"a4"}});
        names.add({"beach"}, {Chip::Album, "beach", {}, {"a5"}});
        names.add({"2019"}, {Chip::Album, "2019", {}, {"a6"}});
        names.add({"..."}, {Chip::Album, "...", {}, {"a7"}});
        names.add({QStringLiteral("\u30d3\u30c7\u30aa"), "Videos", "Video"}, {Chip::MediaType, "Videos", {}, {}, 0, 0, chitra::MediaVideo});
        names.add({"Bildschirmfotos", "Screenshots"}, {Chip::MediaType, "Bildschirmfotos", {}, {}, 0, 0, chitra::MediaScreenshot});
        names.add({"Favoris", "Favorites", "favourites"}, {Chip::MediaType, "Favorites", {}, {}, 0, 0, Chip::kFavorites});
        names.add({"PowerShot 9", "Canon PowerShot 9"}, {Chip::Camera, "PowerShot 9", {}, {"Canon PowerShot 9"}});
        return names;
    }

    // Each piece of the line, and the part it turns: "0:person(Rose Carter) text(garden)".
    static QString pieces(const chitra::SearchReading &reading) {
        QStringList out;
        for (const chitra::SearchReading::Piece &piece : reading.pieces) {
            const QString what = piece.chip ? described({{*piece.chip}, {}}) : described({{}, piece.text});
            out << (piece.part < 0 ? what : QString::number(piece.part) + ':' + what);
        }
        return out.join(' ');
    }

    void searchReadsNamesOfEveryKind_data() {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("expected");
        QTest::newRow("in the order typed") << "rose garden georgia 2024"
            << "0:person(Rose Carter) text(garden) 1:place(Georgia) 2:date(20240101-20241231)";
        QTest::newRow("person before place") << "japan" << "0:person(Japan Jones)";
        QTest::newRow("longest first") << "rose japan trip 2024" << "0:person(Rose Carter) 1:album(a2)";
        QTest::newRow("date before album") << "2019" << "0:date(20190101-20191231)";
        QTest::newRow("album when a date is there") << "2020-05-01 2019" << "0:date(20200501-20200501) 1:album(a6)";
        QTest::newRow("accents and apostrophes") << QStringLiteral("COTE D'AZUR sunset") << QStringLiteral("0:place(C\u00f4te d\u2019Azur) text(sunset)");
        QTest::newRow("punctuation in a name") << "kyoto & nara, videos" << "0:album(a3) 1:kind(Videos)";
        QTest::newRow("only punctuation") << "... , !" << "text(... , !)";
        QTest::newRow("albums of one title") << "BEACH" << "0:album(a4|a5)";
        QTest::newRow("another language's kind") << "bildschirmfotos favoris" << "0:kind(Bildschirmfotos) 1:kind(Favorites)";
        QTest::newRow("English besides it") << "screenshots favourites" << "0:kind(Bildschirmfotos) 1:kind(Favorites)";
        QTest::newRow("camera") << "canon powershot 9 dog" << "0:camera(PowerShot 9) text(dog)";
        QTest::newRow("part of a name") << "powershot beaches geo" << "text(powershot beaches geo)";
        QTest::newRow("joining words") << "ben and rose in georgia" << "0:person(Ben Okafor) 1:person(Rose Carter) 2:place(Georgia)";
        QTest::newRow("quoted") << "\"japan\" beach \"exit\" dog" << "words(japan) 0:album(a4|a5) words(exit) text(dog)";
        QTest::newRow("one description") << "old georgia houses" << "text(old houses) 0:place(Georgia)";
        // #929: by their shape, whatever files there are.
        for (const char *name : {"IMG_1234", "img_1234.heic", "DSC01234", "dscf1234", "P1010001", "20240101_123456", "IMG-20240101-WA0001",
                                 "_MG_0001", "sunset.jpg", "portrait.jxl", "layers.psd", "A1B2C3D4-0000-4000-8000-000000000001.MOV"})
            QTest::newRow(name) << name << QStringLiteral("0:file(%1)").arg(QLatin1String(name));
        QTest::newRow("file name among words") << "rose IMG_1234, IMG_1235 2024"
            << "0:person(Rose Carter) 1:file(IMG_1234) 2:file(IMG_1235) 3:date(20240101-20241231)";
        // One with spaces, or with a name in it, is quoted, and has its ending.
        QTest::newRow("quoted file name") << QStringLiteral("rose \"Screenshot 2015.png\" \"\u82b1\u5b50.jpg\" \"IMG_1234\"")
            << QStringLiteral("0:person(Rose Carter) file(Screenshot 2015.png) file(\u82b1\u5b50.jpg) words(IMG_1234)");
        for (const char *words : {"nye2019", "nye-2019", "covid2020", "route 66", "iphone15", "e.g. cats", "jpg", "mp3 player", "f1 car", "snake_case", "b52s"})
            QTest::newRow(words) << words << QStringLiteral("text(%1)").arg(QLatin1String(words));
        QTest::newRow("unspaced scripts") << QStringLiteral("\u82b1\u5b50\u306e\u30d3\u30c7\u30aa")
            << QStringLiteral("0:person(\u82b1\u5b50) 1:kind(Videos)");
    }
    void searchReadsNamesOfEveryKind() {
        QFETCH(QString, typed);
        QFETCH(QString, expected);
        const auto reading = chitra::readSearch(typed, {}, everyName(), QLocale(QLocale::English), QDate(2026, 7, 1));
        QCOMPARE(pieces(reading), expected);
        // What the line shows is what is searched for.
        for (const chitra::SearchReading::Piece &piece : reading.pieces) {
            QVERIFY(piece.chip ? std::any_of(reading.query.chips.cbegin(), reading.query.chips.cend(),
                                             [&](const chitra::SearchChip &chip) { return chip.sameAs(*piece.chip); })
                               : piece.text == reading.query.text);
        }
    }

    void searchReadingsTurnToThePlainWord() {
        const chitra::SearchNames names = everyName();
        QVector<chitra::SearchTurn> turns;
        const auto read = [&](const QString &typed) { return chitra::readSearch(typed, {}, names, QLocale(QLocale::English), QDate(2026, 7, 1), turns); };
        const auto turn = [&](const QString &typed, int part) {
            turns = read(typed).turned(part, turns);
            return pieces(read(typed));
        };
        QCOMPARE(pieces(read("rose japan")), QString("0:person(Rose Carter) 1:person(Japan Jones)"));
        QCOMPARE(turn("rose japan", 1), QString("0:person(Rose Carter) 1:place(Japan)"));
        QCOMPARE(turn("rose japan", 1), QString("0:person(Rose Carter) 1:album(a1)"));
        QCOMPARE(pieces(read("rose japan gate")), QString("0:person(Rose Carter) 1:album(a1) text(gate)")); // also with more typed
        QCOMPARE(turn("rose japan gate", 1), QString("0:person(Rose Carter) 1:text(japan gate)"));
        QCOMPARE(turn("rose japan gate", 0), QString("1:text(rose japan gate)"));
        QCOMPARE(turn("rose japan gate", 1), QString("0:text(rose gate) 1:person(Japan Jones)")); // and around
        QCOMPARE(turn("rose japan gate", 0), QString("0:person(Rose Carter) 1:person(Japan Jones) text(gate)"));
        QVERIFY(turns.isEmpty());

        // A whole run becomes words: none of it is somebody else.
        QCOMPARE(turn("rose carter", 0), QString("0:text(rose carter)"));
        turns.clear();
        // The one that was turned, not another like it.
        QCOMPARE(turn("rose carter rose", 1), QString("0:person(Rose Carter) 1:text(rose)"));
        turns.clear();
        // Two places of one name.
        QCOMPARE(turn("georgia", 0), QString("0:place(Georgia, United States)"));
        QCOMPARE(turn("georgia", 0), QString("0:text(georgia)"));
        turns.clear();
        QCOMPARE(turn("IMG_1234", 0), QString("0:text(IMG_1234)"));
        QCOMPARE(turn("IMG_1234", 0), QString("0:file(IMG_1234)"));
        turns.clear();
        // A year that became a word leaves room for another date.
        QCOMPARE(turn("2024 2025", 0), QString("0:text(2024) 1:date(20250101-20251231)"));
        turns.clear();

        // Towns (#744) and single-word albums stay plain text in visual descriptions,
        // read as chips in place/album context or standalone, and toggle cleanly with one turn.
        chitra::SearchNames withTowns = names;
        withTowns.add({"Marina"}, {chitra::SearchChip::Place, "Marina", {}, {"Marina"}, 0, 0, chitra::SearchChip::kTown});
        withTowns.add({"Mountain View"}, {chitra::SearchChip::Place, "Mountain View", {}, {"Mountain View"}, 0, 0, chitra::SearchChip::kTown});
        const auto readT = [&](const QString &typed) { return chitra::readSearch(typed, {}, withTowns, QLocale(QLocale::English), QDate(2026, 7, 1), turns); };
        const auto turnT = [&](const QString &typed, int part) {
            turns = readT(typed).turned(part, turns);
            return pieces(readT(typed));
        };
        QCOMPARE(pieces(readT("boats at the marina")), QString("text(boats at the) 0:place(Marina)"));
        QCOMPARE(pieces(readT("marina sunset")), QString("0:text(marina sunset)"));
        QCOMPARE(pieces(readT("mountain view sunset")), QString("0:text(mountain view sunset)"));
        QCOMPARE(pieces(readT("sunset in mountain view")), QString("text(sunset in) 0:place(Mountain View)"));
        QCOMPARE(pieces(readT("marina trip")), QString("0:place(Marina) text(trip)"));
        QCOMPARE(pieces(readT("marina")), QString("0:place(Marina)"));
        QCOMPARE(pieces(readT("marina 2024")), QString("0:place(Marina) 1:date(20240101-20241231)"));
        // One turn flips a plain-by-default town into a Place chip, and a second turn returns cleanly to plain.
        QCOMPARE(turnT("marina sunset", 0), QString("0:place(Marina) text(sunset)"));
        QCOMPARE(turnT("marina sunset", 0), QString("0:text(marina sunset)"));
        QVERIFY(turns.isEmpty());
        // Preposition + phrase end ("to" included), quoted chips, travel word, and standalone all activate the town chip.
        QCOMPARE(pieces(readT("sunset in marina, 2024")), QString("text(sunset in) 0:place(Marina) 1:date(20240101-20241231)"));
        QCOMPARE(pieces(readT("trip to marina")), QString("text(trip to) 0:place(Marina)"));
        QCOMPARE(pieces(readT("near marina")), QString("0:place(Marina)"));
        QCOMPARE(pieces(readT("around marina")), QString("0:place(Marina)"));
        QCOMPARE(pieces(readT("to marina")), QString("0:place(Marina)"));
        QCOMPARE(pieces(readT("marina \"boats\"")), QString("0:place(Marina) words(boats)"));
        // Adjacent unresolved towns do not create false phrase boundaries for each other.
        withTowns.add({"Orange"}, {chitra::SearchChip::Place, "Orange", {}, {"Orange"}, 0, 0, chitra::SearchChip::kTown});
        QCOMPARE(pieces(readT("boats at marina orange")), QString("1:text(boats at marina orange)"));
        QCOMPARE(turnT("boats at marina orange", 0), QString("1:text(boats at orange) 0:place(Marina)"));
        turns.clear();
        // Turning one town to plain does not alter another town's default chip reading.
        QCOMPARE(pieces(readT("marina mountain view")), QString("0:place(Marina) 1:place(Mountain View)"));
        QCOMPARE(turnT("marina mountain view", 0), QString("0:text(marina) 1:place(Mountain View)"));
        QCOMPARE(turnT("marina mountain view", 0), QString("0:place(Marina) 1:place(Mountain View)"));
        QVERIFY(turns.isEmpty());
        // Even with an explicit plain turn on a plain-by-default town, the next turn still activates the Place chip.
        turns << chitra::SearchTurn{"marina", 0, true, {}};
        QCOMPARE(turnT("marina sunset", 0), QString("0:place(Marina) text(sunset)"));
        turns.clear();
    }

    // #566: found by the catalog alone or with a description, whatever else the index would rank higher.
    void backendSearchByNamesFiltersTheCatalog() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 10, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto id = [&](int row) { return rows[row].id.toUtf8(); };
        const auto in = [&](std::initializer_list<int> which) {
            QByteArrayList list;
            for (const int row : which)
                list << '\'' + id(row) + '\'';
            return '(' + list.join(',') + ')';
        };
        const QByteArray member = "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', ";
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE asset_id IN " + in({0, 1, 2}) + ";" // Tokyo
            "UPDATE assets SET latitude = 45.42, longitude = -75.7 WHERE asset_id IN " + in({3, 4}) + ";"     // Ottawa
            "UPDATE assets SET latitude = -33.45, longitude = -70.67, is_hidden = 1 WHERE asset_id = '" + id(9) + "';" // Santiago
            "UPDATE assets SET is_favorite = 1 WHERE asset_id IN " + in({1, 5}) + ";"
            "UPDATE assets SET media_kinds = 128 WHERE asset_id IN " + in({2, 6}) + ";"
            "UPDATE assets SET media_kinds = 129 WHERE asset_id = '" + id(7) + "';" // a video too
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a1', 'album', 'Trip'), "
            "('icloud', 'a2', 'album', 'trip'), ('icloud', 'a3', 'album', 'Best of'), ('icloud', 'f', 'folder', 'Travel'), "
            "('icloud_shared', 'x', 'shared', 'Neighbors');"
            + member + "'a1', '" + id(0) + "');" + member + "'a1', '" + id(3) + "');" + member + "'a2', '" + id(8) + "');"
            + member + "'a2', '" + id(3) + "');" + member + "'a3', '" + id(3) + "');" + member + "'a3', '" + id(6) + "');"
            "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) VALUES "
            "('icloud', '" + id(1) + "', 'Canon', 'PowerShot 9'), ('icloud', '" + id(4) + "', 'Canon', 'PowerShot 9 X');"
            "UPDATE masters SET filename = 'IMG_1234.HEIC' WHERE master_id IN ('m-" + id(1) + "', 'm-" + id(6) + "', 'm-" + id(9) + "');" // 9 is hidden
            "UPDATE masters SET filename = 'IMG_12345.JPG' WHERE master_id = 'm-" + id(2) + "';"
            "UPDATE masters SET filename = 'img_1234(1).jpg' WHERE master_id = 'm-" + id(3) + "';"));
        SearchWorker worker(opts.dataDir);
        QStringList all;
        for (const int row : {9, 8, 7, 6, 5, 4, 3, 2, 1, 0}) // oldest first
            all << rows[row].id;
        worker.find(all, QList<double>(10, 0.2));
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 9, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto find = [&](const QString &words) {
            backend.leaveSearch();
            search->run(words);
            if (!QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs))
                return QString("still running");
            QStringList found;
            for (int i = 0; i < backend.rowModel()->totalAssets(); ++i)
                found << QString::number(all.size() - 1 - all.indexOf(backend.rowModel()->compositeKeyAt(i).section('|', 1)));
            return found.join(' ') + (search->problem().isEmpty() ? "" : " " + search->problem());
        };
        QCOMPARE(find("japan"), QString("0 1 2"));
        QCOMPARE(find("trip"), QString("0 3 8")); // both albums of that name, each photo once
        QCOMPARE(find("trip best of"), QString("3"));
        QCOMPARE(find("trip canada"), QString("3"));
        QCOMPARE(find("screenshots"), QString("2 6 7"));
        QCOMPARE(find("screenshots videos"), QString("7"));
        QCOMPARE(find("favourites"), QString("1 5"));
        QCOMPARE(find("favorites in Japan"), QString("1"));
        // With the whole library in memory, whose days alone answer a search for dates.
        QCOMPARE(find("2025 favorites"), QString("1"));
        QCOMPARE(find("2025 screenshots"), QString("2"));
        QCOMPARE(find("2025"), QString("0 1 2"));
        QCOMPARE(find("PowerShot 9"), QString("1")); // not the PowerShot 9 X
        QCOMPARE(find("canon powershot 9 x canada"), QString("4"));
        QCOMPARE(find("2025-01-01 japan"), QString("2"));
        QCOMPARE(find("img_1234"), QString("1 3 6")); // #929
        QCOMPARE(find("IMG_1234.heic"), QString("1 6"));
        QCOMPARE(find("IMG_1234.heic japan"), QString("1"));
        QCOMPARE(find("IMG_1234.heic IMG_12345"), QString("1 2 6"));
        QCOMPARE(find("IMG_123"), QString());
        QCOMPARE(worker.asked().size(), 0); // the catalog knows

        QCOMPARE(find("dogs japan"), QString("2 1 0")); // in the order of the index
        QCOMPARE(find("trip dogs"), QString("8 3 0"));
        QCOMPARE(find("screenshots dogs"), QString("7 6 2"));
        QCOMPARE(find("powershot 9 dogs"), QString("1"));
        QCOMPARE(find("IMG_1234.HEIC dogs"), QString("6 1"));
        QCOMPARE(find("\"exit\" canada"), QString("3 4"));
        QCOMPARE(find("\"exit\" trip best of"), QString("3"));
        // Not names here: a folder, a Shared Album, and a place where only a hidden photo is from.
        for (const char *words : {"travel", "neighbors", "chile"}) {
            QVERIFY(!find(words).isEmpty());
            QCOMPARE(search->text(), QString(words));
        }

        // An album made meanwhile can be typed once the app has heard of it.
        QVERIFY(execSql(dbPath, "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a4', 'album', 'Picnic');" + member + "'a4', '" + id(5) + "');"));
        search->catalogChanged();
        search->read("picnic");
        QTRY_COMPARE(search->reading().value(0).toMap().value("kind").toString(), QString("album"));
        QCOMPARE(find("picnic"), QString("5"));
    }

    // #916: another search typed before the chips of the one that runs are in the field: they don't come later, among its
    // words. One without chips has nothing to bring, and goes on.
    void startingOverStopsChipsOnTheirWay() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 3, 1)));
        SearchWorker worker(opts.dataDir);
        worker.find({});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 3, kWorkerMs);
        chitra::SearchController *search = backend.search();
        search->run("dogs"); // the names are read by the end of it
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        backend.leaveSearch();

        search->run("2025");
        QVERIFY(search->isRunning() && search->chips().isEmpty());
        search->startOver();
        QVERIFY(!search->isRunning());
        QTest::qWait(200);
        QCOMPARE(search->chips(), QVariantList());
        QVERIFY(backend.activeView() != "search");

        search->run("cats");
        search->startOver();
        QVERIFY(search->isRunning());
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(search->text(), QString("cats"));
    }

    // #914: a country, a group or a major city that no photo is in is named; what is found stays as it was.
    void searchNamesThePlaceNoPhotoIsIn() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 3, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE asset_id != '" + rows[2].id.toUtf8() + "';"));
        SearchWorker worker(opts.dataDir);
        const QStringList ranked{rows[1].id, rows[2].id, rows[0].id};
        worker.find(ranked, {0.3, 0.25, 0.2});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 3, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto ran = [&] { return QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs); };
        const auto found = [&] {
            QStringList ids;
            for (int i = 0; i < backend.rowModel()->totalAssets(); ++i)
                ids << backend.rowModel()->compositeKeyAt(i).section('|', 1);
            return ids;
        };
        const auto absent = [&](const QString &words) {
            backend.leaveSearch();
            search->run(words);
            return ran() ? search->absentPlace() : QString("still running");
        };
        const QString zurich = QString::fromUtf8("Zürich");
        QCOMPARE(absent("zurich"), zurich);
        QCOMPARE(search->text(), QString("zurich"));
        QCOMPARE(found(), ranked);
        QCOMPARE(absent("beach in zurich"), zurich);
        QCOMPARE(found(), ranked);
        QCOMPARE(absent("zurich trip"), zurich);
        QCOMPARE(absent("switzerland"), QString("Switzerland"));
        QCOMPARE(absent("europe"), QString("Europe"));
        QCOMPARE(absent("new-zealand"), QString("New Zealand"));
        QCOMPARE(absent("america"), QString("Americas")); // not the country, as a search for it is read
        for (const char *typed : {"zurich:", "(zurich)", "in zurich\u3002"})
            QCOMPARE(absent(QString::fromUtf8(typed)), zurich);
        QCOMPARE(absent("sunset in the netherlands, at night"), QString("Netherlands"));
        // Words, states, smaller towns, and a name that nothing introduces.
        for (const char *words : {"sunset", "rivers", "texas", "bavaria", "orange", "winterthur", "beach zurich", "zurich beach"}) {
            QCOMPARE(absent(words), QString());
            QCOMPARE(found(), ranked);
        }
        // A place with photos is a chip, and turned back into words it has them still.
        QCOMPARE(absent("japan"), QString());
        QCOMPARE(search->chips().size(), 1);
        const QString typed = search->takeLastChipAsText();
        search->run(typed);
        QVERIFY(ran());
        QCOMPARE(search->text(), QString("japan"));
        QCOMPARE(search->absentPlace(), QString());

        // Without any result, too.
        worker.find({});
        QCOMPARE(absent("zurich"), zurich);
        QCOMPARE(found(), QStringList());

        // A sync brought some, and the search shown runs again before the names are read again.
        worker.find(ranked, {0.3, 0.25, 0.2});
        QCOMPARE(absent("switzerland"), QString("Switzerland"));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 46.95, longitude = 7.45;"));
        search->rerun();
        QVERIFY(ran());
        QCOMPARE(search->text(), QString("switzerland"));
        QCOMPARE(search->absentPlace(), QString());
        QCOMPARE(search->problem(), QString());
        QCOMPARE(found(), ranked); // the photos are there, and the search didn't fail over them
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 35.68, longitude = 139.69;"));

        // Photos only near a city, here over the border from it: plain words, with the chip a turn away.
        QCOMPARE(absent("geneva"), QString("Geneva"));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 46.194, longitude = 6.236;"));
        search->catalogChanged();
        worker.find(ranked, {0.3, 0.25, 0.2});
        QCOMPARE(absent("geneva"), QString()); // before any town is named, too
        QVERIFY(execSql(dbPath, "INSERT INTO asset_towns SELECT rowid, latitude, longitude, 'Annemasse' FROM assets;"));
        search->catalogChanged();
        worker.find(ranked, {0.3, 0.25, 0.2});
        QCOMPARE(absent("geneva"), QString());
        QCOMPARE(search->text(), QString("geneva"));
        QCOMPARE(search->chips().size(), 0);

        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 47.37, longitude = 8.54;"));
        search->catalogChanged();
        worker.find(ranked, {0.3, 0.25, 0.2});
        QCOMPARE(absent("zurich"), QString());
        QCOMPARE(search->chips().value(0).toMap().value("label").toString(), zurich);
    }

    // The towns of the whole library are only counted for their order: how all of its photos look isn't read for that.
    void theOrderOfTownsReadsNoLooks() {
        QTemporaryDir dir;
        const auto rows = syncRows("s", QDate(2025, 1, 3), 4, 1);
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 36.974, longitude = -122.030;"
                                "INSERT INTO asset_towns SELECT rowid, latitude, longitude, 'Santa Cruz' FROM assets;"
                                "UPDATE asset_towns SET town = 'Santiago' WHERE asset_row = 1;"));
        SearchWorker worker(dir.path());
        worker.look(rows[0].id, 10);
        chitra::SearchNames names;
        for (const char *town : {"Santa Cruz", "Santiago"})
            names.add({town}, {chitra::SearchChip::Place, town, {}, {town}, 0, 0, chitra::SearchChip::kTown});
        SqlWork work;
        chitra::SearchSuggestions shelf({dir.path(), dir.path(), false});
        shelf.setNames(std::make_shared<chitra::SearchNames>(names));
        shelf.setChips({chitra::dateChip(20250101, 20250103, QLocale("en"))});
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
        constexpr const char *kLooks = "look, place, focus_x, focus_y FROM face_photos";
        QVERIFY(work.runs(kLooks) > 0);
        shelf.setTyped("san");
        QTRY_VERIFY_WITH_TIMEOUT(!shelf.towns().isEmpty() && !shelf.isCounting(), kWorkerMs);
        QCOMPARE(work.runs(kLooks), 1); // for the pictures of those of the chips
    }

    // #819: a town or an album costs what it holds, and the cameras one pass, not a look at every photo: SQLite has no
    // statistics to go by.
    void searchReadsWhatItFindsNotTheLibrary() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        constexpr int kPhotos = 5000;
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), kPhotos / 10, 10)));
        // Five photos in the town and in the album; the others in ten towns and ten albums.
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET latitude = 36.974, longitude = -122.030;"
            "INSERT INTO asset_towns SELECT rowid, latitude, longitude, iif(rowid % 1000 = 0, 'Small', 'Town ' || (rowid % 10)) FROM assets;"
            "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT source_id, iif(rowid % 1000 = 0, 'small', 'a' || (rowid % 10)), asset_id FROM assets;"
            "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) SELECT source_id, asset_id, 'Canon', 'R' || (rowid % 3) FROM assets;"));
        SqlWork work;
        chitra::query::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto none = [] { return false; };
        chitra::query::Filters town, album, both;
        town.towns = both.towns = QStringList{"Small"};
        album.albums = both.albums = {{"small"}};
        for (const auto &filters : {town, album, both}) {
            work.steps();
            QCOMPARE(catalog.match(filters, none, &error).photos.size(), 5);
            const qint64 match = work.steps();
            QVERIFY2(match > 0 && match < kPhotos / 5, qPrintable(QString::number(match)));
            QCOMPARE(catalog.shelf(filters, nullptr, {}, chitra::query::ShelfPlaces::Towns, false, none, &error).total, 5);
            const qint64 shelf = work.steps();
            QVERIFY2(shelf > 0 && shelf < kPhotos / 5, qPrintable(QString::number(shelf)));
        }
        // Near a town or two (#894): what is there.
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 34.6, longitude = -120.1 WHERE rowid % 1000 = 1;"));
        chitra::query::Filters near;
        near.around = {{"One", 34.5, -120.1, 1}};
        for (int towns = 1; towns <= 2; ++towns) {
            work.steps();
            QCOMPARE(catalog.find(near, nullptr, {}, 100, none, &error).nearby.photos.size(), 5);
            const qint64 steps = work.steps();
            QVERIFY2(steps > 0 && steps < kPhotos / 5, qPrintable(QString::number(steps)));
            near.around << chitra::MapTown{"Two", 34.7, -118.0, 1};
        }
        QCOMPARE(catalog.names(&error).cameras.size(), 3);
        const qint64 cameras = work.steps("asset_details"); // 8 a photo; 18 with each one's row
        QVERIFY2(cameras > 0 && cameras < 12 * kPhotos, qPrintable(QString::number(cameras)));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    // #819: a town or an album with each other filter: the photos of both, in the grid's order.
    void townsAndAlbumsGoWithEveryFilter() {
        using Filters = chitra::query::Filters;
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 300, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE rowid % 5 IN (1, 2);"
            "UPDATE assets SET latitude = 36.974, longitude = -122.030 WHERE rowid % 5 = 3;"
            "UPDATE assets SET latitude = 45.42, longitude = -75.7 WHERE rowid % 5 = 4;"
            "INSERT INTO asset_towns SELECT rowid, latitude, longitude, CASE rowid % 5 WHEN 3 THEN 'Santa Cruz' WHEN 4 THEN 'Ottawa' ELSE 'Tokyo' END "
            "FROM assets WHERE latitude IS NOT NULL;"
            "UPDATE assets SET latitude = 48.857, longitude = 2.352 WHERE rowid % 25 = 3;" // moved since it was named
            "UPDATE assets SET is_favorite = rowid % 3 = 0, media_kinds = CASE rowid % 7 WHEN 0 THEN 1 WHEN 1 THEN 128 ELSE 0 END, "
            "is_hidden = rowid % 31 = 0, is_deleted = rowid % 37 = 0, zone_name = iif(rowid % 2, 'SharedSync-1', 'PrimarySync');"
            "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model, lens_model) "
            "SELECT source_id, asset_id, iif(rowid % 4, 'Canon', ''), 'R' || (rowid % 2), 'L' || (rowid % 3) FROM assets;"
            "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a1', 'album', 'One'), ('icloud', 'a2', 'album', 'Two'), "
            "('icloud', 'a3', 'album', 'Three');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', 'a1', asset_id FROM assets WHERE rowid % 4 != 0;"
            "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', 'a2', asset_id FROM assets WHERE rowid % 3 != 0;"
            "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', 'a3', asset_id FROM assets WHERE rowid % 6 = 0;"
            "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud_shared', 'a1', asset_id FROM assets;" // another source's
            "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        QStringList ids;
        for (const SyncRow &row : rows)
            ids << row.id;
        SearchWorker worker(opts.dataDir);
        worker.find(ids);
        worker.people({{"p1", int(ids.size())}}); // in every photo
        QString error;
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QVERIFY2(catalog.open(&error), qPrintable(error));
        chitra::IndexReader index(opts.dataDir);
        QVERIFY(index.open(false));
        const auto names = catalog.names(&error).places;
        const auto japan = std::find_if(names.cbegin(), names.cend(), [](const auto &place) { return place.label == "Japan"; });
        QVERIFY(japan != names.cend());

        // The photos of each chip, by a plain query of its own.
        const auto members = [&](const QByteArray &sql) {
            QSet<QString> out;
            sqlite3 *db = nullptr;
            sqlite3_stmt *found = nullptr;
            if (sqlite3_open_v2(dbPath.toUtf8().constData(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
                && sqlite3_prepare_v2(db, sql.constData(), -1, &found, nullptr) == SQLITE_OK) {
                while (sqlite3_step(found) == SQLITE_ROW)
                    out.insert(QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(found, 0))));
            }
            sqlite3_finalize(found);
            sqlite3_close(db);
            return out;
        };
        const auto town = [&](const QByteArray &towns) {
            return members("SELECT a.asset_id FROM assets a, asset_towns t WHERE t.asset_row = a.rowid AND t.latitude = a.latitude "
                           "AND t.longitude = a.longitude AND t.town IN (" + towns + ")");
        };
        const auto album = [&](const QByteArray &albums) {
            return members("SELECT asset_id FROM album_assets WHERE source_id = 'icloud' AND album_id IN (" + albums + ")");
        };
        struct Chip {
            const char *name;
            QStringList towns;
            QVector<QStringList> albums;
            QSet<QString> inTowns, inAlbums;
        };
        const QVector<Chip> chips{
            {"a town", {"Santa Cruz"}, {}, town("'Santa Cruz'"), {}},
            {"towns", {"Ottawa", "Nowhere", "Santa Cruz", "Ottawa"}, {}, town("'Santa Cruz', 'Ottawa'"), {}},
            {"an album", {}, {{"a1"}}, {}, album("'a1'")},
            {"albums that share a title", {}, {{"a1", "a3", "a1", "none"}}, {}, album("'a1', 'a3'")},
            {"two albums", {}, {{"a1"}, {"a2"}}, {}, album("'a1'") & album("'a2'")},
            {"a town and an album", {"Tokyo"}, {{"a2"}}, town("'Tokyo'"), album("'a2'")},
            {"a town and two albums", {"Tokyo"}, {{"a2"}, {"a1"}}, town("'Tokyo'"), album("'a1'") & album("'a2'")},
        };
        struct Other {
            const char *name;
            std::function<void(Filters &)> set;
            bool place = false; // any of the places will do, a town too
        };
        const QVector<Other> others{
            {"nothing", [](Filters &) {}},
            {"from", [](Filters &f) { f.from = QDate(2024, 9, 1); }},
            {"to", [](Filters &f) { f.to = QDate(2024, 9, 1); }},
            {"album", [](Filters &f) { f.album = "Two"; }},
            {"photos", [](Filters &f) { f.kind = "photo"; }},
            {"videos", [](Filters &f) { f.kind = "video"; }},
            {"favorites", [](Filters &f) { f.favorite = true; }},
            {"camera", [](Filters &f) { f.camera = "canon"; }},
            {"lens", [](Filters &f) { f.lens = "l1"; }},
            {"place", [](Filters &f) { f.places = QStringList{"Canada"}; }, true},
            {"near", [](Filters &f) { f.near = chitra::query::LatLon{48.857, 2.352}; }, true},
            {"region", [&](Filters &f) { f.regions = {japan->region}; }, true},
            {"no location", [](Filters &f) { f.noLocation = true; }},
            {"Shared Library", [](Filters &f) { f.library = chitra::Library::Shared; }},
            {"Personal Library", [](Filters &f) { f.library = chitra::Library::Personal; }},
            {"media kind", [](Filters &f) { f.mediaKinds = {chitra::MediaScreenshot}; }},
            {"whole camera", [](Filters &f) { f.cameras = QStringList{"Canon R1"}; }},
            {"camera without a make", [](Filters &f) { f.cameras = QStringList{" R0"}; }},
            {"around", [&](Filters &f) { f.aroundMs = rows[200].captureMs; f.windowMs = 60LL * 86400000; }},
            {"without one", [&](Filters &f) { f.excludeId = rows[50].id; }},
        };
        const auto find = [&](const Filters &filters, bool ranked) {
            chitra::query::IndexSearch ben;
            ben.people = {{"p1"}};
            const auto matches = ranked ? catalog.match(filters, index, ben, std::numeric_limits<int>::max(), &error)
                                        : catalog.match(filters, [] { return false; }, &error);
            QStringList out;
            for (const auto &photo : matches.photos)
                out << photo.id;
            return out;
        };
        const QStringList library = find({}, false);
        int some = 0;
        for (const bool ranked : {false, true}) {
            for (const Other &other : others) {
                Filters filters;
                other.set(filters);
                const QStringList alone = find(filters, ranked);
                const QSet<QString> without(alone.cbegin(), alone.cend());
                QVERIFY2(!alone.isEmpty() && error.isEmpty(), other.name);
                for (const Chip &chip : chips) {
                    filters.towns = chip.towns;
                    filters.albums = chip.albums;
                    QStringList expected;
                    for (const QString &id : library) {
                        const bool placed = chip.towns.isEmpty() || chip.inTowns.contains(id);
                        const bool allowed = other.place && !chip.towns.isEmpty() ? placed || without.contains(id)
                                                                                  : placed && without.contains(id);
                        if (allowed && (chip.albums.isEmpty() || chip.inAlbums.contains(id)))
                            expected << id;
                    }
                    const QStringList found = find(filters, ranked);
                    QVERIFY2(found == expected && error.isEmpty(),
                             qPrintable(QStringLiteral("%1 with %2%3: %4 found, %5 expected. %6").arg(chip.name, other.name, ranked ? ", ranked" : "")
                                            .arg(found.size()).arg(expected.size()).arg(error)));
                    some += !expected.isEmpty();
                }
            }
        }
        QVERIFY(some > 200); // of 280: a town has no photo without a location, for one
    }

    // #819: a camera is a name while one can see a photo of it, with or without a make.
    void camerasAreThoseOfPhotosOneCanSee() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 9, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QByteArray sql;
        const auto took = [&](int row, const char *make, const char *model, const char *also = "") {
            const QByteArray id = '\'' + rows[row].id.toUtf8() + '\'';
            sql += QByteArray("INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) VALUES ('icloud', ") + id
                + ", '" + make + "', '" + model + "');";
            if (*also)
                sql += QByteArray("UPDATE assets SET ") + also + " = 1 WHERE asset_id = " + id + ';';
        };
        took(0, "Canon", "R6", "is_deleted"); took(1, "Canon", "R6", "is_hidden"); took(2, "Canon", "R6"); // the last is seen
        took(3, "Gone", "D1", "is_deleted"); took(4, "Gone", "H1", "is_hidden");
        took(5, "", "R6"); took(6, "canon", "R6"); took(7, "Canon", ""); took(8, "\xc3\x89lan", "R6");
        QVERIFY(execSql(dbPath, sql
            + "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) VALUES ('icloud', 'no such photo', 'Gone', 'N1'), "
              "('icloud_shared', '" + rows[2].id.toUtf8() + "', 'Shared', 'S1');"));
        chitra::query::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        QStringList cameras;
        for (const auto &camera : catalog.names(&error).cameras)
            cameras << camera.make + '/' + camera.model;
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(cameras, (QStringList{"/R6", "Canon/R6", "canon/R6", QStringLiteral("Élan/R6")}));
    }

    // #566: a place can be typed when a photo of the library is there, whatever is next to it.
    void searchNamesThePlacesOfTheLibrary() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 5, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto at = [&](int row, const char *latitude, const char *longitude) {
            return QByteArray("UPDATE assets SET latitude = ") + latitude + ", longitude = " + longitude + " WHERE asset_id = '"
                + rows[row].id.toUtf8() + "';";
        };
        QVERIFY(execSql(dbPath,
            at(0, "47.552", "7.642") + at(1, "47.552", "7.648") // some hundred metres apart, across a border
            + at(2, "41.72", "44.83")    // Tbilisi
            + at(3, "33.75", "-84.39")   // Atlanta
            + at(4, "-33.45", "-70.67")  // Santiago, in a Shared Album
            + "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared Albums');"
              "UPDATE assets SET source_id = 'icloud_shared' WHERE asset_id = '" + rows[4].id.toUtf8() + "';"));
        chitra::query::Catalog catalog(dir.path(), dir.filePath("cache"));
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const chitra::query::Names found = catalog.names(&error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QHash<QString, QStringList> places;
        for (const auto &place : found.places)
            places.insert(place.label, place.names);
        const QStringList labels = places.keys();
        for (const char *there : {"Switzerland", "Germany", "Georgia", "Georgia, United States", "United States"})
            QVERIFY2(labels.contains(there), qPrintable(labels.join('|') + " lacks " + there));
        QVERIFY2(!labels.contains("Chile"), qPrintable(labels.join('|')));

        // What the line calls a place can be typed.
        chitra::SearchNames names;
        for (const auto &place : found.places)
            names.add(place.names, {chitra::SearchChip::Place, place.label, {}, {place.key}, 0, 0, place.region});
        const auto reading = chitra::readSearch("Georgia, United States", {}, names, QLocale("en"), QDate(2025, 7, 1), {});
        QCOMPARE(reading.query.chips.size(), 1);
        QCOMPARE(reading.query.chips.first().label, QString("Georgia, United States"));
    }

    // #910: a continent, a part of one and a nation of a country are places too, of the photos in their countries or states
    // and no others.
    void groupsOfPlacesAreSearchedFor() {
        QTemporaryDir dir;
        chitra::Backend::Options opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 9, 1);
        QVERIFY(QDir().mkpath(opts.dataDir) && seedICloudCatalog(dbPath, rows));
        // Paris, London, Zürich, Istanbul, Edinburgh, New York, Toronto, Bangkok; the last nowhere.
        const double spots[][2] = {{48.857, 2.352}, {51.507, -0.128}, {47.377, 8.541}, {41.013, 28.955}, {55.953, -3.188},
                                   {40.713, -74.006}, {43.653, -79.383}, {13.756, 100.502}};
        QByteArray sql;
        for (int row = 0; row < 8; ++row)
            sql += "UPDATE assets SET latitude = " + QByteArray::number(spots[row][0]) + ", longitude = " + QByteArray::number(spots[row][1])
                + " WHERE asset_id = '" + rows[row].id.toUtf8() + "';";
        QVERIFY(execSql(dbPath, sql));
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 9, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto finds = [&](const QString &text) {
            backend.leaveSearch();
            search->run(text);
            if (!QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs))
                return QString("still running");
            QStringList chips, found;
            for (const QVariant &chip : search->chips())
                chips << chip.toMap().value("label").toString();
            for (int i = 0; i < backend.rowModel()->totalAssets(); ++i) {
                const QString id = backend.rowModel()->compositeKeyAt(i).section('|', 1);
                found << QString::number(std::find_if(rows.cbegin(), rows.cend(), [&](const SyncRow &row) { return row.id == id; }) - rows.cbegin());
            }
            return chips.join('+') + ": " + found.join(' ');
        };
        QCOMPARE(finds("europe"), QString("Europe: 0 1 2 4"));
        QCOMPARE(finds("Western Europe"), QString("Western Europe: 0 2"));
        QCOMPARE(finds("england"), QString("England: 1"));
        QCOMPARE(finds("in scotland"), QString("Scotland: 4"));
        QCOMPARE(finds("asia"), QString("Asia: 3 7"));
        QCOMPARE(finds("southeast asia 2024"), QString("Southeast Asia+2024: 7"));
        QCOMPARE(finds("england or france"), QString("England+France: 0 1"));
        QCOMPARE(finds("zurich"), QString::fromUtf8("Zürich: 2")); // the canton
        QCOMPARE(finds("the americas"), QString("Americas: 5 6"));
        // All of the Americas first, then the United States.
        QCOMPARE(finds("america"), QString("Americas: 5 6"));

        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        QStringList groups;
        chitra::SearchNames names;
        for (const auto &place : catalog.names(&error).places) {
            names.add(place.names, {chitra::SearchChip::Place, place.label, {}, {place.key}, 0, 0, place.region});
            if (!place.members.isEmpty())
                groups << place.label;
        }
        QVERIFY(groups.contains("Europe") && !groups.contains("Africa") && !groups.contains("Wales"));
        const auto america = chitra::readSearch("america", {}, names, QLocale("en"), QDate(2025, 7, 1), {});
        QCOMPARE(america.parts.size(), 1);
        QCOMPARE(america.parts[0].meanings.size(), 2);
        QCOMPARE(america.parts[0].meanings[1].label, QString("United States"));
    }

    // #744: a photo is named after the town the info panel names it by, once, and again only when it moves or the map
    // changes; a photo that is gone, or has no location now, loses its name.
    void townNamesNamePhotosAsTheInfoPanelDoes() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("t", QDate(2025, 1, 3), 7, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto id = [&](int row) { return rows[row].id; };
        const auto at = [&](int row, double lat, double lon) {
            return QStringLiteral("UPDATE assets SET latitude = %1, longitude = %2 WHERE asset_id = '%3';").arg(lat).arg(lon).arg(id(row)).toUtf8();
        };
        // Synthetic spots near two towns of the offline map, one far from any town, one without a location.
        const QVector<QPair<double, double>> spots{{36.974, -122.030}, {36.97, -122.02}, {36.600, -121.894}, {36.61, -121.90},
                                                    {38.0, -116.0}, {}, {48.857, 2.352}};
        QByteArray sql;
        for (int row = 0; row < spots.size(); ++row) {
            if (row != 5)
                sql += at(row, spots[row].first, spots[row].second);
        }
        QVERIFY(execSql(dbPath, sql + "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + id(6).toUtf8() + "';"));
        chitra::Basemap basemap;
        const auto fill = [&] { return chitra::townnames::fill(dbPath, basemap, [] { return false; }); };

        chitra::townnames::Pass pass = fill();
        QVERIFY2(pass.error.isEmpty(), qPrintable(pass.error));
        QVERIFY(pass.remapped); // the first
        QCOMPARE(pass.named, 6);
        QHash<QString, QString> towns = townsIn(dbPath);
        // Each as the info panel names it, where that is a town; none where it is a state.
        for (int row = 0; row < spots.size(); ++row) {
            if (row == 5)
                continue;
            const auto [lat, lon] = spots[row];
            QCOMPARE(towns.value(id(row), "missing"), basemap.nearestTownName(lat, lon));
            if (!towns.value(id(row)).isEmpty())
                QCOMPARE(towns.value(id(row)), basemap.nearestPlaceName(lat, lon));
        }
        QCOMPARE(towns.value(id(0)), QString("Santa Cruz"));
        QCOMPARE(towns.value(id(2)), QString("Monterey"));
        QCOMPARE(towns.value(id(4)), QString()); // named after the state
        QCOMPARE(basemap.nearestPlaceName(38.0, -116.0), QString("Nevada"));
        QVERIFY(!towns.contains(id(5)));
        QCOMPARE(towns.value(id(6)), QString("Paris")); // hidden, and named for when it is shown again

        pass = fill(); // nothing to do
        QVERIFY(pass.error.isEmpty() && !pass.remapped);
        QCOMPARE(pass.named + pass.removed, 0);

        QVERIFY(execSql(dbPath, at(1, 36.60, -121.89))); // moved
        pass = fill();
        QCOMPARE(pass.named, 1);
        QCOMPARE(townsIn(dbPath).value(id(1)), QString("Monterey"));

        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = NULL, longitude = NULL WHERE asset_id = '" + id(3).toUtf8() + "';"
                                "DELETE FROM assets WHERE asset_id = '" + id(0).toUtf8() + "';"));
        pass = fill();
        QCOMPARE(pass.removed, 2);
        QCOMPARE(pass.named, 0);
        towns = townsIn(dbPath);
        QCOMPARE(QStringList(towns.keys()).size(), 4);
        QVERIFY(!towns.contains(id(0)) && !towns.contains(id(3)));

        // Another map: every name goes, and each photo is named again. A pass told to stop changes nothing.
        QVERIFY(execSql(dbPath, "UPDATE asset_towns_map SET digest = 'an older map';"));
        pass = chitra::townnames::fill(dbPath, basemap, [] { return true; });
        QVERIFY(pass.stopped);
        QCOMPARE(townsIn(dbPath), towns);
        pass = fill();
        QVERIFY(pass.remapped);
        QCOMPARE(pass.removed, 4);
        QCOMPARE(pass.named, 4);
        QCOMPARE(townsIn(dbPath), towns);
        QCOMPARE(fill().named, 0);

        // Deleted in iCloud: the sync keeps its row, and its name goes; it isn't named again, nor named once moved.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + id(1).toUtf8() + "';" + at(2, 48.857, 2.352)
                                + "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + id(2).toUtf8() + "';"));
        pass = fill();
        QCOMPARE(pass.removed, 2);
        QCOMPARE(pass.named, 0);
        QVERIFY(!townsIn(dbPath).contains(id(1)) && !townsIn(dbPath).contains(id(2)));
        pass = fill();
        QCOMPARE(pass.named + pass.removed, 0);
    }

    // #818: a pass goes over the library once, not once for each 2,000 photos it names, and reads the rows of the
    // photos with a location only.
    void townNamesReadTheLibraryOnce() {
        const auto pagesFor = [](int photos, int located) -> qint64 {
            QTemporaryDir dir;
            const QString dbPath = dir.filePath("catalog.db");
            const QByteArray place = "i % " + QByteArray::number(photos / located) + " = 0";
            if (!seedICloudCatalog(dbPath, {})
                || !execSql(dbPath, "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < "
                                    + QByteArray::number(photos)
                                    + ") INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                      "local_day, added_epoch_ms, is_favorite, is_hidden, is_deleted, latitude, longitude) "
                                      "SELECT 'icloud', printf('p%05d', i), 'PrimarySync', '', i, 20250103, i, 0, 0, 0, "
                                      "CASE WHEN " + place + " THEN 36.97 + (i % 100) * 0.0001 END, "
                                      "CASE WHEN " + place + " THEN -122.03 END FROM n;"))
                return -1;
            chitra::Basemap basemap;
            PageReadCounter pages;
            const chitra::townnames::Pass pass = chitra::townnames::fill(dbPath, basemap, [] { return false; });
            return pass.error.isEmpty() && pass.named == located ? pages.take() : -1;
        };
        // Twice the photos, about twice the work. Sorting the library for each chunk made it over three times.
        const qint64 small = pagesFor(6000, 6000);
        const qint64 large = pagesFor(12000, 12000);
        QVERIFY(small > 0 && large > 0);
        QVERIFY2(large < small * 5 / 2, qPrintable(QStringLiteral("%1 pages read, then %2").arg(small).arg(large)));
        // The same few photos with a location in a library twenty times as large: nothing like twenty times the work.
        const qint64 few = pagesFor(2000, 50);
        const qint64 sparse = pagesFor(40000, 50);
        QVERIFY(few > 0 && sparse > 0);
        QVERIFY2(sparse < few * 3 / 2, qPrintable(QStringLiteral("%1 pages read, then %2").arg(few).arg(sparse)));
    }

    // #744: a photo that moves while a pass is naming it isn't given the name of where it was; the next pass names it.
    void townNamesLeaveAMovedPhotoForTheNextPass() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("t", QDate(2025, 1, 3), 2, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 36.974, longitude = -122.030;"));
        chitra::Basemap basemap;
        // Asked whether to stop between its steps, so last between naming and writing: the photo has moved again each time.
        int asked = 0;
        const QString moved = rows[1].id;
        chitra::townnames::Pass pass = chitra::townnames::fill(dbPath, basemap, [&] {
            execSql(dbPath, QStringLiteral("UPDATE assets SET latitude = %1, longitude = -121.894 WHERE asset_id = '%2';")
                                .arg(36.6 + 0.001 * ++asked).arg(moved).toUtf8());
            return false;
        });
        QVERIFY2(pass.error.isEmpty(), qPrintable(pass.error));
        QCOMPARE(pass.named, 1);
        QVERIFY(!townsIn(dbPath).contains(moved));
        pass = chitra::townnames::fill(dbPath, basemap, [] { return false; });
        QCOMPARE(pass.named, 1);
        QCOMPARE(townsIn(dbPath).value(moved), QString("Monterey"));
    }

    // #744: the app names the towns of photos once the catalog is open, and again after a sync changed it.
    void townNamesFollowTheSync() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 36.974, longitude = -122.030 WHERE asset_id = '" + rows[0].id.toUtf8() + "';"));
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        opts.autoStartICloud = true;
        opts.nameTowns = true;
        QVERIFY(!opts.syncExecutable.isEmpty());
        chitra::Backend backend(opts, nullptr);
        backend.townNames()->setDelay(0);
        QTRY_COMPARE_WITH_TIMEOUT(townsIn(dbPath), (QHash<QString, QString>{{rows[0].id, "Santa Cruz"}}), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        QVERIFY(write(dir.filePath("batch-1.sql"), "UPDATE assets SET latitude = 36.600, longitude = -121.894 WHERE asset_id = '"
                                                       + rows[1].id.toUtf8() + "';"));
        backend.refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(townsIn(dbPath).value(rows[1].id), QString("Monterey"), kWorkerMs);
    }

    // #744: a town photos are named after is a place in the field. Its chip finds the photos the info panel names
    // after it, and two places mean either one.
    void searchReadsTheTownsOfPhotosAsPlaces() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 8, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto at = [&](int row, const char *latitude, const char *longitude) {
            return QByteArray("UPDATE assets SET latitude = ") + latitude + ", longitude = " + longitude + " WHERE asset_id = '"
                + rows[row].id.toUtf8() + "';";
        };
        QVERIFY(execSql(dbPath,
            at(0, "36.974", "-122.030") + at(1, "36.97", "-122.02") + at(2, "37.0", "-122.06") // Santa Cruz
            + at(3, "36.600", "-121.894") + at(4, "36.61", "-121.90")                         // Monterey
            + at(5, "48.857", "2.352")                                                       // Paris, France
            + at(6, "41.72", "44.83") + "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + rows[6].id.toUtf8() + "';")); // Tbilisi
        QStringList all;
        for (int row = rows.size() - 1; row >= 0; --row) // oldest first
            all << rows[row].id;
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 7, kWorkerMs);
        chitra::TownNames *towns = backend.townNames();
        towns->setDelay(0);
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(towns->isIdle() && catalogRows(dbPath, "asset_towns") == 7, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto find = [&](const QString &words) {
            backend.leaveSearch();
            search->run(words);
            if (!QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs))
                return QString("still running");
            QStringList found;
            for (int i = 0; i < backend.rowModel()->totalAssets(); ++i) {
                if (i == backend.rowModel()->snapshot()->ownCount())
                    found << "|"; // and those taken around it (#894)
                found << QString::number(all.size() - 1 - all.indexOf(backend.rowModel()->compositeKeyAt(i).section('|', 1)));
            }
            return found.join(' ');
        };
        const auto read = [&](const QString &typed) {
            search->read(typed);
            QStringList out;
            if (QTest::qWaitFor([&] { return !search->reading().isEmpty(); }, kWorkerMs)) {
                for (const QVariant &piece : search->reading())
                    out << piece.toMap().value("kind").toString() + '=' + piece.toMap().value("label").toString();
            }
            search->stopReading();
            return out.join(' ');
        };
        QCOMPARE(read("santa cruz"), QString("place=Santa Cruz"));
        QCOMPARE(read("monterey"), QString("place=Monterey"));
        QCOMPARE(find("santa cruz"), QString("0 1 2"));
        QCOMPARE(find("monterey santa cruz"), QString("0 1 2 3 4"));
        QCOMPARE(find("monterey france"), QString("3 4 5")); // a town and a country: either, as two places
        QCOMPARE(find("paris"), QString("5"));
        // Not towns of the library: only a hidden photo is from there, or none.
        QCOMPARE(read("tbilisi"), QString("text=tbilisi"));
        QCOMPARE(read("atlanta"), QString("text=atlanta"));

        // A photo that moved is the old town's no more, and the new one's once it is named again.
        QVERIFY(execSql(dbPath, at(4, "36.98", "-122.03")));
        QCOMPARE(find("monterey"), QString("3"));
        QCOMPARE(find("santa cruz"), QString("0 1 2 | 4"));
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(towns->isIdle(), kWorkerMs);
        QCOMPARE(find("santa cruz"), QString("0 1 2 4"));
    }

    // #744: the shelf counts the towns once something is typed, and lists those with a word that starts with it in the
    // whole library's order, whatever the chips (Q63), with the photos of the chips.
    void shelfTownsKeepTheWholeLibrarysOrder() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("o", QDate(2025, 1, 3), 8, 1); // Jan 3, 2, 1, then 2024
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QByteArray sql;
        const auto at = [&](int row, const char *latitude, const char *longitude) {
            sql += QByteArray("UPDATE assets SET latitude = ") + latitude + ", longitude = " + longitude + " WHERE asset_id = '"
                + rows[row].id.toUtf8() + "';";
        };
        at(0, "37.335", "-121.89"); at(1, "37.33", "-121.88"); at(6, "37.34", "-121.89");          // San Jose: 2 in 2025
        at(2, "36.974", "-122.030"); at(3, "36.97", "-122.02"); at(4, "37.0", "-122.06"); at(5, "36.98", "-122.03"); // Santa Cruz
        QVERIFY(execSql(dbPath, sql)); // and one without a location
        chitra::Basemap basemap;
        const chitra::townnames::Pass pass = chitra::townnames::fill(dbPath, basemap, [] { return false; });
        QVERIFY2(pass.error.isEmpty(), qPrintable(pass.error));
        QCOMPARE(townsIn(dbPath).value(rows[0].id), QString("San Jose"));

        chitra::SearchSuggestions shelf({dir.path(), dir.path(), false});
        QSignalSpy logged(&shelf, &chitra::SearchSuggestions::logged);
        auto names = std::make_shared<chitra::SearchNames>(); // those the field reads: a town it can't isn't offered
        for (const QString &town : {QStringLiteral("San Jose"), QStringLiteral("Santa Cruz")})
            names->add({town}, {chitra::SearchChip::Place, town, {}, {town}, 0, 0, chitra::SearchChip::kTown});
        // Typed, and counted, before the names are here: the towns come with them.
        QSignalSpy counted(&shelf, &chitra::SearchSuggestions::changed);
        shelf.setTyped("san");
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(!counted.isEmpty(), kWorkerMs);
        QVERIFY(!shelf.isReady()); // without the names
        shelf.setNames(names);
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady(), kWorkerMs);
        const auto towns = [&] {
            QStringList out;
            for (const QVariant &town : shelf.towns())
                out << town.toMap().value("town").toString() + ' ' + town.toMap().value("photos").toString();
            return out.join(", ");
        };
        QTRY_COMPARE_WITH_TIMEOUT(towns(), QString("Santa Cruz 4, San Jose 3"), kWorkerMs);
        shelf.setTyped("");
        QCOMPARE(towns(), QString()); // nothing typed
        shelf.setTyped("SAN");
        QCOMPARE(towns(), QString("Santa Cruz 4, San Jose 3"));
        shelf.setTyped("jos");
        QCOMPARE(towns(), QString("San Jose 3")); // any word of the name, from what is counted
        shelf.setTyped("ose");
        QCOMPARE(towns(), QString());

        shelf.setTyped("san,"); // as the shelf reads what is typed: no town's
        QCOMPARE(towns(), QString());

        // In 2025 San Jose has more photos, and stays second. The tiles of the last count stay until the new one is
        // here, not gone from under the pointer meanwhile.
        shelf.setTyped("sa");
        QCOMPARE(towns(), QString("Santa Cruz 4, San Jose 3"));
        QStringList shown;
        connect(&shelf, &chitra::SearchSuggestions::townsChanged, &shelf, [&] { shown << towns(); });
        shelf.setChips({chitra::dateChip(20250101, 20251231, QLocale("en"))});
        QTRY_COMPARE_WITH_TIMEOUT(towns(), QString("Santa Cruz 1, San Jose 2"), kWorkerMs);
        QCOMPARE(shown, QStringList{"Santa Cruz 1, San Jose 2"});
        QCOMPARE(shelf.towns().value(1).toMap().value("id").toInt(), chitra::SearchChip::kTown);
        QVERIFY(logged.isEmpty());

        // Removing the library takes them too.
        shelf.forgetLibrary();
        QCOMPARE(towns(), QString());
        QCOMPARE(shown.last(), QString());
    }

    // #744: a town with the name of a country or state the library has says where it is, as two places that share a
    // name do; the others go by their names.
    void townsWithAPlacesNameSayWhereTheyAre() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("w", QDate(2025, 1, 3), 2, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE asset_id = '" + rows[0].id.toUtf8()
                                    + "'; UPDATE assets SET latitude = 36.974, longitude = -122.030 WHERE asset_id = '"
                                    + rows[1].id.toUtf8() + "';"));
        chitra::Basemap basemap;
        QVERIFY(chitra::townnames::fill(dbPath, basemap, [] { return false; }).error.isEmpty());
        // The name of a photo that is gone, read first: it says nothing of where the town's photos are.
        QVERIFY(execSql(dbPath, "INSERT INTO asset_towns (asset_row, latitude, longitude, town) VALUES (0, 36.974, -122.030, 'Tokyo');"));
        chitra::query::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const chitra::query::Names names = catalog.names(&error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QStringList places, towns;
        for (const auto &place : names.places)
            places << place.label;
        for (const auto &town : names.towns)
            towns << town.name + '=' + town.label;
        places.sort();
        towns.sort();
        QCOMPARE(places, (QStringList{"Americas", "Asia", "California", "East Asia", "Japan", "North America", "Tokyo", "United States"}));
        // In Tokyo, which has the name too: by its country.
        QCOMPARE(towns, (QStringList{"Santa Cruz=Santa Cruz", "Tokyo=Tokyo, Japan"}));
    }

    // #910: a hyphen in a name can be typed as a space, and the other way around.
    void hyphensAndSpacesAreAlikeInNames() {
        using Chip = chitra::SearchChip;
        chitra::SearchNames names;
        names.addPerson("Jean-Luc Moreau");
        names.add({"Saint-Tropez"}, {Chip::Place, "Saint-Tropez", {}, {"Saint-Tropez"}, 0, 0, Chip::kTown});
        names.add({"Hong Kong"}, {Chip::Place, "Hong Kong", {}, {"Hong Kong"}, 0, 0, 7});
        const auto labels = [&](const QString &typed) {
            QStringList out;
            const auto reading = chitra::readSearch(typed, {}, names, QLocale("en"), QDate(2025, 7, 1), {});
            for (const Chip &chip : reading.query.chips)
                out << chip.label;
            if (!reading.query.text.isEmpty())
                out << '"' + reading.query.text + '"';
            return out.join(", ");
        };
        for (const char *typed : {"saint-tropez", "saint tropez", "Saint Tropez,"})
            QCOMPARE(labels(typed), QString("Saint-Tropez"));
        QCOMPARE(labels("hong-kong"), QString("Hong Kong"));
        QCOMPARE(labels("jean luc"), QString("Jean-Luc"));
        QCOMPARE(labels("jean-luc"), QString("Jean-Luc"));
        QCOMPARE(labels("jean luc moreau"), QString("Jean-Luc Moreau"));
        QCOMPARE(labels("saint"), QString("\"saint\""));
        QVERIFY(names.anyStarts("tropez") && !names.anyStarts("ropez"));
    }

    // #744: a recent search with a town brings the town back, by its name; and where a state has a town's name, the
    // state is read first and the town is the other reading.
    void townChipsAreRememberedAndComeAfterRegions() {
        QTemporaryDir dir;
        using Chip = chitra::SearchChip;
        const Chip town{Chip::Place, "Santa Cruz", "santa cruz", {"Santa Cruz"}, 0, 0, Chip::kTown};
        {
            chitra::SearchSuggestions shelf({dir.path(), dir.path(), false});
            QSignalSpy loaded(&shelf, &chitra::SearchSuggestions::recentsChanged);
            QVERIFY(loaded.wait(kWorkerMs));
            shelf.remember({{town, chitra::dateChip(20250101, 20251231, QLocale())}, {}}, {});
        }
        chitra::SearchSuggestions again({dir.path(), dir.path(), false});
        QTRY_VERIFY_WITH_TIMEOUT(again.recent(0), kWorkerMs);
        QVERIFY(again.recent(0)->query.chips.value(0).sameAs(town));

        chitra::SearchNames names;
        names.add({"Georgia"}, {Chip::Place, "Georgia", {}, {"Georgia"}, 0, 0, 7});
        names.add({"Georgia"}, {Chip::Place, "Georgia", {}, {"Georgia"}, 0, 0, Chip::kTown});
        const chitra::SearchReading reading = chitra::readSearch("georgia", {}, names, QLocale("en"), QDate(2025, 7, 1), {});
        QCOMPARE(reading.query.chips.value(0).id, 7);
        QCOMPARE(reading.parts.value(0).meanings.size(), 2);
        QCOMPARE(reading.parts.value(0).meanings.value(1).id, Chip::kTown);
        QVERIFY(names.place(7));
        QVERIFY(!names.place(Chip::kTown)); // no tile of the shelf's countries and states
    }

    // #566: Enter before the names are here waits for those the catalog has by then.
    void searchWaitsForTheNamesOfNow() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 1, 1)));
        chitra::SearchController search({dir.path(), dir.filePath("cache"), false});
        search.run("picnic");
        QThread::msleep(200); // they are read by now, and wait for the event loop
        QVERIFY(execSql(dbPath, "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a1', 'album', 'Picnic');"));
        search.catalogChanged();
        QTRY_COMPARE_WITH_TIMEOUT(search.chips().value(0).toMap().value("kind").toString(), QString("album"), kWorkerMs);
        QCOMPARE(search.text(), QString());

        // A name with other letters in it is found in a run of characters, whatever their case.
        chitra::SearchNames names;
        names.add({QStringLiteral("京都Trip")}, {chitra::SearchChip::Album, QStringLiteral("京都Trip"), {}, {"a2"}});
        const auto query = chitra::readSearch(QStringLiteral("京都tripの写真"), {}, names, QLocale("ja"), QDate(2025, 7, 1), {}).query;
        QCOMPARE(query.chips.size(), 1);
        QCOMPARE(query.chips.first().names, QStringList{"a2"});
    }

    // #566: a keystroke is read from memory: there is no catalog left to read, and nothing is started.
    void searchReadsKeystrokesFromMemory() {
        QTemporaryDir dir;
        const QString dataDir = dir.filePath("data");
        QVERIFY(QDir().mkpath(dataDir));
        const QString dbPath = QDir(dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 1, 1)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Rose Carter');"
                                "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a1', 'album', 'Rose');"));
        SearchWorker worker(dataDir);
        chitra::SearchController search({dataDir, dir.filePath("cache"), false});
        const auto read = [&] {
            QStringList out;
            for (const QVariant &piece : search.reading())
                out << piece.toMap().value("kind").toString() + '=' + piece.toMap().value("label").toString();
            return out.join(' ');
        };
        search.read("ros");
        QVERIFY(search.reading().isEmpty()); // no guess before the names are here
        QTRY_COMPARE(read(), QString("text=ros"));
        // What changes while names are read is read after them, without another keystroke.
        search.catalogChanged();
        search.read("pic");
        QThread::msleep(200); // they are read by now, and wait for the event loop
        QVERIFY(execSql(dbPath, "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'a2', 'album', 'Picnic');"));
        search.catalogChanged();
        search.read("picnic");
        QTRY_COMPARE(read(), QString("album=Picnic"));
        QVERIFY(QDir(dataDir).removeRecursively());
        PageReadCounter pages;
        const QString typed = "rose garden 2019";
        for (int i = 1; i <= typed.size(); ++i) {
            search.read(typed.left(i));
            QCOMPARE(read(), i < 4 ? "text=" + typed.left(i)
                     : i < 6 ? QString("person=Rose Carter")
                     : i < 16 ? "person=Rose Carter text=" + typed.left(i).mid(5).simplified()
                              : QString("person=Rose Carter text=garden date=2019"));
        }
        QVERIFY(search.turn(0));
        QCOMPARE(read(), QString("album=Rose text=garden date=2019"));
        QVERIFY(search.turn(0));
        QCOMPARE(read(), QString("text=rose garden date=2019"));
        QCOMPARE(pages.take(), 0);
        QVERIFY(search.findChildren<QProcess *>().isEmpty());
        QCOMPARE(worker.asked().size(), 0);
    }

    // A search is a view: its photos in its order, one step of history, and Escape goes back to
    // the very row.
    void backendSearchShowsRankedPhotosAndGoesBack() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDate today(2026, 6, 1);
        opts.today = [&today] { return today; };
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 3, 15), 500, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 2500, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto shown = [&] {
            QStringList ids;
            for (int i = 0; i < model->totalAssets(); ++i)
                ids << model->compositeKeyAt(i).section('|', 1);
            return ids;
        };

        backend.setFocusedIndex(1501);
        const int topRow = model->rowForAssetIndex(1500);
        backend.noteViewportTop(topRow, 2024, 5);
        const chitra::SnapshotPtr library = model->snapshot();

        // Nothing changes until the answer is here.
        const QStringList found{rows[2000].id, rows[3].id, "gone", rows[900].id};
        worker.find(found);
        worker.hold(true);
        QSignalSpy viewChanged(&backend, &chitra::Backend::viewChanged);
        search->run("  dogs  playing ");
        QVERIFY(search->isRunning());
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QCOMPARE(worker.asked().first(), QString("describe dogs playing"));
        QCOMPARE(viewChanged.count(), 0);
        QCOMPARE(model->snapshot(), library);
        QCOMPARE(backend.gridGranularity(), QString("days"));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(shown(), QStringList({rows[2000].id, rows[3].id, rows[900].id}));
        QVERIFY(!search->isRunning());
        QVERIFY(search->isRanked() && !search->isCapped());
        QCOMPARE(search->text(), QString("dogs playing"));
        QCOMPARE(search->problem(), QString());

        // No days in a ranked list, and nothing to switch; the user's choice stays.
        QCOMPARE(backend.gridGranularity(), QString("all"));
        QCOMPARE(model->rowCount(), 1);
        QVERIFY(model->yearBuckets().isEmpty()); // no timeline rail
        backend.setGridGranularity("years");
        QCOMPARE(backend.gridGranularity(), QString("all"));

        // The viewer steps in that order.
        backend.openViewer(0);
        backend.stepViewer(1);
        QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), "icloud|" + rows[3].id);
        backend.closeViewer();
        QCOMPARE(backend.activeView(), QString("search"));

        // A catalog update keeps the order, and drops a photo deleted since.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + rows[3].id.toUtf8() + "';"));
        today = today.addDays(1); // the catalog is read again
        backend.refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList({rows[2000].id, rows[900].id}), kWorkerMs);
        QCOMPARE(backend.gridGranularity(), QString("all"));

        worker.find({rows[42].id});
        search->run("cats");
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList{rows[42].id}, kWorkerMs);

        // Back at once, without reading the library again, to the same row and photo.
        QSignalSpy position(&backend, &chitra::Backend::navigationPositionRequested);
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 2500);
        QCOMPARE(position.count(), 1);
        QVERIFY(std::abs(position.first().first().toInt() - topRow) <= 1);
        QCOMPARE(backend.focusedIndex(), 1501);
        QCOMPARE(backend.gridGranularity(), QString("days"));
        QVERIFY(search->chips().isEmpty() && search->text().isEmpty());
        // It then catches up on what changed meanwhile.
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 2499, kWorkerMs);
        QVERIFY(!backend.canGoBack());
        backend.goForward();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), QStringList({rows[2000].id, rows[900].id}), kWorkerMs); // as it was when the photo was opened
        QCOMPARE(search->text(), QString("dogs playing"));
        backend.goBack();
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 2499, kWorkerMs);
        QCOMPARE(backend.activeView(), QString("all"));
    }

    // #475: a description shows only the photos that score as matches; other searches aren't cut.
    void backendSearchByDescriptionHasAScoreFloor() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 250, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Anna Berg');"));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 250, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto shown = [&] {
            QStringList ids;
            for (int i = 0; i < model->totalAssets(); ++i)
                ids << model->compositeKeyAt(i).section('|', 1);
            return ids;
        };
        const auto run = [&](const QString &words) {
            backend.leaveSearch(); // a new search: without the chips of the last one
            search->run(words);
            return QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs);
        };

        const QStringList found{rows[7].id, rows[3].id, rows[9].id, rows[1].id, rows[5].id};
        worker.find(found, {0.15, 0.1, 0.09, 0.0899, 0.01});
        QVERIFY(run("dogs"));
        QCOMPARE(shown(), found.mid(0, 3));
        QVERIFY(!search->isCapped());

        // Text in photos is found by the words, whatever the score, and without starting anything (#559).
        const qsizetype asked = worker.asked().size();
        QVERIFY(run("\"exit\""));
        QCOMPARE(model->totalAssets(), 5);
        QCOMPARE(worker.asked().size(), asked);
        QVERIFY(run("\"nowhere\""));
        QCOMPARE(model->totalAssets(), 0);
        QCOMPARE(search->problem(), QString());

        // With a description too, those are ordered by it and none is hidden (#552), person or not.
        QVERIFY(run("\"exit\" dogs"));
        QCOMPARE(worker.asked().last(), QString("describe dogs"));
        QCOMPARE(shown(), found);
        QVERIFY(!search->isCapped());
        worker.faces("p1", {found[4], found[1], found[3], found[0], rows[200].id});
        const QStringList ofAnna{found[0], found[1], found[3], found[4]};
        QVERIFY(run("Anna \"exit\" dogs"));
        QCOMPARE(shown(), ofAnna);
        // A person can be in thousands: the floor stays.
        QVERIFY(run("Anna dogs"));
        QCOMPARE(worker.asked().last(), QString("describe dogs"));
        QCOMPARE(shown(), ofAnna.mid(0, 2));

        worker.find(found, {0.0899, 0.05, 0.04, 0.02, 0.01});
        QVERIFY(run("unicorns"));
        QCOMPARE(backend.activeView(), QString("search"));
        QCOMPARE(model->totalAssets(), 0);
        QCOMPARE(search->problem(), QString());

        // Rare words in a photo's text bring it over the floor, and count only without quotes around them (#594).
        QVERIFY(execSql(QDir(opts.dataDir).filePath("index.db"),
                        "UPDATE ocr_text SET text = 'zephyrine quillon' WHERE rowid = 2;"
                        "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 12000) "
                        "INSERT INTO embeddings (source_id, asset_id, image_key, vector) SELECT 'icloud', 'gone' || i, 0, x'0000003c00000000' FROM n;"));
        QVERIFY(run("zephyrine quillon"));
        QCOMPARE(shown(), QStringList{found[1]});
        QVERIFY(run("zephyrine"));
        QCOMPARE(shown(), QStringList());

        // More matches than are shown: still capped. As many ranked photos but fewer matches: not.
        QStringList many;
        for (int i = 0; i < 250; ++i)
            many << rows[i].id;
        worker.find(many, QList<double>(250, 0.1));
        QVERIFY(run("sky"));
        QCOMPARE(model->totalAssets(), 200);
        QVERIFY(search->isCapped());
        worker.find(many, QList<double>(150, 0.1) + QList<double>(100, 0.08));
        QVERIFY(run("sea"));
        QCOMPARE(model->totalAssets(), 150);
        QVERIFY(!search->isCapped());
        // More hold the text than are shown, all below the floor: the best of them.
        worker.find(many, QList<double>(250, 0.05));
        QVERIFY(run("\"exit\" sea"));
        QCOMPARE(shown(), many.mid(0, 200));
        QVERIFY(search->isCapped());
        worker.faces("p1", many);
        QVERIFY(run("Anna \"exit\" sea"));
        QCOMPARE(shown(), many.mid(0, 200));
        QVERIFY(search->isCapped());
    }

    // #664: a description with a place leaves out the photos without a location; the search says how many match, and
    // lists them in the place's stead.
    void backendSearchOffersPhotosWithoutALocation() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 10, 1); // a day each, newest first
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto id = [&](int row) { return rows[row].id; };
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE asset_id IN ('" + id(0).toUtf8() + "', '" + id(1).toUtf8()
            + "', '" + id(2).toUtf8() + "');" // Tokyo; the others have no location
            "INSERT INTO asset_towns (asset_row, latitude, longitude, town) "
            "SELECT rowid, latitude, longitude, 'Tokyo' FROM assets WHERE latitude IS NOT NULL;"
            "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Anna Berg');"));
        SearchWorker worker(opts.dataDir);
        // Without a location: 3, 5, 4 and 6 match; 7 is below the floor, and 8 isn't found at all.
        worker.find({id(3), id(0), id(5), id(1), id(4), id(6), id(2), id(7)}, {0.5, 0.4, 0.3, 0.2, 0.15, 0.1, 0.095, 0.05});
        worker.faces("p1", {id(4), id(0), id(3), id(7)});
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 10, kWorkerMs);
        chitra::SearchController *search = backend.search();
        QSignalSpy changed(search, &chitra::SearchController::resultChanged);
        const auto shown = [&] {
            QStringList ids;
            for (int i = 0; i < model->totalAssets(); ++i)
                ids << model->compositeKeyAt(i).section('|', 1);
            return ids;
        };
        const auto ended = [&] { return QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs); };
        const auto run = [&](const QString &words) {
            backend.leaveSearch();
            search->run(words);
            return ended();
        };
        const auto chips = [&] {
            QStringList out;
            for (const QVariant &chip : search->chips())
                out << chip.toMap().value("kind").toString() + ' ' + chip.toMap().value("label").toString();
            return out.join(", ");
        };

        QVERIFY(run("dogs japan"));
        QCOMPARE(shown(), QStringList({id(0), id(1), id(2)}));
        QCOMPARE(search->unlocated(), 4);
        // Choosing them: "No location" in the place's stead, the description kept, best first.
        changed.clear();
        search->showUnlocated();
        QVERIFY(ended());
        QCOMPARE(shown(), QStringList({id(3), id(5), id(4), id(6)}));
        QCOMPARE(chips(), QString("place No location"));
        QCOMPARE(search->text(), QString("dogs"));
        QCOMPARE(search->unlocated(), 0); // nothing more is left out
        QVERIFY(!changed.isEmpty());
        // A place typed after it takes its place.
        search->run("dogs japan");
        QVERIFY(ended());
        QCOMPARE(chips(), QString("place Japan"));
        QCOMPARE(shown(), QStringList({id(0), id(1), id(2)}));
        QCOMPARE(search->unlocated(), 4);

        // A town, alone or with a region, leaves out the same unlocated photos.
        QVERIFY(run("dogs"));
        QVERIFY(search->pickTown("Tokyo"));
        QVERIFY(ended());
        QCOMPARE(shown(), QStringList({id(0), id(1), id(2)}));
        QCOMPARE(search->unlocated(), 4);
        search->showUnlocated();
        QVERIFY(ended());
        QCOMPARE(shown(), QStringList({id(3), id(5), id(4), id(6)}));
        QCOMPARE(chips(), QString("place No location"));
        QVERIFY(run("dogs japan"));
        QVERIFY(search->pickTown("Tokyo"));
        QVERIFY(ended());
        QCOMPARE(shown(), QStringList({id(0), id(1), id(2)}));
        QCOMPARE(search->unlocated(), 4);

        // The other chips still apply: a person, then dates as well.
        QVERIFY(run("Anna dogs japan"));
        QCOMPARE(shown(), QStringList({id(0)}));
        QCOMPARE(search->unlocated(), 2);
        search->showUnlocated();
        QVERIFY(ended());
        QCOMPARE(shown(), QStringList({id(3), id(4)}));
        QCOMPARE(chips(), QString("person Anna, place No location"));
        QVERIFY(run("dogs japan"));
        QVERIFY(search->pickDates(dayNumber(QDate(2024, 12, 29)), dayNumber(QDate(2024, 12, 30))));
        QVERIFY(ended());
        QCOMPARE(shown(), QStringList());
        QCOMPARE(search->unlocated(), 2);
        search->showUnlocated();
        QVERIFY(ended());
        QCOMPARE(shown(), QStringList({id(5), id(4)}));
        QVERIFY2(chips().startsWith(QString("place No location, date ")), qPrintable(chips())); // the date's label is the locale's
        // Backspace takes it away, as no words: it was never typed.
        QCOMPARE(search->takeLastChipAsText(), QString("2024-12-29 \u2013 2024-12-30"));
        QCOMPARE(search->takeLastChipAsText(), QString());
        QCOMPARE(search->chips(), QVariantList());

        // Nothing to say without a description, without a place, or when none matches.
        QVERIFY(run("japan"));
        QCOMPARE(search->unlocated(), 0);
        QVERIFY(run("dogs"));
        QCOMPARE(shown().size(), 7);
        QCOMPARE(search->unlocated(), 0);
        worker.find({id(0), id(3)}, {0.4, 0.05});
        QVERIFY(run("cats japan"));
        QCOMPARE(shown(), QStringList({id(0)}));
        QCOMPARE(search->unlocated(), 0);
        search->showUnlocated(); // nothing to show
        QVERIFY(!search->isRunning());
        QCOMPARE(chips(), QString("place Japan"));

        // Nor for photos of another library than the one chosen now.
        worker.find({id(3), id(0)}, {0.5, 0.4});
        QVERIFY(run("dogs japan"));
        QCOMPARE(search->unlocated(), 1);
        search->setLibrary(chitra::Library::Shared); // as the backend tells it, before the search runs again
        QVERIFY(search->isOutdated());
        QCOMPARE(search->unlocated(), 0);
        search->setLibrary(chitra::Library::Both);
        QCOMPARE(search->unlocated(), 1);
    }

    void backendSearchByChipsKeepsDays() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2); // Dec 29 to Jan 3
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Anna Berg'), "
                                "('icloud', 'p2', 'Anna Lind'), ('icloud', 'p3', 'Ben Ode');"));
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE(model->loadedCount(), 12);
        chitra::SearchController *search = backend.search();
        const auto labels = [&] {
            QStringList out;
            for (const QVariant &chip : search->chips())
                out << chip.toMap().value("label").toString();
            return out;
        };

        // A date needs no index, and shows days; the years in use give way to them.
        backend.setGridGranularity("years");
        search->run("2024");
        QTRY_COMPARE(backend.activeView(), QString("search"));
        QCOMPARE(model->totalAssets(), 6);
        QCOMPARE(backend.gridGranularity(), QString("days"));
        QVERIFY(!search->isRanked());
        QVERIFY(model->rowAt(0).isHeader);
        QCOMPARE(labels(), QStringList{"2024"});
        search->run("2025"); // instead of it
        QTRY_COMPARE(labels(), QStringList{"2025"});
        QTRY_VERIFY(!search->isRunning());
        QCOMPARE(model->totalAssets(), 6);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[0].id);
        search->run("2024");
        QTRY_COMPARE(model->compositeKeyAt(0), "icloud|" + rows[6].id);

        // Chips add up, and are asked for together. Found worst first, shown by date.
        SearchWorker worker(opts.dataDir);
        worker.find({rows[8].id, rows[6].id, rows[0].id, rows[7].id});
        worker.faces("p1", {rows[8].id});
        worker.faces("p2", {rows[6].id, rows[0].id, rows[9].id}, 0.9); // the other Anna; the last without the words
        worker.faces("p3", {rows[0].id, rows[8].id, rows[6].id, rows[9].id, rows[10].id});
        search->run("anna Ben \"happy new\"");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 2, kWorkerMs);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[6].id);
        QCOMPARE(model->rowCount(), 4); // two days
        QCOMPARE(labels(), QStringList({"Anna", "Ben", "2024", "happy new"})); // people, then dates, then words (#697)
        QCOMPARE(worker.asked(), QStringList());

        // Without the date, the third photo; without anything, back to the library in years.
        search->removeChip(2, QString());
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 3, kWorkerMs);
        QCOMPARE(labels(), QStringList({"Anna", "Ben", "happy new"}));
        search->removeChip(2, QString());
        QTRY_COMPARE_WITH_TIMEOUT(labels().size(), 2, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        // Back to words, and they stay words.
        QCOMPARE(search->takeLastChipAsText(), QString("Ben"));
        QCOMPARE(labels(), QStringList{"Anna"});
        search->run("Ben");
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(labels(), QStringList{"Anna"});
        QCOMPARE(search->text(), QString("Ben"));
        QVERIFY(search->isRanked());
        QCOMPARE(search->takeLastChipAsText(), QString("anna"));
        search->run("");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("all"), kWorkerMs);
        QCOMPARE(backend.gridGranularity(), QString("years"));
        QVERIFY(!backend.canGoBack()); // however often it changed, the search was one step
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 12, kWorkerMs);
    }

    void namedPeopleFollowMergesAndHaveAPicture() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, {}));
        QVERIFY(execSql(dbPath,
            "INSERT INTO people (source_id, person_id, full_name, display_name, merge_target, detection_type) VALUES "
            "('icloud', 'b', '', 'Bo', '', 1), ('icloud', 'a', 'anna', 'A', '', 1), ('icloud', 'rex', 'Rex', '', '', 3), "
            "('icloud', 'old', 'Annie', '', 'older', 1), ('icloud', 'older', '', '', 'a', 1), ('icloud', 'nobody', '', '', '', 1), "
            "('icloud', 'r1', 'Round', '', 'r2', 1), ('icloud', 'r2', '', '', 'r1', 1), ('icloud', 'z', 'Zoe', '', 'gone', NULL);"
            "INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES "
            "('icloud', 'c1', 'b', 'v1', 0), ('icloud', 'c2', 'b', 'v2', 1), ('icloud', 'c3', 'b', 'v3', 1), " // the first here
            "('icloud', 'c0', 'old', 'v4', 1), ('icloud', 'c9', 'nobody', 'v5', 1), ('icloud', 'c8', 'z', 'v6', 0);"));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const QVector<chitra::NamedPerson> people = db.loadNamedPeople();
        QCOMPARE(people, (QVector<chitra::NamedPerson>{{"a", "anna", "c0", "v4", false}, {"b", "Bo", "c2", "v2", false},
                                                        {"rex", "Rex", "", "", true}, {"r1", "Round", "", "", false},
                                                        {"z", "Zoe", "", "", false}}));
        QStringList listed; // by the command line, too
        QString error;
        chitra::query::Catalog catalog(dir.path(), dir.path());
        QVERIFY(catalog.open(&error));
        for (const QJsonValue &person : catalog.people(false, &error).value("people").toArray())
            listed << person["id"].toString();
        QCOMPARE(listed, QStringList({"a", "b", "rex", "r1", "z"}));

        // One whose pictures can't be read is told of, and costs those after them nothing.
        QVERIFY(execSql(dbPath, "UPDATE face_crops SET cached = 1 WHERE crop_id = 'c8'; ALTER TABLE face_crops RENAME TO crops;"
                                "CREATE VIEW face_crops AS SELECT source_id, person_id, crop_id, checksum, "
                                "abs(CASE person_id WHEN 'b' THEN -9223372036854775807 - 1 ELSE cached END) AS cached FROM crops;"));
        QVERIFY(db.beginRead());
        QStringList pictures;
        for (const chitra::NamedPerson &person : db.loadNamedPeople())
            pictures << person.crop;
        QCOMPARE(pictures, QStringList({"c0", "", "", "", "c8"}));
        QVERIFY(db.readFailed());
        db.endRead();
    }

    void faceImageIsCutToACircle() {
        QTemporaryDir dir;
        const QByteArray hash = QCryptographicHash::hash("icloud|A/b c?", QCryptographicHash::Sha256).toHex();
        const QString path = dir.filePath("faces/" + hash.mid(0, 2) + "/" + hash.mid(2, 2) + "/" + hash + ".jpg");
        QVERIFY(QDir().mkpath(QFileInfo(path).path()));
        QImage crop(300, 200, QImage::Format_RGB32); // cut from the middle: no black
        crop.fill(Qt::black);
        for (int x = 50; x < 250; ++x) {
            for (int y = 0; y < 200; ++y)
                crop.setPixelColor(x, y, y < 100 ? Qt::red : Qt::blue);
        }
        QVERIFY(crop.save(path, "JPG", 95));

        chitra::FaceImageProvider provider(dir.path());
        QVERIFY(provider.flags() & QQmlImageProviderBase::ForceAsynchronousImageLoading); // never on the GUI thread
        const QString url = chitra::FaceImageProvider::urlFor({"p", "P", "A/b c?", "v+1", false});
        QVERIFY(url.startsWith("image://face/"));
        const QImage face = provider.requestImage(url.mid(13), nullptr, QSize(120, 120));
        QCOMPARE(face.size(), QSize(120, 120));
        for (const QPoint corner : {QPoint(0, 0), QPoint(119, 0), QPoint(0, 119), QPoint(119, 119), QPoint(10, 10)})
            QCOMPARE(face.pixelColor(corner).alpha(), 0);
        QVERIFY(face.pixelColor(60, 20).red() > 200 && face.pixelColor(4, 50).red() > 200);
        QVERIFY(face.pixelColor(60, 100).blue() > 200 && face.pixelColor(115, 70).blue() > 200);
        QCOMPARE(face.pixelColor(60, 20).alpha(), 255);
        QVERIFY(provider.requestImage("missing?v", nullptr, QSize(120, 120)).isNull());
        QVERIFY(chitra::FaceImageProvider::urlFor({"p", "P", "", "", false}).isEmpty());
    }

    void backendPeopleOpensWithItsNumbers() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES "
                                "('icloud', 'p1', 'Anna', 1), ('icloud', 'p2', 'Anna', 1), ('icloud', 'p3', 'Ben', 1), "
                                "('icloud', 'p4', 'Cy', 1), ('icloud', 'rex', 'Rex', 3), ('icloud', 'u', '', 1);"));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 12, kWorkerMs);
        QCOMPARE(backend.peopleCount(), 4); // no pets
        const auto listed = [&] {
            QStringList out;
            for (const QVariant &person : backend.people()->people())
                out << person.toMap()["id"].toString() + ':' + person.toMap()["photos"].toString();
            return out.join(' ');
        };

        // The photos stay until the numbers are there.
        backend.setFocusedIndex(7);
        worker.people({{"p1", 2}, {"p2", 3}, {"p3", 3}, {"p4", -1}, {"rex", -1}}, 5);
        worker.holdIndex(true);
        backend.setView("people");
        QVERIFY(backend.isPeopleOpening());
        QTest::qWait(50);
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 12);
        // Escape, going somewhere else and searching each stop it.
        for (const std::function<void()> &elsewhere : {std::function<void()>([&] { backend.leaveSearch(); }),
                                                       std::function<void()>([&] { backend.setView("all"); }),
                                                       std::function<void()>([&] { backend.goToDate("2025-01-01"); backend.setFocusedIndex(7); }),
                                                       std::function<void()>([&] { backend.goBack(); backend.setFocusedIndex(7); }),
                                                       std::function<void()>([&] { backend.search()->run("2025"); })}) {
            backend.setView("people");
            QVERIFY(backend.isPeopleOpening());
            elsewhere();
            QVERIFY(!backend.isPeopleOpening());
        }
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(backend.focusedIndex(), 7);

        worker.holdIndex(false);
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(listed(), QString("p2:3 p3:3 p1:2 p4:-1")); // most photos first, then by name
        QCOMPARE(backend.people()->problem(), QString());
        QCOMPARE(backend.people()->lookedAt(), 5);
        QCOMPARE(backend.people()->lookedAtOf(), 12);
        QCOMPARE(model->totalAssets(), 0); // so no shortcut acts on a photo
        QCOMPARE(backend.allCount(), 12);

        // One Anna of the two: asked for by id, one step of history, and back.
        // (As many photos as before: coming back to People counts them again.)
        worker.faces("p1", {rows[4].id, rows[5].id});
        worker.faces("p2", {rows[9].id, rows[2].id, rows[6].id}, 0.48);
        backend.openPerson("p2", "Anna");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(model->totalAssets(), 3);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[2].id); // by date
        QVERIFY(model->rowAt(0).isHeader);
        QCOMPARE(backend.search()->chips().first().toMap()["label"].toString(), QString("Anna"));
        QCOMPARE(backend.search()->byFace(), QString("unsure"));
        // Typing narrows it to photos of the same one.
        worker.find({rows[9].id, rows[4].id});
        worker.faces("p2", {rows[9].id, rows[2].id, rows[6].id});
        backend.search()->run("\"exit\"");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 1, kWorkerMs);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[9].id);
        QCOMPARE(backend.search()->byFace(), QString("likely"));
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QCOMPARE(model->totalAssets(), 0);
        backend.goForward();
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 1, kWorkerMs);
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("people"));
        // Out of People, past who was looked at, to the photo from before.
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 12);
        QCOMPARE(backend.focusedIndex(), 7);

        // Again: at once, with the numbers of last time, which change when the new ones differ.
        QSignalSpy changed(backend.people(), &chitra::PeopleController::peopleChanged);
        worker.holdIndex(true);
        backend.setView("people");
        QCOMPARE(backend.activeView(), QString("people"));
        QCOMPARE(listed(), QString("p2:3 p3:3 p1:2 p4:-1"));
        worker.holdIndex(false);
        QTest::qWait(100);
        QCOMPARE(changed.count(), 0);
        worker.people({{"p1", 9}, {"p2", 3}, {"p3", 3}, {"p4", -1}});
        backend.setView("people"); // picked again while open
        QTRY_COMPARE_WITH_TIMEOUT(listed(), QString("p1:9 p2:3 p3:3 p4:-1"), kWorkerMs);
        // Something going wrong now doesn't take the numbers away.
        worker.damageFaces();
        backend.setView("people");
        QTRY_VERIFY_WITH_TIMEOUT(backend.debugLogs().join(' ').contains("Counting the photos of people failed"), kWorkerMs);
        QCOMPARE(listed(), QString("p1:9 p2:3 p3:3 p4:-1"));
        QCOMPARE(backend.people()->problem(), QString());
        QCOMPARE(worker.asked(), QStringList()); // no process, all this time (#560)
    }

    void backendPeopleWithoutAnIndexHasNames() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES "
                                "('icloud', 'p1', 'Ben'), ('icloud', 'p2', 'anna');"
                                "INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', 'c1', 'p1', 'v', 1);"));
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 4);
        backend.setView("people");
        QTRY_COMPARE(backend.activeView(), QString("people"));
        QCOMPARE(backend.people()->problem(), QString("no-index"));
        const QVariantList people = backend.people()->people();
        QCOMPARE(people.size(), 2);
        QCOMPARE(people[0].toMap(), (QVariantMap{{"id", "p2"}, {"name", "anna"}, {"face", ""}, {"photos", -1}}));
        QCOMPARE(people[1].toMap()["face"].toString(), QString("image://face/c1?v"));

        // `chitra index` ran in a terminal; the window is used again.
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}, {"p2", 0}});
        backend.onWindowActivated();
        QTRY_COMPARE_WITH_TIMEOUT(backend.people()->problem(), QString(), kWorkerMs);
        QCOMPARE(backend.people()->people()[0].toMap()["name"].toString(), QString("Ben"));
        worker.people({{"p1", 3}, {"p2", 0}});
        backend.onWindowActivated(); // and not at every use
        QTest::qWait(50);
        QCOMPARE(backend.people()->people()[0].toMap()["photos"].toInt(), 1);
    }

    void backendPeopleFollowsTheCatalog() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        opts.autoStartICloud = true;
        QVERIFY(!opts.syncExecutable.isEmpty());
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        const auto names = [&] {
            QStringList out;
            for (const QVariant &person : backend.people()->people())
                out << person.toMap()["name"].toString();
            return out;
        };
        QCOMPARE(names(), QStringList{"Ben"});
        const auto sync = [&](int batch, const char *sql) {
            if (!write(dir.filePath(QStringLiteral("batch-%1.sql").arg(batch)), sql))
                return false;
            backend.refreshNow();
            return true;
        };
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        // Named on the phone, and counted without being asked to.
        worker.people({{"p1", 1}, {"p2", 4}});
        QVERIFY(sync(1, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p2', 'Cy');"));
        QTRY_COMPARE_WITH_TIMEOUT(names(), QStringList({"Cy", "Ben"}), kWorkerMs);
        QCOMPARE(backend.peopleCount(), 2);
        // Renamed, with the same numbers.
        QVERIFY(sync(2, "UPDATE people SET full_name = 'Bea' WHERE person_id = 'p1';"));
        QTRY_COMPARE_WITH_TIMEOUT(names(), QStringList({"Cy", "Bea"}), kWorkerMs);
        // And no longer: the view is still there, with nobody in it.
        worker.people({});
        QVERIFY(sync(3, "UPDATE people SET full_name = '';"));
        QTRY_COMPARE_WITH_TIMEOUT(names(), QStringList(), kWorkerMs);
        QCOMPARE(backend.peopleCount(), 0);
        QCOMPARE(backend.activeView(), QString("people"));
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("all"));
        backend.goForward(); // there is nobody to go forward to
        QCOMPARE(backend.activeView(), QString("all"));
    }

    // Someone named while People is still opening is counted too, and so is someone named while
    // one of the people is looked at.
    void backendPeopleCountsWhoWasNamedMeanwhile() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        opts.autoStartICloud = true;
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        const auto listed = [&] {
            QStringList out;
            for (const QVariant &person : backend.people()->people())
                out << person.toMap()["name"].toString() + ':' + person.toMap()["photos"].toString();
            return out.join(' ');
        };
        const auto name = [&](int batch, const char *id, const char *who) {
            const QByteArray sql = QByteArray("INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', '") + id + "', '" + who + "');";
            if (!write(dir.filePath(QStringLiteral("batch-%1.sql").arg(batch)), sql))
                return false;
            backend.refreshNow();
            return true;
        };
        worker.people({{"p1", 1}, {"p2", 4}});
        worker.holdIndex(true);
        backend.setView("people"); // Ben alone is counted
        QVERIFY(name(1, "p2", "Cy"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.peopleCount(), 2, kWorkerMs);
        QVERIFY(backend.isPeopleOpening());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(listed(), QString("Cy:4 Ben:1"));

        backend.openPerson("p1", "Ben");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        worker.people({{"p1", 1}, {"p2", 4}, {"p3", 3}});
        QVERIFY(name(2, "p3", "Di"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.peopleCount(), 3, kWorkerMs);
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QTRY_COMPARE_WITH_TIMEOUT(listed(), QString("Cy:4 Di:3 Ben:1"), kWorkerMs);
    }

    // Back from People is the search it was opened from; Escape is out of both.
    void backendPeopleGoesBackToTheSearchBefore() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        for (const bool back : {true, false}) {
            backend.search()->run("beach");
            QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
            backend.setView("people");
            QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
            if (back) {
                backend.goBack();
                QCOMPARE(backend.activeView(), QString("search"));
                QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
                QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + rows[1].id);
                backend.goBack();
            } else {
                backend.leaveSearch();
            }
            QCOMPARE(backend.activeView(), QString("all"));
            QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        }
    }

    // Photos are counted in the library that is chosen, wherever it was chosen.
    void backendPeopleCountsTheChosenLibrary() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("p", QDate(2026, 11, 30), 3, 1) + syncRows("s", QDate(2026, 11, 29), 2, 1)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-%';"
                                "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 5}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 5, kWorkerMs);
        const auto photos = [&] {
            const QVariantList people = backend.people()->people();
            return people.isEmpty() ? -2 : people.first().toMap()["photos"].toInt();
        };
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 5, kWorkerMs);
        backend.setLibrary("personal"); // chosen while they are on screen
        QCOMPARE(backend.activeView(), QString("people"));
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 3, kWorkerMs);
        backend.setView("map"); // and elsewhere
        backend.setLibrary("shared");
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(photos(), 2); // never the other library's number first
        // Chosen while one of them is looked at, and back by history.
        backend.openPerson("p1", "Ben");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(backend.totalCount(), 2);
        backend.setLibrary("both");
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QCOMPARE(photos(), -1); // not known yet
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 5, kWorkerMs);
    }

    void backendSearchDropsWhatIsNoLongerWanted() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(opts.dataDir);
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 12, kWorkerMs);
        chitra::SearchController *search = backend.search();

        // A newer search replaces the older one, and those between that were never asked.
        QSignalSpy found(search, &chitra::SearchController::found);
        worker.find({rows[1].id});
        worker.hold(true);
        search->run("first");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        for (const char *text : {"between", "second"}) {
            search->run(text);
            QTRY_COMPARE_WITH_TIMEOUT(search->text(), QString(text), kWorkerMs); // it has got to the helper
        }
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(worker.asked(), QStringList({"describe first", "describe second"}));
        QCOMPARE(found.count(), 1);
        // Escape ends it too, and what was there stays.
        backend.leaveSearch();
        worker.hold(true);
        search->run("escaped");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs);
        backend.leaveSearch();
        QVERIFY(!search->isRunning());
        QCOMPARE(backend.activeView(), QString("all"));
        // As do going somewhere else, staying and opening a photo.
        const QVector<std::function<void()>> elsewhere{[&] { backend.setView("favorites"); }, [&] { backend.setView("favorites"); },
                                                       [&] { backend.setView("all"); }, [&] { backend.openViewer(0); }};
        for (const auto &go : elsewhere) {
            const qsizetype before = worker.asked().size();
            worker.hold(false);
            QTRY_COMPARE_WITH_TIMEOUT(worker.answered(), before, kWorkerMs); // to nobody
            worker.hold(true);
            search->run(QStringLiteral("third %1").arg(before));
            QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), before + 1, kWorkerMs);
            go();
            QVERIFY(!search->isRunning());
            QVERIFY(search->text().isEmpty());
        }
        worker.hold(false);
        QCOMPARE(found.count(), 1);
        QCOMPARE(worker.helpers().size(), 1);
        // Its photos being read already: the last moment to change one's mind.
        backend.closeViewer();
        connect(search, &chitra::SearchController::found, &backend, [&] { backend.setView("all"); });
        search->run("fourth");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().last(), QString("describe fourth"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QTest::qWait(50);
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->totalAssets(), 12);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.viewLoading(), kWorkerMs);
    }

    // Whatever takes the user somewhere else ends a search: while the worker looks, and while the
    // photos it found are being read.
    void backendSearchEndsWhereverTheUserGoes() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE '%-001';"
                                "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared');"
                                "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'trip', 'album', 'Trip');"
                                "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', 'trip', asset_id FROM assets;"));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 12, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(backend.hasSharedLibrary(), kWorkerMs);
        chitra::SearchController *search = backend.search();
        struct Step {
            const char *name;
            std::function<void()> from; // where the search is started
            std::function<void()> go;
        };
        const auto all = [&] { backend.setLibrary("both"); backend.setView("all"); backend.showSource(""); backend.closeViewer(); };
        const auto map = [&] { all(); backend.setView("map"); };
        const auto jumped = [&] { all(); backend.goToDate("2024-12-31"); };
        const Step steps[] = {
            {"view", all, [&] { backend.setView("favorites"); }},
            {"same view", all, [&] { backend.setView("all"); }},
            {"recently added", all, [&] { backend.setView("recent"); }},
            {"recently deleted", all, [&] { backend.setView("deleted"); }},
            {"review", all, [&] { backend.setView("deletions"); }},
            {"source", all, [&] { backend.showSource("icloud_shared"); }},
            {"album", all, [&] { backend.openAlbum("icloud", "trip"); }},
            {"places", all, [&] { backend.setView("map"); }},
            {"place of a photo", all, [&] { backend.showOnMap(1, 2); }},
            {"another place", map, [&] { backend.showOnMap(3, 4); }},
            {"back in places", [&] { map(); backend.showOnMap(3, 4); }, [&] { backend.goBack(); }},
            {"photo", all, [&] { backend.openViewer(2); }},
            {"photo from outside", all, [&] { backend.openViewerForKeys({"icloud|" + rows[2].id}); }},
            {"slideshow", all, [&] { backend.startSlideshow(); }},
            {"date", all, [&] { QVERIFY(backend.goToDate("2025-01-01")); }},
            {"year on the timeline", all, [&] { QVERIFY(backend.jumpToYear(2024) >= 0); }},
            {"month on the timeline", all, [&] { QVERIFY(backend.jumpToYearMonth(2024, 12) >= 0); }},
            {"year or month card", all, [&] { backend.recordNavigation(); }},
            {"back in a view", jumped, [&] { backend.goBack(); }},
            {"forward in a view", [&] { jumped(); backend.goBack(); }, [&] { backend.goForward(); }},
            {"back to a view", [&] { all(); backend.setView("favorites"); }, [&] { backend.goBack(); }},
            {"library", all, [&] { backend.setLibrary("personal"); }},
            {"library in places", map, [&] { backend.setLibrary("personal"); }},
            {"escape", all, [&] { backend.leaveSearch(); }},
        };
        QStringList survived;
        for (const bool reading : {false, true}) {
            for (const Step &step : steps) {
                const QByteArray where = QByteArray(step.name) + (reading ? ", photos being read" : ", worker running");
                step.from();
                QTRY_VERIFY2_WITH_TIMEOUT(!backend.viewLoading(), where, kWorkerMs);
                QSignalSpy found(search, &chitra::SearchController::found);
                const qsizetype asked = worker.asked().size();
                worker.hold(!reading);
                if (reading) // Backend was connected first: its read has begun
                    connect(search, &chitra::SearchController::found, &backend, step.go, Qt::SingleShotConnection);
                search->run(QStringLiteral("dogs %1").arg(asked)); // a description it was given before isn't asked again
                QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), asked + 1, kWorkerMs);
                if (reading)
                    QTRY_COMPARE_WITH_TIMEOUT(found.count(), 1, kWorkerMs);
                else
                    step.go();
                if (search->isRunning()) {
                    survived << where;
                    search->cancel();
                }
                worker.hold(false);
                QTRY_COMPARE_WITH_TIMEOUT(worker.answered(), worker.asked().size(), kWorkerMs);
                QTest::qWait(30);
                QTRY_VERIFY2_WITH_TIMEOUT(!backend.viewLoading(), where, kWorkerMs);
                if (backend.activeView() == "search" && !survived.contains(where))
                    survived << where;
            }
        }
        QVERIFY2(survived.isEmpty(), qPrintable(survived.join("; ")));
    }

    // A search may be found while a large library still loads. Ended then, the library is read
    // again, and the user stays where they went meanwhile.
    void backendSearchEndedWhileTheLibraryLoadsKeepsThePlace() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 500, 5)));
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QCOMPARE(model->loadedCount(), 2000); // the first part; the rest arrives with the event loop
        auto result = std::make_shared<chitra::SearchResult>();
        result->query = parseSearch("2024", {}, {}, QLocale(QLocale::English), 2026);
        emit backend.search()->found(result);
        QSignalSpy top(&backend, &chitra::Backend::scrollToRowRequested);
        QSignalSpy position(&backend, &chitra::Backend::navigationPositionRequested);
        QVERIFY(backend.goToDate("2023-10-01"));
        QCOMPARE(position.count(), 1);
        const int row = position.first().first().toInt(), focused = backend.focusedIndex();
        QVERIFY(row > 0 && focused > 0);
        QTRY_COMPARE(model->loadedCount(), 2500);
        QTRY_VERIFY(!backend.viewLoading());
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(top.count(), 0);
        QCOMPARE(position.last().first().toInt(), row);
        QCOMPARE(backend.focusedIndex(), focused);
    }

    // A source has its own numbers in the sidebar, also after a search of everything.
    void backendSearchGivesASourceItsCountsBack() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            QVector<chitra::LightAsset> shared(3);
            for (int i = 0; i < shared.size(); ++i) {
                shared[i].sourceId = "icloud_shared";
                shared[i].assetId = QStringLiteral("sh-%1").arg(i);
                shared[i].localDay = 20240601 + i;
                shared[i].captureEpochMs = 1717200000000LL + i * 86400000LL;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", shared));
        }
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_favorite = asset_id IN ('sh-1', '" + rows[0].id.toUtf8() + "', '"
                                + rows[1].id.toUtf8() + "');"));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Anna');"));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        worker.people({{"p1", 1}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 12, kWorkerMs);
        backend.showSource("icloud_shared");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 3, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.viewLoading(), kWorkerMs);
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
        QCOMPARE(backend.allCount(), 12);
        QCOMPARE(backend.favoritesCount(), 2);
        backend.leaveSearch();
        QCOMPARE(backend.activeSourceId(), QString("icloud_shared"));
        QCOMPARE(backend.totalCount(), 3); // at once, and so are they
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
        // The same for People, which is about everything too.
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.allCount(), 12, kWorkerMs);
        backend.leaveSearch();
        QCOMPARE(backend.activeSourceId(), QString("icloud_shared"));
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
    }

    // A newer search while the photos of an older one are being read: they are not shown, and the
    // newer one goes on. The same when only the query is edited.
    void backendSearchReplacedWhileItsPhotosAreRead() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 12, kWorkerMs);
        chitra::SearchController *search = backend.search();
        QStringList next{"second", ""};
        // Connected after Backend, so its read has begun.
        connect(search, &chitra::SearchController::found, &backend, [&] {
            if (next.isEmpty())
                return;
            const QString text = next.takeFirst();
            if (text.isEmpty()) {
                search->takeLastChipAsText();
            } else {
                worker.hold(true);
                search->run(text);
            }
        });
        QSignalSpy views(&backend, &chitra::Backend::viewChanged);
        search->run("first");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        QTest::qWait(100); // time enough for the read
        QCOMPARE(views.count(), 0);
        QCOMPARE(model->totalAssets(), 12);
        QVERIFY(search->isRunning());
        QCOMPARE(search->text(), QString("second"));
        next.clear();
        worker.find({rows[4].id, rows[5].id});
        search->run("third");
        QTRY_COMPARE_WITH_TIMEOUT(search->text(), QString("third"), kWorkerMs);
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(views.count(), 1);
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[4].id);

        next = QStringList{""};
        search->run("2025"); // a chip, which goes back to text as soon as its photos are found
        QTRY_VERIFY_WITH_TIMEOUT(next.isEmpty(), kWorkerMs);
        QTest::qWait(100);
        QCOMPARE(views.count(), 1);
        QCOMPARE(search->chips().size(), 0);
        QCOMPARE(model->totalAssets(), 2);
    }

    void backendSearchTakesNamesOfPetsAsWords() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES "
                                "('icloud', 'p1', 'Anna', 1), ('icloud', 'p2', 'Rex', 3);"));
        SearchWorker worker(opts.dataDir);
        worker.find({"s-0000-000", "s-0001-000"});
        worker.faces("p1", {"s-0000-000"});
        chitra::Backend backend(opts, nullptr);
        backend.search()->run("Rex Anna");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(backend.search()->chips().size(), 1);
        QCOMPARE(backend.search()->text(), QString("Rex"));
        QCOMPARE(backend.totalCount(), 1);
        QCOMPARE(worker.asked().last(), QString("describe Rex"));
    }

    // Every way the library changes reaches the search, and an answer for another one is asked for again.
    void backendSearchFollowsTheLibrary() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("p", QDate(2026, 11, 30), 3, 1) + syncRows("s", QDate(2026, 11, 29), 2, 1)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-%';"));
        opts.syncExecutable = fakeSidecar(dir.path(), R"PY(
def sign_out(msg):
    emit('library_cleared')
    auth('needs_login', apple_id='')
serve(auth_resume=lambda msg: auth(apple_id=''), sign_out=sign_out)
)PY");
        QVERIFY(!opts.syncExecutable.isEmpty());
        opts.autoStartICloud = true;
        SearchWorker worker(opts.dataDir);
        worker.find({"p-0000-000", "p-0001-000", "p-0002-000", "s-0000-000", "s-0001-000"});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 5, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        chitra::SearchController *search = backend.search(); // for both
        const auto count = [&](const QString &text) {
            search->run(text);
            return QTest::qWaitFor([&] { return !search->isRunning(); }) ? backend.totalCount() : -1;
        };

        backend.setView("map"); // chosen there
        backend.setLibrary("shared");
        backend.setView("all");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 2, kWorkerMs);
        QCOMPARE(count("dogs"), 2);

        // Back to it from another library: its photos there, not what is left of the old ones.
        backend.setView("favorites");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 0, kWorkerMs);
        backend.setLibrary("personal");
        QTRY_VERIFY_WITH_TIMEOUT(!backend.viewLoading(), kWorkerMs);
        QSignalSpy found(search, &chitra::SearchController::found);
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("search"));
        QVERIFY(search->isOutdated()); // nothing is said about them until the others are here
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 3, kWorkerMs);
        QVERIFY(!search->isOutdated());
        QCOMPARE(found.count(), 1);
        backend.goBack();
        backend.goForward(); // the same library: as it was
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 3, kWorkerMs);
        QCOMPARE(found.count(), 1);

        worker.hold(true);
        search->run("cats");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked(), QStringList({"describe dogs", "describe cats"}), kWorkerMs);
        backend.signOut(true); // back to both, and nothing of the old library arrives later
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("needs_login"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 5, kWorkerMs);
        QCOMPARE(backend.activeView(), QString("all"));
        QVERIFY(!search->isRunning());
        worker.hold(false);
        QCOMPARE(count("dogs"), 5);
    }

    void backendSearchSaysWhyThereIsNothing_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<int>("exitCode");
        QTest::addColumn<QString>("problem");
        QTest::newRow("no index") << "index_missing" << 11 << "no-index";
        QTest::newRow("no model") << "model_missing" << 10 << "no-index";
        QTest::newRow("other version") << "index_mismatch" << 12 << "other-version";
        QTest::newRow("no text read") << "ocr_missing" << 17 << "no-text";
        QTest::newRow("uv without the runtime") << "" << 2 << "no-runtime";
        QTest::newRow("crash") << "" << 70 << "failed";
    }
    void backendSearchSaysWhyThereIsNothing() {
        QFETCH(QString, code);
        QFETCH(int, exitCode);
        QFETCH(QString, problem);
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 2, 2)));
        SearchWorker worker(opts.dataDir);
        if (code.isEmpty())
            worker.answer({{"exit", exitCode}});
        else
            worker.fail(code, exitCode);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(backend.search()->problem(), problem);
        QCOMPARE(backend.totalCount(), 0);
        QVERIFY(!backend.search()->isRunning());
        backend.leaveSearch();
        QCOMPARE(backend.totalCount(), 4);
    }

    void backendSearchWithoutAnIndexOrInTheSampleLibrary() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 2, 2)));
        for (const bool demo : {false, true}) {
            opts.demo = demo;
            chitra::Backend backend(opts, nullptr);
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 4);
            backend.search()->run("dogs");
            QTRY_COMPARE(backend.activeView(), QString("search"));
            QCOMPARE(backend.search()->problem(), QString(demo ? "sample-library" : "no-index"));
        }
    }

    void backendSearchShowsAtMostTheBest200() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 50, 5);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        QStringList ids;
        for (const SyncRow &row : rows)
            ids.prepend(row.id);
        worker.find(ids);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 250, kWorkerMs);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 200, kWorkerMs);
        QVERIFY(backend.search()->isCapped());
        QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + ids.first());
        // Exact matches are all shown.
        backend.search()->run("\"dogs\"");
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 250, kWorkerMs);
        QVERIFY(!backend.search()->isCapped());
    }

    // #467: what the sheet says it would do, from what the worker says is here.
    // #559: nobody starts the worker to learn that the index can't answer.
    void backendSearchLooksAtTheIndexFirst_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("problem");
        for (const char *typed : {"\"exit\"", "\"exit\" dogs"}) {
            QTest::addRow("no text read, %s", typed) << "ocr_missing" << typed << "no-text";
            QTest::addRow("other version, %s", typed) << "index_mismatch" << typed << "other-version";
        }
        QTest::newRow("other version, dogs") << "index_mismatch" << "dogs" << "other-version";
        // #560: nor that it can't find someone. Ben has no picture, and nobody has looked at Cy's yet.
        for (const char *more : {"", " dogs"}) {
            QTest::addRow("no faces, Cy%s", more) << "faces_missing" << QString("Cy") + more << "no-faces";
            QTest::addRow("no picture, Ben%s", more) << "" << QString("Ben") + more << "no-picture";
            QTest::addRow("new picture, Cy%s", more) << "" << QString("Cy") + more << "no-faces";
        }
    }
    void backendSearchLooksAtTheIndexFirst() {
        QFETCH(QString, code);
        QFETCH(QString, typed);
        QFETCH(QString, problem);
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES "
                                "('icloud', 'p1', 'Ben'), ('icloud', 'p2', 'Cy');"
                                "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'c1', 'p1', 0), ('icloud', 'c2', 'p2', 1);"));
        const QString picture = chitra::CacheManager::faceCropPath(opts.cacheDir, "c2");
        QVERIFY(QDir().mkpath(QFileInfo(picture).path()) && write(picture, "new"));
        SearchWorker worker(opts.dataDir);
        worker.fail(code, 70);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        backend.search()->run(typed);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(backend.search()->problem(), problem);
        QCOMPARE(worker.asked(), QStringList());
        // Someone iCloud no longer has: that nobody matches is an answer.
        QVERIFY(execSql(dbPath, "DELETE FROM people WHERE person_id = 'p1';"));
        for (const char *more : {"", "dogs"}) {
            backend.leaveSearch();
            backend.openPerson("p1", "Ben");
            QTRY_VERIFY_WITH_TIMEOUT(!backend.search()->isRunning(), kWorkerMs);
            backend.search()->run(more);
            QTRY_VERIFY_WITH_TIMEOUT(!backend.search()->isRunning(), kWorkerMs);
            QCOMPARE(backend.activeView(), QString("search"));
            QCOMPARE(backend.search()->problem(), code == "index_mismatch" ? problem : QString());
            QCOMPARE(worker.asked(), QStringList());
        }
    }

    // Not every photo there is, as if no description had been given.
    // #561: the helper that turns descriptions into vectors is started by the first one, and kept.
    void descriptionsShareOneHelper() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Anna');"));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id, rows[2].id});
        worker.faces("p1", {rows[2].id});
        QList<qint64> helpers;
        {
            chitra::Backend backend(opts, nullptr);
            QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 12, kWorkerMs);
            chitra::SearchController *search = backend.search();
            const auto run = [&](const char *text) {
                backend.leaveSearch();
                search->run(text);
                return QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs) && search->problem().isEmpty()
                    ? backend.totalCount() : -1;
            };
            // Nor for anything but a description.
            QCOMPARE(run("\"exit\""), 2);
            QCOMPARE(run("Anna"), 1);
            QCOMPARE(run("2025"), 6);
            QCOMPARE(worker.helpers(), QList<qint64>());

            QCOMPARE(run("dogs"), 2);
            QCOMPARE(run("cats"), 2);
            QCOMPARE(run("Anna cats"), 1); // remembered
            QCOMPARE(run("dogs"), 2);
            QCOMPARE(worker.asked(), QStringList({"describe dogs", "describe cats"}));
            helpers = worker.helpers();
            QCOMPARE(helpers.size(), 1);
            QVERIFY(SearchWorker::lives(helpers.first()));
        }
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(helpers.first()), kWorkerMs); // it went with the app
    }

    // An agent may send any amount of text: that isn't kept.
    void descriptionHelperRemembersNoLongText() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        chitra::DescriptionHelper helper;
        QSignalSpy answered(&helper, &chitra::DescriptionHelper::answered);
        int asked = 0;
        for (const auto &[length, times] : {std::pair(1000, 1), std::pair(1001, 2)}) {
            for (int i = 0; i < 2; ++i) {
                const qsizetype before = answered.count();
                helper.ask(QString(length, QLatin1Char('x')), helperCommand(dir));
                QTRY_COMPARE_WITH_TIMEOUT(answered.count(), before + 1, kWorkerMs);
            }
            QCOMPARE(worker.asked().size(), asked += times);
        }
    }

    void descriptionHelperEndsWhenIdle() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.helperIdlesFor(0.2);
        chitra::DescriptionHelper helper;
        QSignalSpy answered(&helper, &chitra::DescriptionHelper::answered), failed(&helper, &chitra::DescriptionHelper::failed);
        for (int i = 1; i <= 2; ++i) { // the next one starts another
            helper.ask(QString::number(i), helperCommand(dir));
            QTRY_COMPARE_WITH_TIMEOUT(answered.count(), i, kWorkerMs);
            QCOMPARE(worker.helpers().size(), i);
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.helpers().last()), kWorkerMs);
        }
        QCOMPARE(failed.count(), 0);
        // Asked just as it ends, before that is known here: no event is handled in between.
        helper.ask("3", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 3, kWorkerMs);
        const qint64 last = worker.helpers().last();
        QElapsedTimer waited;
        for (waited.start(); SearchWorker::lives(last) && !waited.hasExpired(kWorkerMs);)
            QThread::msleep(5);
        QVERIFY(!SearchWorker::lives(last));
        helper.ask("4", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 4, kWorkerMs);
        QCOMPARE(failed.count(), 0);
        QCOMPARE(worker.asked().size(), 4);
    }

    // It costs the search at hand, at most, and never the next.
    void descriptionHelperThatBreaksIsReplaced_data() {
        QTest::addColumn<QJsonObject>("how");
        QTest::newRow("dies") << QJsonObject{{"die", true}};
        QTest::newRow("prints something else") << QJsonObject{{"garbled", true}};
        QTest::newRow("no vector") << QJsonObject{{"vector", QJsonValue::Null}};
        QTest::newRow("empty vector") << QJsonObject{{"vector", ""}};
        QTest::newRow("short vector") << QJsonObject{{"vector", "ADwAAA=="}};
        QTest::newRow("reports a failure") << QJsonObject{{"code", "internal"}, {"exit", 70}};
    }
    void descriptionHelperThatBreaksIsReplaced() {
        QFETCH(QJsonObject, how);
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        chitra::DescriptionHelper helper;
        QSignalSpy answered(&helper, &chitra::DescriptionHelper::answered), failed(&helper, &chitra::DescriptionHelper::failed);
        // One that never worked isn't tried twice.
        worker.answer(how);
        helper.ask("first", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 1);
        // One that did is replaced, once. What was wrong isn't remembered.
        worker.answer({});
        helper.ask("first", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 2);
        worker.answer(how);
        worker.hold(true);
        helper.ask("third", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs);
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 2, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 3);
        // Killed from outside, it is a slower search.
        worker.answer({});
        helper.ask("fourth", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 2, kWorkerMs);
        QCOMPARE(::kill(pid_t(worker.helpers().last()), SIGKILL), 0);
        helper.ask("fifth", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 3, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 5);
        QCOMPARE(failed.count(), 2);
    }

    // One that hangs is killed, with what is between it and the app: the search that waits for it fails,
    // and one that replaced that is answered by another helper.
    void descriptionHelperThatHangsIsKilled() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        QVERIFY(startThroughAShell(dir));
        worker.answer({{"hang", "stuck"}});
        constexpr std::chrono::seconds deadline(10); // enough to start in
        chitra::DescriptionHelper waiting(nullptr, deadline), replaced(nullptr, deadline);
        QSignalSpy failed(&waiting, &chitra::DescriptionHelper::failed), noAnswer(&waiting, &chitra::DescriptionHelper::answered);
        QSignalSpy answered(&replaced, &chitra::DescriptionHelper::answered), alsoFailed(&replaced, &chitra::DescriptionHelper::failed);
        waiting.ask("stuck", helperCommand(dir));
        replaced.ask("stuck", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        const QList<qint64> stuck = worker.helpers();
        QCOMPARE(stuck.size(), 2);
        replaced.ask("next", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
        for (const qint64 pid : stuck)
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
        QCOMPARE(noAnswer.count() + alsoFailed.count(), 0);
        QCOMPARE(worker.helpers().size(), 3);
        QVERIFY(SearchWorker::lives(worker.helpers().last()));
    }

    // Killed is only what is between, and the helper hangs: it is told nothing, and doesn't look at its input.
    void descriptionHelperThatHangsEndsWithWhatStartedIt() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        QVERIFY(startThroughAShell(dir));
        worker.answer({{"hang", "stuck"}});
        chitra::DescriptionHelper helper;
        QSignalSpy failed(&helper, &chitra::DescriptionHelper::failed);
        helper.ask("stuck", helperCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        const qint64 pid = worker.helpers().first(), shell = SearchWorker::parentOf(pid);
        QVERIFY(shell > 1 && shell != QCoreApplication::applicationPid());
        QCOMPARE(::kill(pid_t(shell), SIGKILL), 0);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
    }

    // #625: the app and `chitra mcp` end with a helper still running. It ends with them, and Qt says nothing.
    void descriptionHelperEndsWithoutAWarning_data() {
        QTest::addColumn<bool>("shell");
        QTest::addColumn<QString>("hangs"); // the description it never answers
        QTest::addColumn<bool>("started");
        QTest::newRow("child") << false << QString() << true;
        QTest::newRow("grandchild, as through uv") << true << QString() << true;
        QTest::newRow("child that hangs") << false << QString("dogs") << true;
        QTest::newRow("still starting") << false << QString() << false;
    }
    void descriptionHelperEndsWithoutAWarning() {
        QFETCH(bool, shell);
        QFETCH(QString, hangs);
        QFETCH(bool, started);
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.answer({{"hang", hangs}});
        QVERIFY(!shell || startThroughAShell(dir));
        const auto processes = [] { return qApp->findChildren<QProcess *>(Qt::FindDirectChildrenOnly); };
        const QList<QProcess *> others = processes();

        static QStringList warnings;
        static QtMessageHandler previous;
        warnings.clear();
        previous = qInstallMessageHandler([](QtMsgType type, const QMessageLogContext &context, const QString &message) {
            if (type == QtWarningMsg)
                warnings << message;
            previous(type, context, message);
        });
        const auto restore = qScopeGuard([] { qInstallMessageHandler(previous); });

        qint64 pid = 0, child = 0;
        {
            chitra::DescriptionHelper helper;
            QSignalSpy answered(&helper, &chitra::DescriptionHelper::answered);
            helper.ask("dogs", helperCommand(dir));
            if (started) {
                QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
                if (hangs.isEmpty())
                    QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
                pid = worker.helpers().first();
                child = shell ? SearchWorker::parentOf(pid) : pid;
                QVERIFY(SearchWorker::lives(pid));
                QVERIFY(child > 1 && child != QCoreApplication::applicationPid());
            }
        }
        // What the application still holds, it destroys as it ends.
        for (QProcess *process : processes()) {
            if (!others.contains(process))
                delete process;
        }
        QCOMPARE(warnings.filter("Destroyed while process"), QStringList());
        if (started) {
            QVERIFY(!SearchWorker::lives(child)); // reaped before the helper was gone
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
        }
    }

    void descriptionHelperEndsWithAKilledApp_data() {
        QTest::addColumn<bool>("shell");
        QTest::addColumn<bool>("hangs");
        QTest::newRow("child") << false << false;
        QTest::newRow("grandchild, as through uv") << true << false; // and what is between ends without a word to it
        QTest::newRow("child that hangs") << false << true;
        QTest::newRow("grandchild that hangs") << true << true;
    }
    void descriptionHelperEndsWithAKilledApp() {
        QFETCH(bool, shell);
        QFETCH(bool, hangs);
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 2, 2)));
        SearchWorker worker(opts.dataDir);
        worker.answer({{"ids", QJsonArray{"s-0000-000"}}, {"hang", hangs ? "dogs" : ""}});
        QVERIFY(!shell || startThroughAShell(dir));
        QProcess app;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert("CHITRA_TEST_APP_FOLDER", dir.path());
        app.setProcessEnvironment(environment);
        app.setProcessChannelMode(QProcess::MergedChannels);
        app.start(QCoreApplication::applicationFilePath(), {"SearchTests", "appToBeKilled"});
        QByteArray said;
        if (hangs)
            QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, 2 * kWorkerMs);
        else
            QTRY_VERIFY2_WITH_TIMEOUT((said += app.readAll()).contains("search: 1\n"), said, 2 * kWorkerMs);
        QCOMPARE(worker.helpers().size(), 1);
        QVERIFY(SearchWorker::lives(worker.helpers().first()));
        app.kill(); // SIGKILL
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.helpers().first()), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(app.state(), QProcess::NotRunning, kWorkerMs);
    }
    // The app of the test above, in a process of its own.
    void appToBeKilled() {
        const QString folder = qEnvironmentVariable("CHITRA_TEST_APP_FOLDER");
        if (folder.isEmpty())
            return; // nothing to test by itself
        const chitra::Backend::Options opts = backendOptions(folder);
        if (qEnvironmentVariableIsSet("CHITRA_TEST_APP_CHECKS")) {
            chitra::CheckHelper helper;
            QSignalSpy answered(&helper, &chitra::CheckHelper::answered);
            std::printf("asks\n");
            std::fflush(stdout);
            helper.ask("dogs", {"icloud:a"}, chitra::IndexQuestion::prepare(chitra::CheckHelper::arguments(), {opts.dataDir, opts.cacheDir}).command);
            QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, 4 * kWorkerMs);
            std::printf("checked\n");
            std::fflush(stdout);
            QTest::qWait(4 * kWorkerMs);
            return;
        }
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), 4 * kWorkerMs);
        std::printf("search: %d\n", backend.totalCount());
        std::fflush(stdout);
        QTest::qWait(4 * kWorkerMs);
    }

    // #994: what the reader says of the first photos puts those it confirms first.
    void confirmedPhotosComeFirst_data() {
        using chitra::Likely;
        QTest::addColumn<QList<Likely>>("likely"); // of a, b, c, ...
        QTest::addColumn<int>("confirmed");
        QTest::addColumn<QString>("order");
        const Likely none;
        QTest::newRow("none asked about") << QList<Likely>() << 0 << "abcdefg";
        QTest::newRow("none confirmed") << QList<Likely>{0.1, 0.49999, none, 0.0} << 0 << "abcdefg";
        QTest::newRow("exactly between no and yes") << QList<Likely>{0.1, 0.5} << 1 << "bacdefg";
        QTest::newRow("all, already in order") << QList<Likely>{0.9, 0.8, 0.7} << 3 << "abcdefg";
        // Places 1, 2 and 3 in the list, 2, 0 and 1 by p: 3, 2 and 4 together. By p alone it would be c, d, b.
        QTest::newRow("both places count") << QList<Likely>{0.2, 0.6, 1.0, 0.8, none} << 3 << "cbdaefg";
        QTest::newRow("a tie goes by the list") << QList<Likely>{0.6, 0.9} << 2 << "abcdefg";
        QTest::newRow("as likely, by the list") << QList<Likely>{none, 0.7, 0.3, 0.7, 0.7} << 3 << "bdeacfg";
        // c is 2 + 1, a 0 + 2, g 6 + 0: the surest doesn't win from any place.
        QTest::newRow("far down") << QList<Likely>{0.6, 0.0, 0.7, 0.0, 0.0, 0.0, 1.0} << 3 << "acgbdef";
    }
    void confirmedPhotosComeFirst() {
        QFETCH(QList<chitra::Likely>, likely);
        QFETCH(int, confirmed);
        QFETCH(QString, order);
        const QStringList list{"a", "b", "c", "d", "e", "f", "g"};
        const QList<qsizetype> places = chitra::confirmedPlaces(likely);
        QCOMPARE(places.size(), confirmed);
        QCOMPARE(chitra::confirmedFirst(list, places).join(""), order);
    }

    void checkHelperAnswersForEachPhoto() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.answer({{"likely", QJsonObject{{"icloud:a", 0.9}, {"icloud:b", 0.0}, {"icloud:c", 1}}}});
        chitra::CheckHelper helper;
        QSignalSpy answered(&helper, &chitra::CheckHelper::answered), failed(&helper, &chitra::CheckHelper::failed);
        const auto ask = [&](const QString &text, const QStringList &photos) {
            const qsizetype before = answered.count();
            helper.ask(text, photos, checkCommand(dir));
            return QTest::qWaitFor([&] { return answered.count() > before; }, kWorkerMs)
                ? chitra::CheckHelper::likely(answered.last().first().toByteArray()) : QList<chitra::Likely>();
        };
        using Likely = QList<chitra::Likely>;
        QCOMPARE(ask("dogs", {"icloud:b", "icloud:x", "icloud:a"}), Likely({0.0, std::nullopt, 0.9}));
        QCOMPARE(ask("dogs", {"icloud:a", "icloud:c"}), Likely({0.9, 1.0})); // others: another question
        QCOMPARE(ask("dogs", {"icloud:c", "icloud:a"}), Likely({1.0, 0.9}));
        QCOMPARE(ask("cats", {"icloud:a", "icloud:c"}), Likely({0.9, 1.0}));
        QCOMPARE(ask("dogs", {"icloud:a", "icloud:c"}), Likely({0.9, 1.0})); // remembered
        QCOMPARE(worker.asked(), QStringList({"check dogs icloud:b icloud:x icloud:a", "check dogs icloud:a icloud:c",
                                              "check dogs icloud:c icloud:a", "check cats icloud:a icloud:c"}));
        QCOMPARE(worker.helpers().size(), 1);
        QCOMPARE(failed.count(), 0);
    }

    // One at a time: what nobody wants any more isn't asked, nor answered.
    void checkHelperAnswersOnlyTheLastQuestion() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.answer({{"likely", QJsonObject{{"icloud:a", 0.9}, {"icloud:b", 0.2}}}});
        worker.hold(true);
        chitra::CheckHelper helper;
        QSignalSpy answered(&helper, &chitra::CheckHelper::answered), failed(&helper, &chitra::CheckHelper::failed);
        helper.ask("dogs", {"icloud:a"}, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        helper.ask("cats", {"icloud:a"}, checkCommand(dir));
        helper.ask("cats", {"icloud:b"}, checkCommand(dir));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
        QCOMPARE(chitra::CheckHelper::likely(answered.first().first().toByteArray()), QList<chitra::Likely>({0.2}));
        QCOMPARE(worker.asked(), QStringList({"check dogs icloud:a", "check cats icloud:b"}));
        // Let go of, a question gets no answer, and the helper stays for the next.
        worker.hold(true);
        helper.ask("birds", {"icloud:a"}, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs);
        helper.stop();
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(worker.answered(), 3, kWorkerMs);
        helper.ask("fish", {"icloud:a"}, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 2, kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("check fish icloud:a"));
        QCOMPARE(worker.helpers().size(), 1);
        QCOMPARE(failed.count(), 0);
    }

    void checkHelperThatBreaksIsReplaced_data() {
        QTest::addColumn<QJsonObject>("how");
        QTest::addColumn<int>("problem");
        const int other = int(chitra::IndexProblem::Failed);
        QTest::newRow("dies") << QJsonObject{{"die", true}} << other;
        QTest::newRow("prints something else") << QJsonObject{{"garbled", true}} << other;
        QTest::newRow("too few") << QJsonObject{{"p", QJsonArray{0.9}}} << other;
        QTest::newRow("too many") << QJsonObject{{"p", QJsonArray{0.9, 0.9, 0.9}}} << other;
        QTest::newRow("none") << QJsonObject{{"p", QJsonValue::Null}} << other;
        QTest::newRow("no numbers") << QJsonObject{{"p", QJsonArray{0.9, "yes"}}} << other;
        QTest::newRow("no model") << QJsonObject{{"code", "checker_missing"}, {"exit", 19}} << int(chitra::IndexProblem::NoChecker);
        QTest::newRow("no GPU") << QJsonObject{{"code", "gpu_unavailable"}, {"exit", 20}} << other;
        QTest::newRow("busy GPU") << QJsonObject{{"code", "gpu_busy"}, {"exit", 21}} << int(chitra::IndexProblem::GpuBusy);
        QTest::newRow("no runtime") << QJsonObject{{"exit", 2}} << int(chitra::IndexProblem::NoRuntime);
    }
    void checkHelperThatBreaksIsReplaced() {
        QFETCH(QJsonObject, how);
        QFETCH(int, problem);
        const QStringList photos{"icloud:a", "icloud:b"};
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        chitra::CheckHelper helper;
        QSignalSpy answered(&helper, &chitra::CheckHelper::answered), failed(&helper, &chitra::CheckHelper::failed);
        // One that never worked isn't tried twice.
        worker.answer(how);
        helper.ask("first", photos, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWorkerMs);
        QCOMPARE(int(failed.first().first().value<chitra::IndexProblem>()), problem);
        QCOMPARE(worker.helpers().size(), 1);
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.helpers().last()), kWorkerMs);
        // One that did is replaced, once. What was wrong isn't remembered.
        worker.answer({});
        helper.ask("first", photos, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 2);
        worker.answer(how);
        helper.ask("second", photos, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.helpers().size(), 3, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 2, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 3);
        QCOMPARE(answered.count(), 1);
    }

    // #994: the window can load the model while the description is turned into a vector.
    void checkHelperStartsBeforeAQuestion() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.answer({{"likely", QJsonObject{{"icloud:a", 0.9}}}});
        chitra::CheckHelper helper;
        QSignalSpy answered(&helper, &chitra::CheckHelper::answered), failed(&helper, &chitra::CheckHelper::failed);
        helper.startEarly(checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.helpers().size(), 1, kWorkerMs);
        QCOMPARE(worker.asked(), QStringList());
        helper.startEarly(checkCommand(dir)); // one is enough
        helper.ask("dogs", {"icloud:a"}, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 1);
        // One that ends before it is asked anything is no news, and the next question starts another.
        QCOMPARE(::kill(pid_t(worker.helpers().first()), SIGKILL), 0);
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.helpers().first()), kWorkerMs);
        helper.ask("cats", {"icloud:a"}, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 2, kWorkerMs);
        QCOMPARE(worker.helpers().size(), 2);
        QCOMPARE(failed.count(), 0);
    }

    // One that hangs without a question is ended too, or it would keep its memory for as long as the app runs.
    void checkHelperThatHangsUnaskedIsEnded() {
        using namespace std::chrono_literals;
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.hold(true);
        chitra::CheckHelper busy(nullptr, chitra::CheckHelper::kDeadline, 200ms), helper(nullptr, chitra::CheckHelper::kDeadline, 400ms);
        QSignalSpy busyAnswered(&busy, &chitra::CheckHelper::answered), answered(&helper, &chitra::CheckHelper::answered);
        QSignalSpy failed(&helper, &chitra::CheckHelper::failed), unasked(&helper, &chitra::CheckHelper::failedUnasked);
        busy.startEarly(checkCommand(dir));
        busy.ask("dogs", {"icloud:a"}, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        // Its model never loads, and nothing is asked.
        worker.holdStart(true);
        helper.startEarly(checkCommand(dir));
        const qint64 stuck = helper.findChild<QProcess *>()->processId();
        QVERIFY(SearchWorker::lives(stuck));
        QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(stuck), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!helper.findChild<QProcess *>(), kWorkerMs);
        QCOMPARE(answered.count() + failed.count() + unasked.count(), 0);
        // By then the other one's time was up as well, but it has a question.
        QVERIFY(SearchWorker::lives(worker.helpers().first()));
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(busyAnswered.count(), 1, kWorkerMs);

        // A question starts another. Left alone after its answer it is ended too: by itself it would stay for 90 seconds.
        worker.holdStart(false);
        for (int i = 1; i <= 2; ++i) {
            helper.ask(QString::number(i), {"icloud:a"}, checkCommand(dir));
            const qint64 pid = helper.findChild<QProcess *>()->processId();
            QTRY_COMPARE_WITH_TIMEOUT(answered.count(), i, kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!helper.findChild<QProcess *>(), kWorkerMs);
        }
        QCOMPARE(failed.count() + unasked.count(), 0);
    }

    // What the answers were about has changed: they are asked for again, also the one that was under way.
    void checkHelperForgets() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.answer({{"likely", QJsonObject{{"icloud:a", 0.9}}}});
        chitra::CheckHelper helper;
        QSignalSpy answered(&helper, &chitra::CheckHelper::answered);
        const auto ask = [&] { helper.ask("dogs", {"icloud:a"}, checkCommand(dir)); };
        worker.holdChecks(true);
        ask();
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        helper.forget();
        worker.holdChecks(false);
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs); // whoever waits still gets it
        for (int i = 2; i <= 3; ++i) { // the next answer is remembered
            ask();
            QTRY_COMPARE_WITH_TIMEOUT(answered.count(), i, kWorkerMs);
            QCOMPARE(worker.asked().size(), 2);
        }
        helper.forget();
        ask();
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 4, kWorkerMs);
        QCOMPARE(worker.asked().size(), 3);
    }

    // A photo that had no image to look at may have one the next time.
    void checkHelperDoesNotRememberWhatItCouldNotLookAt() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.answer({{"likely", QJsonObject{{"icloud:a", 0.9}}}});
        chitra::CheckHelper helper;
        QSignalSpy answered(&helper, &chitra::CheckHelper::answered);
        const auto last = [&] { return chitra::CheckHelper::likely(answered.last().first().toByteArray()); };
        helper.ask("dogs", {"icloud:a", "icloud:b"}, checkCommand(dir));
        QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
        QCOMPARE(last(), QList<chitra::Likely>({0.9, std::nullopt}));
        worker.answer({{"likely", QJsonObject{{"icloud:a", 0.9}, {"icloud:b", 0.7}}}});
        for (int i = 2; i <= 3; ++i) { // then it is remembered
            helper.ask("dogs", {"icloud:a", "icloud:b"}, checkCommand(dir));
            QTRY_COMPARE_WITH_TIMEOUT(answered.count(), i, kWorkerMs);
            QCOMPARE(last(), QList<chitra::Likely>({0.9, 0.7}));
            QCOMPARE(worker.asked().size(), 2);
        }
    }

    // The catalog may change while the reader looks: what is counted is what the search then finds.
    void confirmedPhotosAreCountedAsTheyAreNow() {
        QTemporaryDir dir;
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(dir.path());
        const QString a = rows[0].id, b = rows[1].id, c = rows[2].id, d = rows[3].id;
        worker.find({a, b, c, d});
        const QHash<QString, chitra::Likely> checked{{"icloud:" + a, 0.1}, {"icloud:" + b, 0.9}, {"icloud:" + c, 0.8}, {"icloud:" + d, {}}};
        const auto search = [&](int limit, int offset) { return searchChecked(dir, {limit, offset}, &checked); };
        const auto summary = [](const QJsonObject &result) {
            return QStringLiteral("%1: %2 of %3").arg(idsOf(result).join(' ')).arg(result["confirmed_total"].toInt(-1)).arg(result["checked_total"].toInt(-1));
        };
        QCOMPARE(summary(search(10, 0)), QStringList({b, c, a, d}).join(' ') + ": 2 of 3");
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + b.toUtf8() + "';"));
        QCOMPARE(summary(search(10, 0)), QStringList({c, a, d}).join(' ') + ": 1 of 2");
        QCOMPARE(summary(search(1, 1)), a + ": 1 of 2");
        QCOMPARE(summary(search(10, 500)), QString(": 1 of 2"));
        QCOMPARE(summary(search(500, std::numeric_limits<int>::max())), QString(": 1 of 2"));
    }

    // A better match that a sync adds after the photos were looked at moves the last of them out of the first 20.
    void confirmedPhotoCountsWhenANewOneMovesItDown() {
        QTemporaryDir dir;
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 1, chitra::kCheckedPhotos + 1);
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(dir.path());
        QStringList ids;
        QList<double> scores;
        for (const SyncRow &row : rows) {
            ids << row.id;
            scores << 0.9 - 0.02 * double(scores.size());
        }
        worker.find(ids, scores);
        const QString added = ids.first(), last = ids.last();
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + added.toUtf8() + "';"));
        const QStringList before = idsOf(searchChecked(dir, {chitra::kCheckedPhotos, 0}, nullptr));
        QCOMPARE(before, ids.mid(1)); // what is looked at, with `last` at place 20
        QHash<QString, chitra::Likely> checked;
        for (const QString &id : before)
            checked.insert("icloud:" + id, id == last ? 0.9 : 0.1);
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 0 WHERE asset_id = '" + added.toUtf8() + "';"));

        const QStringList now = QStringList{last} + ids.first(chitra::kCheckedPhotos);
        for (const auto &[limit, offset] : {std::pair(50, 0), std::pair(1, 0), std::pair(1, 1), std::pair(5, 18)}) {
            const QJsonObject result = searchChecked(dir, {limit, offset}, &checked);
            QCOMPARE(idsOf(result), now.mid(offset, limit));
            QCOMPARE(result["confirmed_total"].toInt(-1), 1);
            QCOMPARE(result["checked_total"].toInt(-1), chitra::kCheckedPhotos);
            for (const QJsonValue &asset : result["assets"].toArray()) {
                const QString id = asset["id"].toString();
                QCOMPARE(asset["confirmed"], id == added ? QJsonValue(QJsonValue::Undefined) : QJsonValue(id == last));
            }
        }
    }

    // Only the first 40 places are put in order: the pages before, across and after that end are parts of one list.
    void pagesOfConfirmedPhotosAreOfOneOrder() {
        QTemporaryDir dir;
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 1, 60);
        QVERIFY(seedICloudCatalog(dir.filePath("catalog.db"), rows));
        SearchWorker worker(dir.path());
        QStringList ids;
        QList<double> scores;
        for (const SyncRow &row : rows) {
            ids << row.id;
            scores << 0.9 - 0.01 * double(scores.size());
        }
        worker.find(ids, scores);
        // New photos have moved the second one down since it was looked at, and the third one out of reach.
        const QHash<QString, chitra::Likely> checked{{"icloud:" + ids[5], 0.9}, {"icloud:" + ids[35], 0.9}, {"icloud:" + ids[52], 0.9}, {"icloud:" + ids[7], 0.1}};
        QStringList expected = ids;
        expected.move(5, 0);
        expected.move(35, 1);
        for (const int limit : {1, 7, 15, 39, 40, 41, 60}) {
            QStringList all;
            for (int offset = 0; offset < ids.size(); offset += limit) {
                const QJsonObject result = searchChecked(dir, {limit, offset}, &checked);
                all << idsOf(result);
                QCOMPARE(result["total"].toInt(), 60);
                QCOMPARE(result["confirmed_total"].toInt(-1), 2);
                QCOMPARE(result["checked_total"].toInt(-1), 3);
            }
            QCOMPARE(all, expected);
        }
        const QJsonObject deep = searchChecked(dir, {5, 50}, &checked), plain = searchChecked(dir, {5, 50}, nullptr);
        QCOMPARE(idsOf(deep), ids.mid(50, 5));
        QCOMPARE(deep["assets"], plain["assets"]);
    }

    void checkHelperEndsWhenIdle() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.helperIdlesFor(0.2);
        chitra::CheckHelper helper;
        QSignalSpy answered(&helper, &chitra::CheckHelper::answered), failed(&helper, &chitra::CheckHelper::failed);
        for (int i = 1; i <= 2; ++i) { // the next one starts another
            helper.ask(QString::number(i), {"icloud:a"}, checkCommand(dir));
            QTRY_COMPARE_WITH_TIMEOUT(answered.count(), i, kWorkerMs);
            QCOMPARE(worker.helpers().size(), i);
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(worker.helpers().last()), kWorkerMs);
        }
        QCOMPARE(failed.count(), 0);
    }

    // `check` runs under two uv processes, one inside the other: none of them is left, whatever ends it.
    void checkHelperLeavesNothingRunning_data() {
        QTest::addColumn<bool>("hangs");
        QTest::addColumn<bool>("timesOut"); // and is killed for that, or else goes with the object
        QTest::addColumn<bool>("frozen");   // so it can't end by itself
        QTest::newRow("answers") << false << false << false;
        QTest::newRow("hangs") << true << false << false;
        QTest::newRow("hangs for too long") << true << true << false;
        QTest::newRow("only a kill ends it") << false << false << true;
    }
    void checkHelperLeavesNothingRunning() {
        QFETCH(bool, hangs);
        QFETCH(bool, timesOut);
        QFETCH(bool, frozen);
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.answer({{"hang", hangs ? "dogs" : ""}});
        QVERIFY(startThroughAShell(dir) && startThroughAShell(dir));
        QList<qint64> chain;
        const auto cleanUp = qScopeGuard([&] { // a failed test leaves no frozen process either
            for (const qint64 pid : std::as_const(chain)) {
                if (SearchWorker::lives(pid))
                    ::kill(pid_t(pid), SIGKILL);
            }
        });
        {
            // Of the question alone: it is asked once all of them run.
            chitra::CheckHelper helper(nullptr, timesOut ? std::chrono::seconds(1) : chitra::CheckHelper::kDeadline);
            QSignalSpy answered(&helper, &chitra::CheckHelper::answered), failed(&helper, &chitra::CheckHelper::failed);
            helper.startEarly(checkCommand(dir));
            QVERIFY(waitForChain(dir, worker, &chain));
            QCOMPARE(SearchWorker::parentOf(chain.first()), QCoreApplication::applicationPid());
            helper.ask("dogs", {"icloud:a"}, checkCommand(dir));
            if (timesOut)
                QTRY_COMPARE_WITH_TIMEOUT(failed.count(), 1, kWorkerMs);
            else if (hangs)
                QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
            else
                QTRY_COMPARE_WITH_TIMEOUT(answered.count(), 1, kWorkerMs);
            if (!timesOut)
                QVERIFY(std::all_of(chain.cbegin(), chain.cend(), SearchWorker::lives));
            if (frozen)
                QCOMPARE(::kill(pid_t(chain.last()), SIGSTOP), 0);
        }
        for (const qint64 pid : std::as_const(chain))
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
    }

    void checkHelperEndsWithAKilledApp_data() {
        QTest::addColumn<bool>("hangs");
        QTest::newRow("waits") << false;
        QTest::newRow("hangs") << true;
    }
    void checkHelperEndsWithAKilledApp() {
        QFETCH(bool, hangs);
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        SearchWorker worker(opts.dataDir);
        worker.answer({{"hang", hangs ? "dogs" : ""}});
        QVERIFY(startThroughAShell(dir) && startThroughAShell(dir));
        QProcess app;
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert("CHITRA_TEST_APP_FOLDER", dir.path());
        environment.insert("CHITRA_TEST_APP_CHECKS", "1");
        app.setProcessEnvironment(environment);
        app.setProcessChannelMode(QProcess::MergedChannels);
        app.start(QCoreApplication::applicationFilePath(), {"SearchTests", "appToBeKilled"});
        QByteArray said;
        QTRY_VERIFY2_WITH_TIMEOUT((said += app.readAll()).contains("asks\n"), said, kWorkerMs);
        QList<qint64> chain;
        QVERIFY(waitForChain(dir, worker, &chain));
        QCOMPARE(SearchWorker::parentOf(chain.first()), app.processId());
        if (hangs)
            QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        else
            QTRY_VERIFY2_WITH_TIMEOUT((said += app.readAll()).contains("checked\n"), said, kWorkerMs);
        QVERIFY(std::all_of(chain.cbegin(), chain.cend(), SearchWorker::lives));
        app.kill(); // SIGKILL
        for (const qint64 pid : std::as_const(chain))
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(app.state(), QProcess::NotRunning, kWorkerMs);
    }

    // #994: with the switch on, the photos a description found are shown once the best of them are checked: those it
    // confirms first, then the others as they were. With it off nothing of that happens.
    void checkedMatchesComeFirst() {
        CheckedLibrary library;
        QVERIFY(library.make());
        chitra::Backend &backend = *library.backend;
        chitra::SearchController *search = library.search();
        SearchWorker &worker = *library.worker;
        const QString plain = CheckedLibrary::places(0, 25);

        search->setChecking(false);
        QCOMPARE(library.run("birds"), plain);
        QCOMPARE(search->confirmed(), -1);
        QCOMPARE(worker.asked(), QStringList{"describe birds"});
        QCOMPARE(worker.helpers().size(), 1);

        // Its process starts with the search. What is on screen stays until the answer.
        search->setChecking(true);
        library.confirm({{2, 0.6}, {7, 1.0}, {4, 0.9}, {5, 0.4}});
        backend.leaveSearch();
        const chitra::SnapshotPtr before = backend.rowModel()->snapshot();
        worker.hold(true);
        search->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(worker.helpers().size(), 2, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("describe dogs"));
        worker.holdChecks(true);
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs);
        QStringList first{"check", "dogs"};
        for (int place = 0; place < chitra::kCheckedPhotos; ++place)
            first << library.key(place);
        QCOMPARE(worker.asked().last(), first.join(' '));
        QCoreApplication::processEvents();
        QVERIFY(search->isRunning());
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(backend.rowModel()->snapshot(), before);
        worker.holdChecks(false);
        QVERIFY(library.ends());
        // Places 4, 7 and 2, by p 7, 4 and 2: the sums are 5, 7 and 4.
        QCOMPARE(library.shown(), "[Best matches] 2 4 7 [More matches] " + CheckedLibrary::places(0, 25, {2, 4, 7}));
        QCOMPARE(search->confirmed(), 3);
        QVERIFY(search->isRanked());
        // The picture of the recent search is its first photo.
        QTRY_VERIFY_WITH_TIMEOUT(search->suggestions()->recents().value(0).toMap().value("cover").toString().contains(library.rows[library.ranking[2]].id), kWorkerMs);

        // As in any results: the viewer, ranges and all of it go by what is shown.
        backend.openViewer(4);
        QCOMPARE(library.placeOf(backend.viewerAsset().value("compositeKey").toString()), 1);
        backend.stepViewer(-1);
        backend.stepViewer(-1);
        QCOMPARE(library.placeOf(backend.viewerAsset().value("compositeKey").toString()), 7);
        backend.closeViewer();
        backend.setFocusedIndex(1);
        backend.toggleSelected(1);
        backend.selectRangeTo(3);
        QStringList selected;
        for (int i = 0; i < 25; ++i) {
            if (backend.isSelected(i))
                selected << QString::number(library.placeOf(backend.rowModel()->compositeKeyAt(i)));
        }
        QCOMPARE(selected.join(' '), QString("4 7 0"));
        backend.selectAll();
        QCOMPARE(backend.selectedCount(), 25);
        backend.clearSelection();
        // A photo deleted since goes, and the rest stays in its place.
        QVERIFY(library.change("UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + library.rows[library.ranking[4]].id.toUtf8() + "';"));
        QTRY_COMPARE_WITH_TIMEOUT(library.shown(), "[Best matches] 2 7 [More matches] " + CheckedLibrary::places(0, 25, {2, 4, 7}), kWorkerMs);
        backend.leaveSearch();
        QVERIFY(library.change("UPDATE assets SET is_deleted = 0;"));
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 30, kWorkerMs);

        // None of them: as they were found.
        library.confirm({{2, 0.3}});
        QCOMPARE(library.run("cats"), plain);
        QCOMPARE(search->confirmed(), 0);
        // All there are.
        library.ranking = library.ranking.mid(0, 3);
        library.rank();
        library.confirm({{0, 0.9}, {1, 0.8}, {2, 0.7}});
        QCOMPARE(library.run("fish"), QString("[Best matches] 0 1 2"));
        // The same again is remembered. Other searches, and one that finds nothing, have nothing to check.
        QCOMPARE(library.run("fish"), QString("[Best matches] 0 1 2"));
        QCOMPARE(library.checks(), QStringList({"dogs", "cats", "fish"}));
        QVERIFY(library.run("\"exit\"").contains("January"));
        QCOMPARE(search->confirmed(), -1);
        library.ranking.clear();
        library.rank();
        QCOMPARE(library.run("nothing"), QString());
        QCOMPARE(library.checks().size(), 3);
        QCOMPARE(worker.helpers().size(), 2);
        QCOMPARE(library.logged(), QStringList());
    }

    // #994: whatever goes wrong with a check, the photos are shown as they were found, and Diagnostics says why.
    // After two in a row, or one without the reader, searches are checked no more. A full GPU passes.
    void aFailedCheckShowsWhatWasFound_data() {
        QTest::addColumn<QJsonObject>("how");
        QTest::addColumn<int>("most"); // checks
        QTest::newRow("dies") << QJsonObject{{"die", true}} << 2;
        QTest::newRow("prints something else") << QJsonObject{{"garbled", true}} << 2;
        QTest::newRow("too few answers") << QJsonObject{{"p", QJsonArray{0.9}}} << 2;
        QTest::newRow("no model") << QJsonObject{{"code", "checker_missing"}, {"exit", 1}} << 1;
        QTest::newRow("uv without the runtime") << QJsonObject{{"exit", 2}} << 2;
        QTest::newRow("no room on the GPU") << QJsonObject{{"code", "gpu_busy"}, {"exit", 1}} << 100;
    }
    void aFailedCheckShowsWhatWasFound() {
        QFETCH(QJsonObject, how);
        QFETCH(int, most);
        CheckedLibrary library;
        QVERIFY(library.make());
        const QString plain = CheckedLibrary::places(0, 25), checked = "[Best matches] 3 [More matches] " + CheckedLibrary::places(0, 25, {3});
        library.worker->checks(how);
        for (int search = 1; search <= 3; ++search) {
            QCOMPARE(library.run(QStringLiteral("dogs%1").arg(search)), plain);
            QCOMPARE(library.search()->confirmed(), -1);
            QCOMPARE(library.checks().size(), std::min(search, most));
            QCOMPARE(library.logged().size(), std::min(search, most));
        }
        library.confirm({{3, 0.9}});
        QCOMPARE(library.run("cats"), most > 3 ? checked : plain);
        // Turned off and on, it is tried again.
        library.search()->setChecking(false);
        library.search()->setChecking(true);
        QCOMPARE(library.run("fish"), checked);
    }

    // #994: the checker starts with the search. If it says at once that the reader isn't there, that is heard also when
    // nothing is asked: neither this search nor the next starts it again.
    void aMissingReaderIsNotStartedAgain_data() {
        QTest::addColumn<bool>("finds");
        QTest::newRow("photos to check") << true;
        QTest::newRow("nothing to check") << false;
    }
    void aMissingReaderIsNotStartedAgain() {
        QFETCH(bool, finds);
        CheckedLibrary library;
        QVERIFY(library.make());
        SearchWorker &worker = *library.worker;
        chitra::SearchController *search = library.search();
        const QString plain = CheckedLibrary::places(0, 25), checked = "[Best matches] 3 [More matches] " + CheckedLibrary::places(0, 25, {3});
        const QList<int> ranking = library.ranking;
        if (!finds)
            library.ranking.clear();
        library.rank();
        worker.checks({{"code", "checker_missing"}, {"exit", 19}, {"early", true}});
        // It says so before the description has its vector.
        worker.hold(true);
        search->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(worker.helpers().size(), 2, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!search->findChild<QProcess *>(), kWorkerMs);
        QVERIFY(search->isRunning());
        worker.hold(false);
        QVERIFY(library.ends());
        QCOMPARE(library.shown(), finds ? plain : QString());
        QCOMPARE(search->confirmed(), -1);
        QCOMPARE(worker.helpers().size(), 2);

        library.ranking = ranking;
        library.rank();
        QCOMPARE(library.run("cats"), plain);
        QCOMPARE(worker.helpers().size(), 2);
        QCOMPARE(library.checks(), QStringList());
        QCOMPARE(library.logged().size(), 1);
        // Turned off and on, it is tried again.
        library.confirm({{3, 0.9}});
        search->setChecking(false);
        search->setChecking(true);
        QCOMPARE(library.run("fish"), checked);
        QCOMPARE(worker.helpers().size(), 3);
    }

    // #994: what was said of the photos holds until they, or what the index knows of them, may have changed.
    void checksAreForgottenWithTheirPhotos() {
        CheckedLibrary library;
        QVERIFY(library.make());
        const auto best = [](int place) {
            return QStringLiteral("[Best matches] %1 [More matches] ").arg(place) + CheckedLibrary::places(0, 25, {place});
        };
        library.confirm({{3, 0.9}});
        QCOMPARE(library.run("dogs"), best(3));
        library.confirm({{5, 0.9}});
        QCOMPARE(library.run("dogs"), best(3));
        QCOMPARE(library.checks().size(), 1);
        library.search()->catalogChanged();
        QCOMPARE(library.run("dogs"), best(5));
        library.confirm({{7, 0.9}});
        library.search()->indexChanged();
        QCOMPARE(library.run("dogs"), best(7));
        QCOMPARE(library.checks().size(), 3);
        // A description means the same in any library.
        QCOMPARE(library.worker->asked().filter("describe "), QStringList{"describe dogs"});
    }

    // #994: no search waits longer than that for its check. What comes later is for the next time.
    void aSlowCheckIsNotWaitedFor() {
        CheckedLibrary library;
        QVERIFY(library.make());
        using namespace std::chrono_literals;
        chitra::SearchController *search = library.search();
        const QString plain = CheckedLibrary::places(0, 25), checked = "[Best matches] 3 [More matches] " + CheckedLibrary::places(0, 25, {3});
        library.confirm({{3, 0.9}});
        library.worker->holdChecks(true); // it never answers in time
        search->setCheckWait(0ms);
        QCOMPARE(library.run("dogs"), plain);
        QCOMPARE(search->confirmed(), -1);
        QCOMPARE(library.logged().size(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(library.checks(), QStringList{"dogs"}, kWorkerMs);
        // Its answer comes, to nobody.
        QVERIFY(library.letCheckAnswer());
        QCOMPARE(library.shown(), plain);
        library.setWait(10min);
        QCOMPARE(library.run("dogs"), checked); // it was remembered
        QCOMPARE(library.checks().size(), 1);
        QCOMPARE(library.worker->helpers().size(), 2);
    }

    // #994: two checks in a row without an answer end it, whatever came of them later. An answer starts the count again,
    // and a full GPU does nothing to it.
    void checksEndAfterTwoWithoutAnAnswer() {
        CheckedLibrary library;
        QVERIFY(library.make());
        using namespace std::chrono_literals;
        SearchWorker &worker = *library.worker;
        const QString plain = CheckedLibrary::places(0, 25), checked = "[Best matches] 3 [More matches] " + CheckedLibrary::places(0, 25, {3});
        int searches = 0;
        const auto run = [&] { return library.run(QStringLiteral("dogs%1").arg(++searches)); };
        const auto isTooSlow = [&] {
            const qsizetype before = library.checks().size();
            worker.holdChecks(true);
            library.setWait(0ms);
            const bool shown = run() == plain;
            library.setWait(10min);
            return shown && QTest::qWaitFor([&] { return library.checks().size() == before + 1; }, kWorkerMs);
        };
        const auto restart = [&] {
            library.search()->setChecking(false);
            library.search()->setChecking(true);
        };

        // It fails once nobody waits for it, so no search hears of that.
        QVERIFY(isTooSlow());
        worker.checks({{"die", true}});
        worker.holdChecks(false);
        QTRY_VERIFY_WITH_TIMEOUT(!library.search()->findChild<QProcess *>(), kWorkerMs);
        QVERIFY(isTooSlow());
        library.confirm({{3, 0.9}});
        worker.holdChecks(false);
        QCOMPARE(run(), plain);
        QCOMPARE(library.checks().size(), 2);

        // Slow twice, but it answered in between.
        restart();
        for (int i = 0; i < 2; ++i) {
            QVERIFY(isTooSlow());
            worker.holdChecks(false);
            QCOMPARE(run(), checked);
        }

        // A full GPU between two that are slow is no answer, and doesn't count either.
        QVERIFY(isTooSlow());
        QVERIFY(library.letCheckAnswer());
        worker.checks({{"code", "gpu_busy"}, {"exit", 1}});
        QCOMPARE(run(), plain);
        QCOMPARE(run(), plain);
        library.confirm({{3, 0.9}});
        QVERIFY(isTooSlow());
        worker.holdChecks(false);
        const qsizetype asked = library.checks().size();
        QCOMPARE(run(), plain);
        QCOMPARE(library.checks().size(), asked);
    }

    // #994: without the image of a single one of them nothing was checked, and nothing is said of them.
    void aCheckThatSawNothingIsNone() {
        CheckedLibrary library;
        QVERIFY(library.make());
        const QString plain = CheckedLibrary::places(0, 25);
        library.worker->checks({{"likely", QJsonObject{}}});
        for (const char *text : {"dogs", "cats", "birds"}) { // it does answer, so it is asked again
            QCOMPARE(library.run(text), plain);
            QCOMPARE(library.search()->confirmed(), -1);
        }
        QCOMPARE(library.checks().size(), 3);
        QCOMPARE(library.logged(), QStringList());
        library.worker->checks({{"likely", QJsonObject{{library.key(19), 0.1}}}});
        QCOMPARE(library.run("fish"), plain);
        QCOMPARE(library.search()->confirmed(), 0);
    }

    // #994: what replaces or ends a search ends its check, and an answer that comes then is for nobody.
    void aCheckEndsWithItsSearch() {
        CheckedLibrary library;
        QVERIFY(library.make());
        chitra::Backend &backend = *library.backend;
        chitra::SearchController *search = library.search();
        SearchWorker &worker = *library.worker;
        worker.checks({{"likely", QJsonObject{{"dogs " + library.key(3), 0.9}, {"cats " + library.key(5), 0.9}}}});
        QStringList ended;
        connect(search, &chitra::SearchController::found, this, [&](const chitra::SearchResultPtr &result) { ended << result->query.text; });
        const auto startChecking = [&](const QString &text) {
            const qsizetype before = library.checks().size();
            worker.holdChecks(true);
            search->run(text);
            return QTest::qWaitFor([&] { return library.checks().size() == before + 1; }, kWorkerMs);
        };
        QVERIFY(startChecking("dogs"));
        search->run("cats");
        QTRY_VERIFY_WITH_TIMEOUT(worker.asked().contains("describe cats"), kWorkerMs);
        worker.holdChecks(false);
        QVERIFY(library.ends());
        QCOMPARE(library.shown(), "[Best matches] 5 [More matches] " + CheckedLibrary::places(0, 25, {5}));
        QCOMPARE(ended, QStringList{"cats"});
        QCOMPARE(library.checks(), QStringList({"dogs", "cats"}));

        // Escape, and going somewhere else.
        int asked = 0;
        for (const std::function<void()> &leave : {std::function<void()>([&] { backend.leaveSearch(); }), {[&] { backend.setView("favorites"); }},
                                                   {[&] { backend.setView("all"); }}}) {
            const QString text = QStringLiteral("birds%1").arg(++asked);
            backend.leaveSearch();
            QVERIFY(startChecking(text));
            leave();
            QVERIFY(!search->isRunning());
            const QString view = backend.activeView();
            QVERIFY(library.letCheckAnswer());
            QCoreApplication::processEvents();
            QCOMPARE(backend.activeView(), view);
            QCOMPARE(ended.size(), 1);
        }

        // Turned off meanwhile, the search goes on without, and the process is gone.
        backend.setView("all");
        QVERIFY(startChecking("trees"));
        const QList<qint64> helpers = worker.helpers();
        QCOMPARE(helpers.size(), 2);
        search->setChecking(false);
        QVERIFY(library.ends());
        QCOMPARE(library.shown(), CheckedLibrary::places(0, 25));
        QCOMPARE(ended, QStringList({"cats", "trees"}));
        QTRY_COMPARE_WITH_TIMEOUT(int(SearchWorker::lives(helpers[0])) + int(SearchWorker::lives(helpers[1])), 1, kWorkerMs);
        // Closing the window during a check leaves nothing.
        search->setChecking(true);
        QVERIFY(startChecking("boats"));
        QCOMPARE(worker.helpers().size(), 3);
        library.backend.reset();
        for (const qint64 pid : worker.helpers())
            QTRY_VERIFY_WITH_TIMEOUT(!SearchWorker::lives(pid), kWorkerMs);
    }

    // #994: an index run that ends while the best matches are checked has the search start over at once, with what it finds
    // now: it waits for one check, and is shown once.
    void aCheckIsNotWaitedForTwice() {
        CheckedLibrary library;
        QVERIFY(library.make());
        chitra::SearchController *search = library.search();
        SearchWorker &worker = *library.worker;
        // It starts over before that check has ended: only the next one is waited for, and too slow.
        using namespace std::chrono_literals;
        worker.holdChecks(true);
        search->run("cats");
        QTRY_COMPARE_WITH_TIMEOUT(library.checks().size(), 1, kWorkerMs);
        search->runAgain();
        search->setCheckWait(0ms);
        QVERIFY(library.ends());
        QCOMPARE(library.shown(), CheckedLibrary::places(0, 25));
        QCOMPARE(library.logged().size(), 1);
        QVERIFY(library.letCheckAnswer());

        search->setCheckWait(10min);
        worker.holdChecks(true);
        QSignalSpy found(search, &chitra::SearchController::found);
        search->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(library.checks().size(), 2, kWorkerMs);
        std::reverse(library.ranking.begin(), library.ranking.end());
        library.rank();
        library.confirm({{3, 0.9}});
        search->runAgain();
        QVERIFY(search->isRunning());
        worker.holdChecks(false);
        QVERIFY(library.ends());
        QCOMPARE(library.shown(), "[Best matches] 3 [More matches] " + CheckedLibrary::places(0, 25, {3}));
        QCOMPARE(found.count(), 1);
        QCOMPARE(library.checks().size(), 3);
        // Shown, and run again with nothing new: the answer is remembered, and nothing moves.
        search->rerun();
        QVERIFY(library.ends());
        QCOMPARE(library.shown(), "[Best matches] 3 [More matches] " + CheckedLibrary::places(0, 25, {3}));
        QCOMPARE(library.checks().size(), 3);
    }

    void backendSearchWithoutAVectorFails() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        worker.answer({{"ids", QJsonArray{rows[0].id}}, {"silent", true}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        for (const char *typed : {"dogs", "\"exit\" dogs"}) {
            backend.leaveSearch();
            backend.search()->run(typed);
            QTRY_VERIFY_WITH_TIMEOUT(!backend.search()->isRunning(), kWorkerMs);
            QCOMPARE(backend.search()->problem(), QString("failed"));
            QCOMPARE(backend.rowModel()->totalAssets(), 0);
        }
        QCOMPARE(worker.asked().size(), 2);
    }

    // #993: a photo that wasn't chosen for its text has it all the same: by words, and as what raises a description's score.
    void searchFindsTheTextOfPhotosNotChosenForIt() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 1000, 1); // a rare word weighs less among fewer
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        QStringList ids;
        for (const SyncRow &row : rows)
            ids << row.id;
        SearchWorker worker(opts.dataDir);
        worker.find(ids, QList<double>(ids.size(), 0.05)); // none looks like the description
        const QString shirt = ids[700];
        QVERIFY(execSql(QDir(opts.dataDir).filePath("index.db"),
                        QString("UPDATE ocr SET state = 'skipped'; UPDATE ocr_text SET text = 'Zephyrine Quillon kir' "
                                "WHERE rowid = (SELECT id FROM ocr WHERE asset_id = '%1');").arg(shirt).toUtf8()));
        QString error;
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QVERIFY2(catalog.open(&error), qPrintable(error));
        chitra::IndexReader index(opts.dataDir);
        QVERIFY(index.open(true));
        chitra::query::IndexSearch words, described;
        words.words = "zephyrine";
        described.description = "zephyrine quillon kir";
        const qfloat16 vector[4] = {qfloat16(1.f), qfloat16(0.f), qfloat16(0.f), qfloat16(0.f)};
        described.vector = QByteArray(reinterpret_cast<const char *>(vector), sizeof(vector));
        QCOMPARE(catalog.search({}, {5, 0}, index, words, &error)["total"].toInt(), 1);
        for (const chitra::query::IndexSearch &wanted : {words, described}) {
            const QJsonObject found = catalog.search({}, {5, 0}, index, wanted, &error);
            QVERIFY2(error.isEmpty() && index.failure().code.isEmpty(), qPrintable(error + index.failure().message));
            QCOMPARE(found["assets"][0]["id"].toString(), shirt);
            QCOMPARE(found["assets"][0]["ocr"].toString(), QString("Zephyrine Quillon kir"));
        }
    }

    // A search nobody waits for any more ends early, wherever it is.
    void indexSearchStops() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 1000, 1);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        QVERIFY(execSql(QDir(opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        QStringList ids;
        for (const SyncRow &row : rows)
            ids << row.id;
        worker.people({{"p1", 900}});
        worker.find(ids, QList<double>(ids.size(), 0.5));
        bool stop = false;
        chitra::IndexReader index(opts.dataDir);
        index.setStop([&stop] { return stop; });
        QVERIFY(index.open(true));
        QByteArray vector;
        QVERIFY(index.storedVector("icloud", ids.first(), &vector));
        QVector<chitra::IndexReader::TextMatch> texts;
        QVERIFY(index.findText("exit", &texts));
        QCOMPARE(texts.size(), ids.size());

        QString error;
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QVERIFY2(catalog.open(&error), qPrintable(error));
        chitra::query::IndexSearch wanted;
        wanted.vector = vector;
        QCOMPARE(catalog.match({}, index, wanted, 10, &error).total, ids.size());
        QCOMPARE(error, QString());
        stop = true;
        QCOMPARE(catalog.match({}, index, wanted, 10, &error).total, 0); // while it reads the catalog
        QVERIFY(!error.isEmpty());
        QCOMPARE(index.failure().code, QString());
        QVERIFY(!index.findText("exit", &texts));
        QCOMPARE(index.failure().code, QString("cancelled"));

        // The same for a question about people, wherever that is stopped: at each time it asks in turn.
        const QVector<QStringList> ben{{"Ben"}};
        int asked = 0, stopAt = -1;
        const auto ask = [&](bool counts) {
            chitra::IndexReader reader(opts.dataDir);
            asked = 0;
            reader.setStop([&] { return stopAt >= 0 && asked++ >= stopAt; });
            error.clear();
            if (!reader.open(false))
                return reader.failure().code;
            if (counts)
                catalog.countPhotos(chitra::Library::Both, reader, &error);
            else
                catalog.search({}, {}, reader, {"exit", vector, {}, {}, ben}, &error);
            return !reader.failure().code.isEmpty() ? reader.failure().code : error.isEmpty() ? QString("answered") : QString("cancelled");
        };
        for (const bool counts : {false, true}) {
            stopAt = -1;
            QCOMPARE(ask(counts), QString("answered"));
            QVERIFY2(error.isEmpty(), qPrintable(error));
            stopAt = std::numeric_limits<int>::max();
            QCOMPARE(ask(counts), QString("answered"));
            const int times = asked;
            QVERIFY2(times > 10, qPrintable(QString::number(times)));
            for (stopAt = 0; stopAt < times; stopAt += std::max(1, times / 40)) {
                QCOMPARE(ask(counts), QString("cancelled"));
                QVERIFY(asked <= stopAt + 5); // it doesn't go on after that
            }
        }
        error.clear(); // the catalog is as it was
        QVERIFY(!catalog.search({}, {}, &error).isEmpty());
        QCOMPARE(error, QString());
    }

    // Also while another process keeps the index to itself.
    void indexSearchStopsWaiting() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.holdIndex(true);
        chitra::IndexReader index(dir.path());
        int asked = 0;
        index.setStop([&asked] { return ++asked > 3; });
        QVERIFY(!index.open(false));
        QCOMPARE(index.failure().code, QString("cancelled"));
        worker.holdIndex(false);
        chitra::IndexReader again(dir.path());
        QVERIFY(again.open(false));
    }

    // #560: what the worker answered when it still did, for a library with everything in it that matters to
    // who is taken for whom (search_library.py): the app finds the same photos in the same order.
    void searchAnswersAreTheWorkersOwn() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path()); // for its environment
        worker.removeIndex();
        qputenv("CHITRA_INDEX_FACE_MODEL", "fake-faces 4 0.9");
        QProcess make;
        make.start("python3", {sourcePath("tests/search_library.py"), dir.path()});
        QVERIFY(make.waitForFinished(kWorkerMs));
        QVERIFY2(make.exitCode() == 0, (make.readAllStandardOutput() + make.readAllStandardError()).constData());
        const QString data = dir.filePath("data"), cache = dir.filePath("cache");
        QFile file(sourcePath("tests/search_answers.json"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject answers = QJsonDocument::fromJson(file.readAll()).object();
        QString error;
        chitra::query::Catalog catalog(data, cache);
        QVERIFY2(catalog.open(&error), qPrintable(error));

        QVERIFY(answers["questions"].toArray().size() > 50);
        for (const QJsonValue &question : answers["questions"].toArray()) {
            const QByteArray what = QJsonDocument(QJsonObject{{"people", question["people"]}, {"like", question["like"]}, {"ocr", question["ocr"]},
                {"vector", question["vector"]}, {"from", question["from"]}, {"min_person", question["min_person"]}}).toJson(QJsonDocument::Compact);
            chitra::query::IndexSearch wanted;
            wanted.words = question["ocr"].toString();
            for (const QJsonValue &any : question["people"].toArray())
                wanted.people << any.toVariant().toStringList();
            if (question["min_person"].isDouble())
                wanted.minPerson = question["min_person"].toDouble();
            wanted.surestFirst = !wanted.people.isEmpty();
            wanted.withoutId = question["like"].toString();
            chitra::query::Filters filters;
            filters.from = QDate::fromString(question["from"].toString(), Qt::ISODate);
            filters.to = QDate::fromString(question["to"].toString(), Qt::ISODate);
            chitra::IndexReader index(data);
            QVERIFY2(index.open(!wanted.words.isEmpty()), qPrintable(index.failure().message));
            if (question["vector"].isString())
                wanted.vector = QByteArray::fromBase64(question["vector"].toString().toLatin1());
            QJsonObject found;
            error.clear();
            if (wanted.withoutId.isEmpty() || index.storedVector("icloud", wanted.withoutId, &wanted.vector))
                found = catalog.search(filters, {500, 0}, index, wanted, &error);
            if (question["error"].isObject()) {
                QVERIFY2(index.failure().code == question["error"]["code"].toString(), what + " " + index.failure().code.toUtf8());
                if (index.failure().code != "not_indexed") // of which each has its own
                    QVERIFY2(index.failure().message == question["error"]["message"].toString(), what + " " + index.failure().message.toUtf8());
                continue;
            }
            QVERIFY2(error.isEmpty() && index.failure().code.isEmpty(), what + " " + index.failure().message.toUtf8() + error.toUtf8());
            // Of photos with the same text, or the same score, those in the order of their id.
            QJsonArray photos = found["assets"].toArray();
            while (!photos.isEmpty() && photos.last()["partial"].toBool()) // after them, and not in the answers (#992)
                photos.removeLast();
            const QJsonArray expected = question["photos"].toArray();
            const bool onlyWords = wanted.vector.isEmpty() && wanted.people.isEmpty();
            if (onlyWords) {
                QVector<QJsonValue> sorted(photos.begin(), photos.end());
                std::sort(sorted.begin(), sorted.end(), [](const QJsonValue &a, const QJsonValue &b) { return a["id"].toString() < b["id"].toString(); });
                photos = {};
                for (const QJsonValue &photo : std::as_const(sorted))
                    photos << photo;
            }
            QVERIFY2(photos.size() == expected.size() && found["total"].toInt() - found["partial_total"].toInt() == expected.size(),
                     what + " " + QByteArray::number(photos.size()) + " " + QByteArray::number(expected.size()));
            for (qsizetype i = 0; i < photos.size(); ++i) {
                const QJsonArray row = expected[i].toArray();
                const QJsonObject photo = photos[i].toObject();
                qsizetype at = 0; // id, score, person, ocr: those there are
                const QByteArray where = what + " at " + QByteArray::number(i) + ": " + QJsonDocument(photo).toJson(QJsonDocument::Compact)
                    + " for " + QJsonDocument(row).toJson(QJsonDocument::Compact);
                QVERIFY2(photo["id"] == row[at++], where);
                if (!wanted.vector.isEmpty()) // the worker's sums were numpy's
                    QVERIFY2(qAbs(photo["score"].toDouble() - row[at++].toDouble()) < 1.1e-6, where);
                if (!wanted.people.isEmpty())
                    QVERIFY2(qAbs(photo["person"].toDouble() - row[at++].toDouble()) < 1.1e-6, where);
                if (!wanted.words.isEmpty())
                    QVERIFY2(photo["ocr"] == row[at++], where);
                QCOMPARE(row.size(), at);
            }
            QVERIFY2(found["person_weak"].toArray() == question["weak"].toArray(), what);
        }

        for (const QJsonValue &expected : answers["counts"].toArray()) {
            const QString of = expected["library"].toString();
            chitra::IndexReader index(data);
            QVERIFY(index.open(false));
            const auto counts = catalog.countPhotos(of == "both" ? chitra::Library::Both : of == "shared" ? chitra::Library::Shared
                                                                                                        : chitra::Library::Personal, index, &error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QHash<QString, int> photos;
            for (const QJsonValue &person : expected["people"].toArray()) {
                if (!person["photos"].isNull())
                    photos.insert(person["id"].toString(), person["photos"].toInt());
            }
            QCOMPARE(counts.photos, photos);
            QCOMPARE(counts.lookedAt, expected["looked_at"].toInt());
            QCOMPARE(counts.of, expected["of"].toInt());
        }
    }

    // #560: which faces and reference pictures count.
    void personSearchGoesByCurrentFaces() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 1);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db"), indexPath = QDir(opts.dataDir).filePath("index.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben'), ('icloud', 'p2', 'Cy');"
                                "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'c1', 'p1', 1);"));
        const QString picture = chitra::CacheManager::faceCropPath(opts.cacheDir, "c1");
        QVERIFY(QDir().mkpath(QFileInfo(picture).path()) && write(picture, "one"));
        SearchWorker worker(opts.dataDir);
        worker.faces("p2", {rows[0].id, rows[1].id}, 0.48);
        worker.faces("p1", {rows[0].id, rows[2].id}, 0.55);
        QString error;
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QVERIFY2(catalog.open(&error), qPrintable(error));
        // What was found, or the code of what was wrong; then whose matches are doubtful.
        const auto find = [&](const QVector<QStringList> &people, std::optional<double> least = {}) {
            chitra::IndexReader index(opts.dataDir);
            chitra::query::IndexSearch wanted;
            wanted.people = people;
            wanted.minPerson = least;
            error.clear();
            if (!index.open(false))
                return index.failure().code;
            const chitra::query::Matches matches = catalog.match({}, index, wanted, 100, &error);
            QStringList out;
            for (const auto &photo : matches.photos)
                out << photo.id;
            return index.failure().code + out.join(' ') + (matches.weakPeople.isEmpty() ? QString() : " doubtful: " + matches.weakPeople.join(','));
        };
        QCOMPARE(find({{"Ben"}}), rows[0].id + ' ' + rows[2].id);
        QCOMPARE(find({{"cy"}}), rows[0].id + ' ' + rows[1].id + " doubtful: cy");
        QCOMPARE(find({{"Ben"}, {"Cy"}}), rows[0].id + " doubtful: Cy");
        QCOMPARE(find({{"Ben", "Cy"}}), rows[0].id + ' ' + rows[1].id + ' ' + rows[2].id);
        QCOMPARE(find({{"Cy"}}, 0.5), QString());
        // 0.46 alike at least, as the worker's own model has it.
        worker.faces("p2", {rows[1].id}, 0.44);
        QCOMPARE(find({{"Cy"}}), QString());
        QCOMPARE(find({{"Cy"}}, 0.4), rows[1].id + " doubtful: Cy");
        worker.faces("p2", {rows[0].id, rows[1].id});

        // Faces found by another model can't be compared.
        QVERIFY(execSql(indexPath, "UPDATE face_photos SET model = 'older' WHERE asset_id = '" + rows[0].id.toUtf8() + "';"));
        QCOMPARE(find({{"Ben"}}), rows[2].id);
        const auto counted = [&] {
            chitra::IndexReader index(opts.dataDir);
            QString wrong;
            const auto counts = index.open(false) ? catalog.countPhotos(chitra::Library::Both, index, &wrong) : chitra::IndexReader::PeopleCounts();
            return QStringLiteral("%1 %2 of %3/%4").arg(counts.photos.value("p1", -1)).arg(counts.photos.value("p2", -1)).arg(counts.lookedAt).arg(counts.of);
        };
        QCOMPARE(counted(), QString("1 1 of 5/6"));

        // Another picture of Ben, which no build has looked at, says nothing; nor does the one it replaced.
        QVERIFY(write(picture, "another"));
        QCOMPARE(find({{"Ben"}}), QString("face_crops_unread"));
        QCOMPARE(counted(), QString("-1 1 of 5/6"));
        QCOMPARE(find({{"Ben", "Cy"}}), rows[1].id);
        QVERIFY(QFile::remove(picture)); // gone from the cache: then what is known of it holds
        QCOMPARE(find({{"Ben"}}), rows[2].id);
        // One of two pictures is enough. The other isn't here, so a build couldn't look at it.
        QVERIFY(execSql(dbPath, "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud', 'c0', 'p1', 1);"));
        QCOMPARE(find({{"Ben"}}), rows[2].id);
        QVERIFY(execSql(indexPath, "DELETE FROM face_crops WHERE crop_id = 'c1';"));
        QCOMPARE(find({{"Ben"}}), QString("no_face_crops"));
    }

    // #679: once a build has named every face, a search and People look the names up, with their scores.
    void personSearchGoesByStoredNames() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 1);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name, merge_target) VALUES ('icloud', 'p1', 'Ben', ''), "
                                "('icloud', 'p2', 'Cy', ''), ('icloud', 'p3', 'Dee', ''), ('icloud', 'p4', 'Eve', '');"));
        SearchWorker worker(opts.dataDir);
        worker.faces("p1", {rows[0].id, rows[2].id}, 0.55);
        worker.faces("p2", {rows[0].id, rows[1].id}, 0.48);
        QString error;
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const QVector<QStringList> &people, std::optional<double> least = {}) {
            chitra::IndexReader index(opts.dataDir);
            chitra::query::IndexSearch wanted;
            wanted.people = people;
            wanted.minPerson = least;
            error.clear();
            if (!index.open(false))
                return index.failure().code;
            const chitra::query::Matches matches = catalog.match({}, index, wanted, 100, &error);
            QStringList out;
            for (const auto &photo : matches.photos)
                out << QStringLiteral("%1:%2").arg(std::find_if(rows.begin(), rows.end(), [&](const SyncRow &row) { return row.id == photo.id; })
                                                       - rows.begin()).arg(QString::number(photo.person.value_or(-1), 'g', 2));
            out.sort();
            return index.failure().code + out.join(' ') + (matches.weakPeople.isEmpty() ? QString() : " doubtful: " + matches.weakPeople.join(','));
        };
        const auto counted = [&] {
            chitra::IndexReader index(opts.dataDir);
            QString wrong;
            const auto counts = index.open(false) ? catalog.countPhotos(chitra::Library::Both, index, &wrong) : chitra::IndexReader::PeopleCounts();
            QStringList out;
            for (const char *person : {"p1", "p2", "p3", "p4"})
                out << QString::number(counts.photos.value(person, -1));
            return out.join(' ') + wrong;
        };
        QCOMPARE(find({{"Ben"}}), QString("0:0.55 2:0.55"));
        QCOMPARE(counted(), QString("2 2 -1 -1"));

        // Who the faces were given to: Ben's confirmed face, one reached along a link, Cy's, and Eve, who has no
        // reference picture but a face somebody confirmed. Dee was named, and has since been merged into Ben.
        worker.names({{"p1", rows[1].id, 1}, {"p1", rows[3].id, 0.7}, {"p3", rows[4].id, 0.9}, {"p2", rows[0].id, 0.48},
                      {"p4", rows[5].id, 1}});
        QVERIFY(execSql(dbPath, "UPDATE people SET merge_target = 'p1' WHERE person_id = 'p3';"));
        QCOMPARE(find({{"Ben"}}), QString("1:1 3:0.7 4:0.9"));
        QCOMPARE(find({{"Ben"}}, 0.8), QString("1:1 4:0.9"));
        QCOMPARE(find({{"Ben"}}, 0.2), QString("1:1 3:0.7 4:0.9")); // nothing more: who isn't named isn't anybody's
        QCOMPARE(find({{"Cy"}}), QString("0:0.48 doubtful: Cy"));
        QCOMPARE(find({{"Ben"}, {"Cy"}}), QString(" doubtful: Cy")); // in no photo together
        QCOMPARE(find({{"Ben", "Cy"}}), QString("0:0.48 1:1 3:0.7 4:0.9"));
        QCOMPARE(find({{"Eve"}}), QString("5:1"));
        QCOMPARE(counted(), QString("3 1 -1 1")); // as many as a search finds; Dee is Ben's

        // Cy turns out to be a pet, and Dee is merged into Cy: the names a build gave their faces count for nobody.
        QVERIFY(execSql(dbPath, "UPDATE people SET detection_type = 3 WHERE person_id = 'p2'; "
                                "UPDATE people SET merge_target = 'p2' WHERE person_id = 'p3';"));
        QCOMPARE(find({{"Cy"}}), QString("pets_not_supported"));
        QCOMPARE(find({{"Ben"}}), QString("1:1 3:0.7"));
        QCOMPARE(counted(), QString("2 -1 -1 1"));
        QVERIFY(execSql(dbPath, "UPDATE people SET detection_type = NULL WHERE person_id = 'p2'; "
                                "UPDATE people SET merge_target = 'p1' WHERE person_id = 'p3';"));

        // Names of another face model's faces mean nothing: as before they were stored.
        worker.names({{"p1", rows[1].id, 1}}, "older");
        QCOMPARE(find({{"Ben"}}), QString("0:0.55 2:0.55"));
        QCOMPARE(find({{"Eve"}}), QString("no_face_crops"));
        QCOMPARE(counted(), QString("2 2 -1 -1"));
    }

    // #560: "looked at" counts the photos that are still what the index saw, as the worker's build has it.
    void peopleCountPhotosAsTheyAreNow() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db"), indexPath = QDir(opts.dataDir).filePath("index.db");
        const struct {
            const char *what;
            const char *photo;  // as it is now
            const char *seen;   // the key of the larger image it was looked at in. %1: the photo's own
            bool isCurrent;
        } cases[] = {
            {"in its thumbnail", "", nullptr, true},
            {"in the medium of an edit", "edited_checksum = 'e'", "e", true},
            {"edited again", "edited_checksum = 'e2'", "e", false},
            {"no edit any more", "", "e", false},
            {"in a medium without a checksum", "", "%1", true},
            {"the same, edited", "edited_checksum = 'e', has_adjustments = 1", "%1", true},
            {"in its original", "", "original:o-%2", true},
            {"in another original", "", "original:o", false},
            {"in an original without a checksum", "", "original:%1", true},
            {"in its original, edited since", "has_adjustments = 1", "original:o-%2", false},
            {"in one without a checksum, edited since", "has_adjustments = 1", "original:%1", false},
            {"an original's key as a medium's", "", "o-%2", false},
        };
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 30), int(std::size(cases)) + 3, 1);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(opts.dataDir);
        worker.people({});
        // Two videos, and a photo with another thumbnail: neither is a photo that was looked at.
        const QByteArray last = rows.last().id.toUtf8(), video = rows[rows.size() - 2].id.toUtf8(), clip = rows[rows.size() - 3].id.toUtf8();
        QVERIFY(execSql(dbPath, "UPDATE masters SET thumb_checksum = 'new' WHERE master_id = 'm-" + last + "';"
                                "UPDATE masters SET item_type = 'video' WHERE master_id = 'm-" + video + "';"
                                "UPDATE assets SET media_kinds = 1 WHERE asset_id = '" + clip + "';"));
        const auto counted = [&] {
            chitra::IndexReader index(opts.dataDir);
            chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
            QString error;
            if (!catalog.open(&error) || !index.open(false))
                return error + index.failure().message;
            const auto counts = catalog.countPhotos(chitra::Library::Both, index, &error);
            return QStringLiteral("%1 of %2%3").arg(counts.lookedAt).arg(counts.of).arg(error);
        };
        const int photos = int(std::size(cases));
        QCOMPARE(counted(), QStringLiteral("%1 of %2").arg(photos).arg(photos + 1));
        // One at a time, so that no two mistakes make up for each other.
        for (int i = 0; i < photos; ++i) {
            const QByteArray id = rows[i].id.toUtf8();
            const QByteArray key = cases[i].seen ? "'" + QByteArray(cases[i].seen).replace("%1", "icloud|" + id).replace("%2", id) + "'" : QByteArray("NULL");
            if (*cases[i].photo)
                QVERIFY(execSql(dbPath, QByteArray("UPDATE assets SET ") + cases[i].photo + " WHERE asset_id = '" + id + "';"));
            QVERIFY(execSql(indexPath, "UPDATE face_photos SET medium_key = " + key + " WHERE asset_id = '" + id + "';"));
            QVERIFY2(counted() == QStringLiteral("%1 of %2").arg(photos - !cases[i].isCurrent).arg(photos + 1), qPrintable(cases[i].what + (": " + counted())));
            QVERIFY(execSql(indexPath, "UPDATE face_photos SET medium_key = NULL;"));
        }
    }

    // #560: a name is the same in any case, as the worker had it (Python's casefold), also where that takes more letters.
    void personSearchFoldsNames() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 1, 1);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'x');"));
        SearchWorker worker(opts.dataDir);
        worker.faces("p1", {rows[0].id});
        const struct {
            const char *name, *asked;
            bool same;
        } names[] = {{"Groß", "GROSS", true}, {"GROẞ", "groß", true}, {"Ste\uFB03", "steffi", true}, {"İpek", "i\u0307pek", true},
                     {"Işık", "Isik", false}, {"ΣΊΣΥΦΟΣ", "Σίσυφος", true}, {"Zoe\u0308", "ZOË", true}, {"Ana  Díaz", " ana díaz ", true}, {"Ana", "An", false}};
        for (const auto &name : names) {
            QVERIFY(execSql(dbPath, QByteArray("UPDATE people SET full_name = '") + name.name + "';"));
            QString error;
            chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
            QVERIFY2(catalog.open(&error), qPrintable(error));
            chitra::IndexReader index(opts.dataDir);
            QVERIFY(index.open(false));
            QVERIFY2(catalog.canFind({{QString::fromUtf8(name.asked)}}, index, &error) == name.same, name.asked);
            QCOMPARE(index.failure().code, QString(name.same ? "" : "unknown_person"));
        }
    }

    // #560: a description with a person looks at the index first. While that is locked, a newer search doesn't wait for it.
    void backendSearchStopsWaitingForTheIndex() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("s", QDate(2025, 1, 3), 2, 2)));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        worker.faces("p1", {});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        worker.holdIndex(true);
        backend.search()->run("Ben dogs");
        QTest::qWait(50); // it waits by now, most likely; nothing says so
        backend.search()->run("2025"); // needs no index
        // Less than the 30 seconds that the first one would wait.
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), 15000);
        QCOMPARE(backend.totalCount(), 4);
        QCOMPARE(worker.asked(), QStringList());
        worker.holdIndex(false);
    }

    // #560: only what is shown is kept of a search with a person and a description.
    void indexSearchKeepsOnlyThePage() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 50, 1);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        QStringList ids;
        for (const SyncRow &row : rows)
            ids << row.id;
        worker.find(ids);
        worker.people({{"p1", 40}});
        QString error;
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QVERIFY2(catalog.open(&error), qPrintable(error));
        chitra::IndexReader index(opts.dataDir);
        QVERIFY(index.open(true));
        chitra::query::IndexSearch wanted;
        wanted.people = {{"p1"}};
        for (const bool described : {false, true}) {
            if (described)
                QVERIFY(index.storedVector("icloud", ids.first(), &wanted.vector));
            const chitra::query::Matches matches = catalog.match({}, index, wanted, 7, &error);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(matches.photos.size(), 7);
            QCOMPARE(matches.total, 40);
        }
    }

    // #663: the first page for a description says what a place and the dates left out.
    void descriptionSaysWhatFiltersLeaveOut() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        const QStringList ids{"london", "saved", "savedLongAgo", "half", "paris", "savedToo", "savedWeak", "parisWeak"};
        const QList<double> scores{0.2, 0.15, 0.14, 0.12, 0.11, 0.1, 0.08, 0.05};
        const QList<QDate> days{{2025, 1, 4}, {2025, 1, 8}, {2024, 12, 1}, {2025, 1, 5}, {2025, 1, 10}, {2025, 1, 7}, {2025, 1, 6}, {2025, 1, 9}};
        QVector<SyncRow> rows;
        for (qsizetype i = 0; i < ids.size(); ++i)
            rows.append({ids[i], dayNumber(days[i]), QDateTime(days[i], QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch()});
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 48.857, longitude = 2.352 WHERE asset_id IN ('paris', 'parisWeak');"
                                "UPDATE assets SET latitude = 51.507, longitude = -0.128 WHERE asset_id = 'london';"
                                "UPDATE assets SET latitude = 48.857 WHERE asset_id = 'half';" // no location either
                                // A town no map knows, which only these photos are named after (#788).
                                "INSERT INTO asset_towns (asset_row, latitude, longitude, town) SELECT rowid, latitude, longitude, "
                                "'Lutetia' FROM assets WHERE asset_id IN ('paris', 'parisWeak');"));
        SearchWorker worker(opts.dataDir);
        worker.find(ids, scores);
        namespace query = chitra::query;
        query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        chitra::IndexReader index(opts.dataDir);
        QVERIFY(index.open(false));
        const qfloat16 one[4] = {qfloat16(1.f), qfloat16(0.f), qfloat16(0.f), qfloat16(0.f)};
        query::IndexSearch wanted;
        wanted.vector = QByteArray(reinterpret_cast<const char *>(one), sizeof(one));
        wanted.description = "dogs";
        const auto search = [&](const query::Filters &filters, std::optional<double> minScore = {}, const query::Page &page = {}) {
            wanted.minScore = minScore;
            const QJsonObject result = catalog.search(filters, page, index, wanted, &error);
            if (!error.isEmpty())
                qFatal("%s", qPrintable(error));
            return result;
        };
        const auto left = [&](int total, const QString &best) { // the score as the index has it
            const float score = float(qfloat16(float(scores[ids.indexOf(best)])));
            return QJsonValue(QJsonObject{{"total", total}, {"best_score", chitra::IndexReader::rounded(score)}});
        };
        const QString unlocated = "no_location", elsewhere = "without_place_and_dates";
        const QJsonValue absent(QJsonValue::Undefined);

        query::Filters paris, near, town, places;
        paris.places = {"Paris"};
        near.near = query::LatLon{48.857, 2.352};
        town.places = {"Lutetia"};
        places.places = {"Lutetia", "Paris"};
        for (query::Filters filters : {paris, near, town, places}) {
            QJsonObject found = search(filters);
            QCOMPARE(cliIds(found), (QStringList{"paris", "parisWeak"}));
            QCOMPARE(found.value(unlocated), left(4, "saved"));
            QCOMPARE(found.value(elsewhere), absent);
            QCOMPARE(search(filters, 0.01).value(unlocated), left(4, "saved")); // the floor stays
            QCOMPARE(search(filters, 0.105).value(unlocated), left(3, "saved"));
            QCOMPARE(search(filters, 0.105).value(elsewhere), absent);
            filters.from = QDate(2025, 1, 1); // the other filters count
            QCOMPARE(search(filters).value(unlocated), left(3, "saved"));
            filters.to = QDate(2025, 1, 7);
            QCOMPARE(search(filters).value(unlocated), left(2, "half"));
            filters.from = filters.to = QDate(2025, 1, 6); // only one below the floor
            QCOMPARE(search(filters).value(unlocated), absent);

            // Nothing good in the place on that day.
            filters.from = filters.to = QDate(2025, 1, 9);
            found = search(filters);
            QCOMPARE(cliIds(found), QStringList{"parisWeak"});
            QCOMPARE(found.value(unlocated), absent);
            QCOMPARE(found.value(elsewhere), left(6, "london"));
            QCOMPARE(search(filters, 0.01).value(elsewhere), left(6, "london"));
            QCOMPARE(search(filters, 0.09).value(elsewhere), left(6, "london")); // an empty result
            QCOMPARE(search(filters, 0.13).value(elsewhere), left(3, "london"));
            QCOMPARE(search(filters, 0.3).value(elsewhere), absent);
            filters.favorite = true;
            QCOMPARE(search(filters).value(elsewhere), absent);
        }
        QCOMPARE(search(paris, 0.13).value(elsewhere), left(3, "london")); // "paris" itself is below that

        // Dates alone.
        query::Filters day;
        day.from = day.to = QDate(2025, 1, 6);
        QJsonObject found = search(day);
        QCOMPARE(cliIds(found), QStringList{"savedWeak"});
        QCOMPARE(found.value(unlocated), absent);
        QCOMPARE(found.value(elsewhere), left(6, "london"));
        day.noLocation = true; // which stays
        QCOMPARE(search(day).value(elsewhere), left(4, "saved"));
        day.noLocation = false;
        day.to = QDate(2025, 1, 7); // "savedToo" is good
        QCOMPARE(search(day).value(elsewhere), absent);

        // Not on a later page, nor without a place and dates, nor for a likeness.
        const auto silent = [&](const QJsonObject &result) { return !result.contains(unlocated) && !result.contains(elsewhere); };
        day.to = day.from;
        QVERIFY(silent(search(paris, {}, {1, 1})));
        QVERIFY(silent(search(day, {}, {1, 1})));
        QVERIFY(silent(search({}, 0.3)));
        wanted.description.clear();
        QVERIFY(silent(search(paris)));
        QVERIFY(silent(search(day)));
    }

    // As the worker rounds: with halves to even.
    void indexScoresRoundHalvesToEven() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.find({"tie"}, {0.1953125});
        chitra::IndexReader index(dir.path());
        QVERIFY(index.open(false));
        const qfloat16 one[4] = {qfloat16(1.f), qfloat16(0.f), qfloat16(0.f), qfloat16(0.f)};
        const QByteArray wanted(reinterpret_cast<const char *>(one), sizeof(one));
        chitra::PhotoKeys photos;
        photos.add("icloud", "tie");
        chitra::IndexReader::Ranked ranked, none;
        QVERIFY(index.rank(wanted, photos, {}, 1, &ranked));
        QCOMPARE(ranked.total, 1);
        QVERIFY(ranked.best[0].score == 0.195312);
        QVERIFY(index.rank(wanted, photos, 0.195313, 1, &none));
        QCOMPARE(none.total, 0);
    }

    // #594: several rare words of a description that are in a photo's text add to its score, by the rule in
    // docs/architecture.md; anything less leaves every score and the order as they were.
    void descriptionCountsRareWordsInText() {
        constexpr int kPhotos = 12000; // a word in 29 of them weighs 6.03, one in 30 weighs 5.99
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.find({"lookalike", "receipt", "other"}, {0.08, 0.05, 0.04});
        QVERIFY(execSql(dir.filePath("index.db"),
                        "BEGIN; DELETE FROM ocr_text;"
                        "INSERT INTO ocr_text (rowid, text) VALUES (1, 'nothing of note'),"
                        " (2, 'Zephyrine QUILLÓN' || char(10) || 'kir 7 x harbour market'), (3, 'zebra');"
                        "WITH RECURSIVE n(i) AS (SELECT 4 UNION ALL SELECT i + 1 FROM n WHERE i < 12000) "
                        "INSERT INTO embeddings (source_id, asset_id, image_key, vector) SELECT 'icloud', 'p' || i, 0, x'0000003c00000000' FROM n;"
                        "INSERT INTO ocr (id, source_id, asset_id) SELECT rowid, 'icloud', asset_id FROM embeddings WHERE rowid BETWEEN 4 AND 32;"
                        "INSERT INTO ocr_text (rowid, text) SELECT id, CASE WHEN id < 32 THEN 'harbour market' ELSE 'market' END FROM ocr WHERE id > 3;"
                        "COMMIT;"));
        const qfloat16 one[4] = {qfloat16(1.f), qfloat16(0.f), qfloat16(0.f), qfloat16(0.f)};
        const QByteArray vector(reinterpret_cast<const char *>(one), sizeof(one));
        const double unique = std::log(double(kPhotos)), harbour = std::log(kPhotos / 29.);
        struct Case {
            const char *description;
            double evidence; // of the receipt; 0: not enough
        };
        const Case cases[] = {
            {"zephyrine quillon", 2 * unique},
            {"The quillo\u0301n, of ZEPHYRINE's", 2 * unique}, // folded as the text is, and split at anything else
            {"zephyr-quil", 2 * unique}, // the beginning of a longer word
            {"\"zephyr\" OR quillon* NOT (", 2 * unique}, // no query language
            {"zephyrine quillon kir 7", 4 * unique},
            {"zephyrine harbour", unique + harbour},
            {"zephyrine market", 0}, // a common word
            {"zephyrine", 0}, // one rare word
            {"zephyrine Zephyrine ZÉPHYRINE", 0}, // which counts once
            {"zephyrine qui", 0}, // a short word is a whole one
            {"zephyrine x", 0}, // a letter
            {"zephyrine zebra", 0}, // in two photos
            {"unseen words nowhere", 0},
            {"harbour market", 0},
            {"?! …", 0},
        };
        for (const bool few : {false, true}) { // looked up one by one, and found while reading the whole index
            chitra::PhotoKeys photos;
            for (const char *id : {"other", "receipt", "lookalike"})
                photos.add("icloud", id);
            for (int i = 4; i <= (few ? 100 : kPhotos); ++i)
                photos.add("icloud", "p" + std::to_string(i));
            const auto rank = [&](const QString &description, std::optional<double> least = {}) {
                chitra::IndexReader index(dir.path());
                chitra::IndexReader::Ranked ranked;
                if (!index.open(false) || !index.rank(vector, photos, least, kPhotos, &ranked, description))
                    qFatal("%s", qPrintable(index.failure().message));
                QVector<std::pair<QByteArray, double>> found;
                for (const auto &photo : std::as_const(ranked.best))
                    found.append({QByteArray(photos.id(photo.at).data(), qsizetype(photos.id(photo.at).size())), photo.score});
                return found;
            };
            const auto before = rank({});
            QCOMPARE(before.size(), photos.size());
            QCOMPARE(before[1].first, QByteArray("receipt"));
            for (const Case &one : cases) {
                const auto found = rank(QString::fromUtf8(one.description));
                if (one.evidence == 0) {
                    QVERIFY2(found == before, one.description);
                    continue;
                }
                const double score = before[1].second + 0.01 * (one.evidence - 14) + 0.0001;
                const qsizetype at = score > before[0].second ? 0 : 1;
                QVERIFY2(found[at].first == "receipt", one.description);
                QVERIFY2(std::abs(found[at].second - score) < 2e-6, qPrintable(QString("%1: %2").arg(one.description).arg(found[at].second)));
                auto others = found, othersBefore = before;
                others.removeAt(at);
                othersBefore.removeAt(1);
                QVERIFY2(others == othersBefore, one.description);
            }
            // The least score is about the new one; aboveFloor counts hits >= 0.09 and boosted rows expose their snippet.
            QCOMPARE(rank("zephyrine quillon", 0.09).size(), 1);
            QCOMPARE(rank("zephyrine", 0.09).size(), 0);
            chitra::IndexReader reader(dir.path());
            QVERIFY(reader.open(false));
            chitra::IndexReader::Ranked boosted;
            QVERIFY(reader.rank(vector, photos, {}, 5, &boosted, QStringLiteral("zephyrine quillon")));
            QCOMPARE(boosted.aboveFloor, 1);
            QVERIFY(boosted.best.first().textRow > 0);
            QString snippet;
            QVERIFY(reader.evidenceAround(QStringLiteral("zephyrine quillon"), boosted.best.first().textRow, &snippet));
            QVERIFY2(snippet.contains(QStringLiteral("zephyrine"), Qt::CaseInsensitive), qPrintable(snippet));
            // Photos the filters left out stay out.
            chitra::PhotoKeys without;
            without.add("icloud", "other");
            std::swap(photos, without);
            QCOMPARE(rank("zephyrine quillon").size(), 1);
            QCOMPARE(rank("zephyrine quillon")[0], before[2]);
            std::swap(photos, without);
        }
        // #596: while the vectors are made again for another model, the text of every photo is still here, and a
        // word is as rare as it was.
        QVERIFY(execSql(dir.filePath("index.db"),
                        "INSERT INTO ocr (id, source_id, asset_id) SELECT rowid, 'icloud', asset_id FROM embeddings WHERE rowid > 32;"
                        "DELETE FROM embeddings WHERE rowid > 100;"));
        {
            chitra::IndexReader index(dir.path());
            chitra::PhotoKeys photos;
            for (const char *id : {"other", "receipt", "lookalike"})
                photos.add("icloud", id);
            chitra::IndexReader::Ranked plain, ranked;
            QVERIFY(index.open(false) && index.rank(vector, photos, {}, 3, &plain)
                    && index.rank(vector, photos, {}, 3, &ranked, "zephyrine quillon"));
            QCOMPARE(photos.id(plain.best[1].at), std::string_view("receipt"));
            QCOMPARE(photos.id(ranked.best[0].at), std::string_view("receipt"));
            QVERIFY(std::abs(ranked.best[0].score - (plain.best[1].score + 0.01 * (2 * unique - 14) + 0.0001)) < 2e-6);
        }
        // With --ocr the words find the same photo; and no text read yet is no error.
        for (const char *word : {"zephyrine", "quillo\u0301n", "ZÉPHYR", "kir", "7"}) {
            chitra::IndexReader index(dir.path());
            QVERIFY(index.open(true));
            QVector<chitra::IndexReader::TextMatch> texts;
            QVERIFY(index.findText(QString::fromUtf8(word), &texts));
            QVERIFY2(texts.size() == 1 && texts[0].id == "receipt", word);
        }
        QVERIFY(execSql(dir.filePath("index.db"), "DELETE FROM meta WHERE key = 'ocr'; DROP TABLE ocr; DROP TABLE ocr_text;"));
        chitra::IndexReader unread(dir.path());
        QVERIFY(unread.open(false));
        chitra::PhotoKeys photos;
        photos.add("icloud", "receipt");
        chitra::IndexReader::Ranked ranked;
        QVERIFY(unread.rank(vector, photos, {}, 1, &ranked, "zephyrine quillon"));
        QVERIFY(std::abs(ranked.best[0].score - 0.05) < 1e-4);
    }

    // #595: of the photos of one moment, a description ranks each a little lower for every better one, by the rule in
    // docs/architecture.md. Nothing else moves, nothing is left out, and each keeps its own score.
    void descriptionRanksTheSameMomentLower() {
        struct Photo {
            QString id;
            double score;   // for the description
            double likeness; // to those with 1, in all but the score
            qint64 captureMs;
        };
        constexpr qint64 kDay = 86400000, kNoon = 1700000000000;
        // Best first, as they would rank without the rule.
        const QVector<Photo> photos = {
            {"burst1", 0.150, 1, kNoon},
            {"burst2", 0.149, 1, kNoon + 119000},
            {"burst3", 0.148, 1, kNoon + 10000},
            {"burst4", 0.147, 1, kNoon + 60000},
            {"sameTimeOtherSubject", 0.145, 0, kNoon + 5000},
            {"dayLater1", 0.142, 1, kNoon + kDay},
            {"dayLater2", 0.141, 1, kNoon + kDay + 120001},
            {"twoMinutes1", 0.1365, 1, kNoon + 2 * kDay + 120000},
            {"twoMinutes2", 0.1360, 1, kNoon + 2 * kDay},
            {"lessAlike1", 0.1340, 1, kNoon + 3 * kDay},
            {"lessAlike2", 0.1335, 0.88, kNoon + 3 * kDay},
            {"alike1", 0.1325, 1, kNoon + 4 * kDay},
            {"alike2", 0.1320, 0.92, kNoon + 4 * kDay},
            {"undated1", 0.1310, 1, 0},
            {"undated2", 0.1305, 1, 0},
            {"old1", 0.1300, 1, kNoon - 30000 * kDay}, // before 1970
            {"old2", 0.1290, 1, kNoon - 30000 * kDay},
        };
        QStringList byScore;
        for (const Photo &photo : photos)
            byScore << photo.id;
        const QStringList lowered = {"burst1", "sameTimeOtherSubject", "dayLater1", "dayLater2", "burst2", "twoMinutes1", "lessAlike1", "lessAlike2",
                                     "alike1", "undated1", "undated2", "old1", "burst3", "twoMinutes2", "alike2", "old2", "burst4"};

        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString indexPath = QDir(opts.dataDir).filePath("index.db");
        // 600 more, in moments of three: more than are compared, so the pages below go past those.
        QVector<Photo> all = photos;
        for (int i = 0; i < 600; ++i)
            all.append({QStringLiteral("more%1").arg(i, 3, 10, QLatin1Char('0')), 0.08 - i * 0.0001, 1, kNoon + (10 + i / 3) * kDay});
        QVector<SyncRow> rows;
        QByteArray vectors = "BEGIN;";
        for (const Photo &photo : std::as_const(all)) {
            rows.append({photo.id, photo.captureMs ? dayNumber(QDateTime::fromMSecsSinceEpoch(photo.captureMs, QTimeZone::UTC).date()) : 0, photo.captureMs});
            const double rest = std::sqrt(1 - photo.score * photo.score);
            const qfloat16 vector[4] = {qfloat16(float(photo.score)), qfloat16(float(rest * photo.likeness)),
                                        qfloat16(float(rest * std::sqrt(1 - photo.likeness * photo.likeness))), qfloat16(0.f)};
            vectors += "INSERT INTO embeddings VALUES ('icloud', '" + photo.id.toUtf8() + "', 0, x'"
                + QByteArray(reinterpret_cast<const char *>(vector), sizeof(vector)).toHex() + "');";
        }
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        QVERIFY(execSql(indexPath, vectors + "COMMIT;"));

        QString error;
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const qfloat16 one[4] = {qfloat16(1.f), qfloat16(0.f), qfloat16(0.f), qfloat16(0.f)};
        chitra::query::IndexSearch wanted;
        wanted.vector = QByteArray(reinterpret_cast<const char *>(one), sizeof(one));
        int total = 0;
        QHash<QString, double> scores;
        const auto find = [&](int limit, int offset = 0) {
            chitra::IndexReader index(opts.dataDir);
            chitra::query::Page page;
            page.limit = limit;
            page.offset = offset;
            if (!index.open(false))
                qFatal("%s", qPrintable(index.failure().message));
            const QJsonObject found = catalog.search({}, page, index, wanted, &error);
            if (!error.isEmpty())
                qFatal("%s", qPrintable(error));
            total = found["total"].toInt();
            QStringList ids;
            for (const QJsonValue &photo : found["assets"].toArray()) {
                ids << photo["id"].toString();
                scores[ids.last()] = photo["score"].toDouble();
            }
            return ids;
        };
        const int first = int(photos.size());
        // Without a description, as for "like this one", the scores alone say the order.
        QCOMPARE(find(first), byScore);
        wanted.description = "anything";
        QCOMPARE(find(first), lowered);
        for (const Photo &photo : photos)
            QVERIFY2(std::abs(scores[photo.id] - photo.score) < 1e-4, qPrintable(photo.id));

        // The least score is about a photo's own: a better one of its moment doesn't hide it.
        wanted.minScore = 0.1465;
        QCOMPARE(find(first), QStringList({"burst1", "burst2", "burst3", "burst4"}));
        QCOMPARE(total, 4);
        wanted.minScore.reset();

        // Pages of any size are of one order, with every photo once.
        const QStringList whole = find(int(all.size()));
        QCOMPARE(total, all.size());
        QCOMPARE(whole.mid(0, first), lowered);
        QCOMPARE(QSet<QString>(whole.cbegin(), whole.cend()).size(), all.size());
        for (const int size : {1, 7, 299, 300, 301}) {
            QStringList paged;
            for (int offset = 0; offset < (size == 1 ? 2 * first : all.size()); offset += size)
                paged += find(size, offset);
            QCOMPARE(paged, whole.mid(0, paged.size()));
        }

        // What the text of a photo adds comes first: now the last of the burst is the best one of its moment.
        QVERIFY(execSql(indexPath, "INSERT INTO ocr (id, source_id, asset_id) VALUES (1, 'icloud', 'burst4'); INSERT INTO ocr_text (rowid, text) VALUES (1, 'zephyrine quillon');"
                                   "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 4000) "
                                   "INSERT INTO embeddings SELECT 'icloud', 'gone' || i, 0, x'0000003c00000000' FROM n;"));
        wanted.description = "zephyrine quillon";
        QCOMPARE(find(5), QStringList({"burst4", "sameTimeOtherSubject", "dayLater1", "dayLater2", "burst1"}));
    }

    // #559: the photos looked up one by one (few), and those found while reading the whole index (many),
    // against sums of doubles in the plainest loop.
    void indexReaderRanksAsAPlainLoopDoes() {
        constexpr int kDim = 768, kPhotos = 12000;
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        qputenv("CHITRA_INDEX_MODEL", "fake 1 768");
        QRandomGenerator random(559);
        std::vector<std::vector<qfloat16>> vectors;
        sqlite3 *db = nullptr;
        sqlite3_stmt *insert = nullptr;
        const auto closed = qScopeGuard([&] { sqlite3_finalize(insert); sqlite3_close(db); });
        QCOMPARE(sqlite3_open(dir.filePath("index.db").toUtf8().constData(), &db), SQLITE_OK);
        QCOMPARE(sqlite3_exec(db, "BEGIN; UPDATE meta SET value = '768' WHERE key = 'dim'", nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_prepare_v2(db, "INSERT INTO embeddings (source_id, asset_id, image_key, vector) VALUES ('icloud', ?, 0, ?)", -1, &insert, nullptr), SQLITE_OK);
        for (int i = 0; i < kPhotos; ++i) {
            std::vector<qfloat16> vector(kDim);
            for (qfloat16 &value : vector)
                value = qfloat16(float((random.generateDouble() - 0.5) / 8));
            if (i % 7 == 3) // the same picture as one before
                vector = vectors[size_t(i / 2)];
            const QByteArray id = "p" + QByteArray::number(i);
            sqlite3_bind_text(insert, 1, id.constData(), int(id.size()), SQLITE_TRANSIENT);
            sqlite3_bind_blob(insert, 2, vector.data(), kDim * int(sizeof(qfloat16)), SQLITE_TRANSIENT);
            QCOMPARE(sqlite3_step(insert), SQLITE_DONE);
            sqlite3_reset(insert);
            vectors.push_back(std::move(vector));
        }
        QCOMPARE(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);

        chitra::IndexReader reader(dir.path());
        QVERIFY(reader.open(false));
        QByteArray wanted;
        QVERIFY(reader.storedVector("icloud", "p5", &wanted));
        const auto score = [&](int photo) {
            double sum = 0;
            for (int i = 0; i < kDim; ++i)
                sum += double(float(vectors[5][size_t(i)])) * double(float(vectors[size_t(photo)][size_t(i)]));
            return sum;
        };
        for (const int step : {1, 5}) { // 12,000 photos and 2,400
            chitra::PhotoKeys photos;
            std::vector<std::pair<double, int>> expected; // sorted: the best and of those the first
            photos.add("icloud", "not indexed");
            photos.add("elsewhere", "p1");
            for (int photo = kPhotos - 1; photo >= 0; photo -= step) { // not in the order they were indexed in
                photos.add("icloud", "p" + std::to_string(photo));
                expected.push_back({-score(photo), photo});
            }
            std::sort(expected.begin(), expected.end());
            chitra::IndexReader::Ranked all, best, good;
            QVERIFY(reader.rank(wanted, photos, {}, kPhotos, &all));
            QCOMPARE(all.total, qsizetype(expected.size()));
            QCOMPARE(all.best.size(), all.total);
            const auto id = [&](const chitra::IndexReader::Ranked::Photo &photo) { return std::stoi(std::string(photos.id(photo.at).substr(1))); };
            for (qsizetype i = 0; i < all.total; ++i) {
                const auto &photo = all.best[i];
                QVERIFY(std::abs(photo.score + expected[size_t(i)].first) < 2e-6);
                // In the same place, unless a float can't tell the two apart; equal pictures in the order of the index.
                if (id(photo) != expected[size_t(i)].second)
                    QVERIFY(expected[size_t(i)].first != -score(id(photo)));
            }
            QVERIFY(reader.rank(wanted, photos, {}, 10, &best));
            QCOMPARE(best.total, all.total);
            QCOMPARE(best.best.size(), 10);
            const double least = all.best[20].score;
            QVERIFY(reader.rank(wanted, photos, least, 10, &good));
            QCOMPARE(good.total, std::count_if(all.best.begin(), all.best.end(), [&](const auto &photo) { return photo.score >= least; }));
            for (int i = 0; i < 10; ++i) {
                QCOMPARE(best.best[i].at, all.best[i].at);
                QCOMPARE(good.best[i].at, all.best[i].at);
            }
        }
        chitra::PhotoKeys photos; // reading the whole index stops too
        for (int photo = 0; photo < kPhotos; ++photo)
            photos.add("icloud", "p" + std::to_string(photo));
        reader.setStop([] { return true; });
        chitra::IndexReader::Ranked ranked;
        QVERIFY(!reader.rank(wanted, photos, {}, 10, &ranked));
        QCOMPARE(reader.failure().code, QString("cancelled"));
    }

    void indexJobPlansWhatItWouldDo_data() {
        QTest::addColumn<QString>("kind");
        QTest::addColumn<bool>("index"); // there is one
        QTest::addColumn<QJsonObject>("status");
        QTest::addColumn<QVariantMap>("plan"); // of it, the parts that aren't 0 or false
        const auto status = [](const char *index, qint64 model, qint64 faceModel, const char *provider, QJsonObject more = {}) {
            more.insert("index", index);
            more.insert("missing_bytes", QJsonObject{{"model", model}, {"face_model", faceModel}});
            more.insert("provider", provider);
            return more;
        };
        const qint64 model = 756'000'000, faceModel = 39'000'000, models = 795'000'000, runtime = 380'000'000, gpu = 2'400'000'000;
        QTest::newRow("new") << "faces" << false << status("missing", model, faceModel, "cpu")
                             << QVariantMap{{"setup", true}, {"download", models}, {"gpu", "no"}};
        QTest::newRow("new, models here, GPU") << "" << false << status("missing", 0, 0, "cuda")
                                               << QVariantMap{{"setup", true}, {"gpu", "yes"}, {"gpuDownload", gpu}};
        QTest::newRow("new, GPU software here too") << "" << false << status("missing", 0, 0, "cuda", {{"gpu_runtime_downloaded", true}})
                                                    << QVariantMap{{"setup", true}, {"gpu", "yes"}};
        QTest::newRow("another version's") << "text" << true << status("mismatch", 0, 0, "cpu")
                                           << QVariantMap{{"setup", true}, {"gpu", "no"}};
        QTest::newRow("stopped before the faces") << "faces" << true << status("ok", 0, faceModel, "cpu", {{"pending", 3}})
                                                  << QVariantMap{{"setup", true}, {"download", faceModel}, {"gpu", "no"}};
        QTest::newRow("models deleted") << "text" << true << status("ok", model, faceModel, "cpu")
                                        << QVariantMap{{"setup", true}, {"download", models}, {"gpu", "no"}};
        QTest::newRow("no software, no index") << "faces" << false << QJsonObject{{"exit", 2}}
                                               << QVariantMap{{"setup", true}, {"download", models + runtime}, {"atMost", true}, {"gpu", "unknown"}, {"gpuDownload", gpu}};
        QTest::newRow("no software any more") << "faces" << true << QJsonObject{{"exit", 2}}
                                              << QVariantMap{{"setup", true}, {"download", models + runtime}, {"atMost", true}, {"gpu", "unknown"}, {"gpuDownload", gpu}};
        QTest::newRow("it failed") << "faces" << true << QJsonObject{{"code", "internal"}, {"exit", 70}} << QVariantMap{{"problem", "failed"}};
        const QJsonObject left{{"text", QJsonObject{{"waiting", 700}, {"needs_larger", 700}, {"thumbnail_only", 20}}},
                               {"faces", QJsonObject{{"waiting", 9000}, {"needs_larger", 9000}}}};
        QTest::newRow("faces") << "faces" << true << status("ok", 0, 0, "cuda", left)
                               << QVariantMap{{"gpu", "yes"}, {"gpuDownload", gpu}, {"fetch", 5000}, {"fetchBytes", 500'000'000}, {"left", 4000}};
        // #644: preview-embedded photos/videos with faces already read still plan thumbnail downloads.
        const QJsonObject previewOnly{{"needs_thumbnail", 6200}, {"faces", QJsonObject{{"waiting", 0}, {"needs_larger", 0}}}};
        QTest::newRow("sharpen thumbnails only") << "faces" << true << status("ok", 0, 0, "cpu", previewOnly)
                                                 << QVariantMap{{"gpu", "no"}, {"fetch", 5000}, {"fetchBytes", 500'000'000}, {"left", 1200}};
        QTest::newRow("all with sharpen thumbnails") << "all" << true << status("ok", 0, 0, "cpu", previewOnly)
                                                     << QVariantMap{{"gpu", "no"}, {"faces", 6200}};
        QTest::newRow("text") << "text" << true << status("ok", 0, 0, "cpu", left)
                              << QVariantMap{{"gpu", "no"}, {"fetch", 500}, {"left", 220}};
        QTest::newRow("here already") << "faces" << true
                                      << status("ok", 0, 0, "cpu", {{"faces", QJsonObject{{"waiting", 12}, {"needs_larger", 10}}}})
                                      << QVariantMap{{"gpu", "no"}, {"local", true}, {"fetch", 10}, {"fetchBytes", 1'000'000}};
        // #993: photos that don't look like they hold text are read from what is here, and nothing is downloaded for them.
        // Their turn comes last, like naming faces.
        const auto others = [](int chosen, int larger = 0) {
            return QJsonObject{{"text", QJsonObject{{"read", 40}, {"skipped", 60}, {"waiting", 30 + chosen + larger}, {"others", 30}, {"needs_larger", larger}}}};
        };
        const QVariantMap last{{"gpu", "no"}, {"local", true}, {"others", true}, {"onlyLast", true}};
        const auto with = [](QVariantMap plan, const QVariantMap &more) { plan.insert(more); return plan; };
        QTest::newRow("text of other photos") << "text" << true << status("ok", 0, 0, "cpu", others(0)) << last;
        QTest::newRow("all with text of other photos") << "all" << true << status("ok", 0, 0, "cpu", others(0)) << last;
        QTest::newRow("all with text of other photos and larger images") << "all" << true << status("ok", 0, 0, "cpu", others(0, 5))
                                                                         << with(last, {{"text", 5}});
        QTest::newRow("all with text of both") << "all" << true << status("ok", 0, 0, "cpu", others(1))
                                               << QVariantMap{{"gpu", "no"}, {"local", true}, {"others", true}};
        QJsonObject unnamed = others(0);
        unnamed["faces"] = QJsonObject{{"names_due", true}};
        QTest::newRow("all with text of other photos and names") << "all" << true << status("ok", 0, 0, "cpu", unnamed) << last;
        QTest::newRow("new photos") << "text" << true << status("ok", 0, 0, "cpu", {{"pending", 3}})
                                    << QVariantMap{{"gpu", "no"}, {"local", true}};
        QTest::newRow("thumbnails for photos seen in a preview") << "faces" << true << status("ok", 0, 0, "cpu", {{"sharper", 3}})
                                                                 << QVariantMap{{"gpu", "no"}, {"local", true}};
        QTest::newRow("nothing") << "faces" << true << status("ok", 0, 0, "cpu") << QVariantMap{{"gpu", "no"}};
    }

    void indexJobPlansWhatItWouldDo() {
        QFETCH(QString, kind);
        QFETCH(bool, index);
        QFETCH(QJsonObject, status);
        QFETCH(QVariantMap, plan);
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        if (!index)
            worker.removeIndex();
        worker.status(status);
        chitra::IndexJob job({dir.path(), dir.path(), false}, SearchWorker::program(dir.path()), [] { return true; });
        job.check(kind);
        QVERIFY(!job.plan().value("ready").toBool());
        QVERIFY(!job.start()); // it isn't known yet what that would do
        QTRY_VERIFY_WITH_TIMEOUT(job.plan().value("ready").toBool(), kWorkerMs);
        QVariantMap got = job.plan();
        QVERIFY(got.take("ready").toBool());
        for (auto it = got.begin(); it != got.end();)
            it = it->toString() == "0" || it->toString() == "false" || it->toString().isEmpty() ? got.erase(it) : std::next(it);
        QCOMPARE(QJsonObject::fromVariantMap(got), QJsonObject::fromVariantMap(plan));
        // Asked offline, so that asking downloads nothing, and that is all that ran.
        QCOMPARE(worker.asked().size(), 1);
        QVERIFY2(worker.asked().first().startsWith("status --json"), qPrintable(worker.asked().first()));
        QVERIFY(!job.isRunning());
        if (plan.contains("problem") || plan.size() == 1)
            QVERIFY(!job.start());
    }

    // #467: finding out what it would do must not download anything itself: uv is told to stay
    // offline. Without uv there is nothing to start.
    void indexJobAsksWithoutDownloading() {
        QTemporaryDir dir;
        const QByteArray oldPath = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", oldPath); });
        qputenv("PATH", dir.path().toUtf8());
        chitra::IndexJob job({dir.path(), dir.path(), false}, {"/bin/false"}, [] { return true; });
        job.check("faces");
        QTRY_COMPARE_WITH_TIMEOUT(job.plan().value("problem").toString(), QString("no-uv"), kWorkerMs);
        QVERIFY(!job.start());

        QFile uv(dir.filePath("uv"));
        QVERIFY(uv.open(QIODevice::WriteOnly));
        uv.write("#!/bin/sh\necho \"$@\" >> \"" + dir.filePath("asked").toUtf8() + "\"\nexit 2\n");
        uv.close();
        QVERIFY(uv.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        job.check("faces");
        QTRY_COMPARE_WITH_TIMEOUT(job.plan().value("gpu").toString(), QString("unknown"), kWorkerMs);
        QFile asked(dir.filePath("asked"));
        QVERIFY(asked.open(QIODevice::ReadOnly));
        const QByteArray lines = asked.readAll();
        QVERIFY2(lines.startsWith("run --offline --script ") && lines.count('\n') == 1, lines.constData());
    }

    // #556: the build directory may sit deeper than build/qa-<profile> (for example
    // build/container/qa-<profile>), while an installed prefix must still win over a checkout.
    void indexWorkerFindsScriptAtAnyBuildDepth() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto touch = [](const QString &path) {
            if (!QDir().mkpath(QFileInfo(path).path()))
                return false;
            QFile f(path);
            return f.open(QIODevice::WriteOnly);
        };
        const QString repoScript = QDir::cleanPath(dir.filePath("repo/share/index/chitra_index.py"));
        QVERIFY(touch(repoScript));
        for (const char *rel : {"repo/build", "repo/build/qa-pr", "repo/build/container/qa-pr", "repo/build/a/b/c"}) {
            const QString buildDir = dir.filePath(rel);
            QVERIFY(QDir().mkpath(buildDir));
            QCOMPARE(chitra::indexworker::findScript(buildDir), repoScript);
        }

        // Installed layout beside the binary takes precedence even inside a checkout.
        const QString installedScript = QDir::cleanPath(dir.filePath("repo/stage/share/chitra/index/chitra_index.py"));
        QVERIFY(touch(installedScript));
        QVERIFY(QDir().mkpath(dir.filePath("repo/stage/bin")));
        QCOMPARE(chitra::indexworker::findScript(dir.filePath("repo/stage/bin")), installedScript);

        // Isolated directory outside any checkout finds nothing (unless installed system-wide).
        if (!QFile::exists("/usr/share/chitra/index/chitra_index.py")) {
            QVERIFY(QDir().mkpath(dir.filePath("isolated/a/b")));
            QCOMPARE(chitra::indexworker::findScript(dir.filePath("isolated/a/b")), QString());
        }
    }

    // #467: the sheet says that the log says why. Only a program installed without the script lacks it,
    // so a copy of this one runs this test.
    void indexJobLogsAMissingScript() {
        if (QFile::exists("/usr/share/chitra/index/chitra_index.py"))
            QSKIP("the script is installed for the whole system");
        QTemporaryDir dir;
        if (!qEnvironmentVariableIsSet("CHITRA_TEST_WITHOUT_SCRIPT")) {
            const QString copy = dir.filePath("a/b/chitra_tests");
            QVERIFY(QDir().mkpath(dir.filePath("a/b")));
            QVERIFY(QFile::copy(QCoreApplication::applicationFilePath(), copy));
            QProcess test;
            auto environment = QProcessEnvironment::systemEnvironment();
            environment.insert("CHITRA_TEST_WITHOUT_SCRIPT", "1");
            environment.remove("CHITRA_INDEX_WORKER");
            test.setProcessEnvironment(environment);
            test.start(copy, {"indexJobLogsAMissingScript"});
            QVERIFY(test.waitForFinished(kWorkerMs));
            QVERIFY2(test.exitCode() == 0, test.readAllStandardOutput().constData());
            return;
        }
        chitra::IndexJob job({dir.path(), dir.path(), false}, {"/bin/false"}, [] { return true; });
        QSignalSpy logged(&job, &chitra::IndexJob::logged);
        job.check("");
        QTRY_COMPARE_WITH_TIMEOUT(job.plan().value("problem").toString(), QString("failed"), kWorkerMs);
        QCOMPARE(logged.size(), 1);
        QVERIFY(logged.at(0).at(0).toString().contains("chitra_index.py"));
    }

    // #467: it starts what the plan says, shows how far it is, and tells how it ended.
    void indexJobRunsAndSaysHowItEnded_data() {
        QTest::addColumn<QJsonArray>("lines");
        QTest::addColumn<int>("exit");
        QTest::addColumn<QString>("message");
        QTest::addColumn<bool>("failed");
        const auto fetched = [](const char *outcome, int remaining) {
            return QJsonArray{QJsonObject{{"event", "fetch_done"}, {"outcome", outcome}, {"remaining", remaining}}};
        };
        const auto error = [](const char *code) { return QJsonArray{QJsonObject{{"error", QJsonObject{{"code", code}, {"message", "m"}}}}}; };
        QTest::newRow("done") << fetched("done", 0) << 0 << "Finished indexing" << false;
        QTest::newRow("sharpened progress") << QJsonArray{QJsonObject{{"event", "fetch_done"}, {"outcome", "done"}, {"remaining", 10}, {"sharpened", 4}, {"read", 0}, {"faces_read", 0}}}
                                            << 0 << "Done. 10 photos are left for another time." << false;
        QTest::newRow("some left") << fetched("done", 1200) << 0 << "Done. 1,200 photos are left for another time." << false;
        QTest::newRow("some failed") << QJsonArray{QJsonObject{{"event", "fetch_done"}, {"outcome", "done"}, {"remaining", 5}, {"failed", 2}}}
                                     << 0 << "Done, but 2 photos couldn’t be downloaded. You can try again later." << false;
        QTest::newRow("offline") << fetched("offline", 5) << 0
                                 << "The photos on this computer are indexed. The rest need iCloud, which is offline or signed out." << true;
        QTest::newRow("timed out") << fetched("timed_out", 5) << 0
                                   << "The photos on this computer are indexed, but more couldn’t be downloaded." << true;
        QTest::newRow("not shareable") << fetched("not_shareable", 5) << 0
                                       << "The photos on this computer are indexed, but more couldn’t be downloaded." << true;
        QTest::newRow("locked") << error("locked") << 14 << "Indexing is running in a terminal" << true;
        QTest::newRow("no download") << error("download_failed") << 13
                                     << "Couldn’t download search files. Check your connection and try again." << true;
        QTest::newRow("broken") << QJsonArray{} << 3 << "Couldn’t index your photos. See Diagnostics for details." << true;
    }

    void indexJobRunsAndSaysHowItEnded() {
        QFETCH(QJsonArray, lines);
        QFETCH(int, exit);
        QFETCH(QString, message);
        QFETCH(bool, failed);
        // Numbers are written as in the app's language, which Translator makes the default.
        const QLocale oldLocale;
        const auto restore = qScopeGuard([&] { QLocale::setDefault(oldLocale); });
        QLocale::setDefault(QLocale(QLocale::English, QLocale::UnitedStates));
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.status({{"index", "ok"}, {"provider", "cpu"},
                       {"faces", QJsonObject{{"waiting", 70}, {"needs_larger", 70}}}});
        lines.prepend(QJsonObject{{"event", "progress"}, {"stage", "faces"}, {"done", 1000}, {"total", 4000}, {"rate", 10.0}});
        worker.build(lines, exit);
        worker.holdBuild(true);
        bool online = false;
        chitra::IndexJob job({dir.path(), dir.path(), false}, SearchWorker::program(dir.path()), [&] { return online; });
        QSignalSpy ended(&job, &chitra::IndexJob::ended);
        job.check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(job.plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(!job.start()); // offline
        QVERIFY(!job.isRunning());
        online = true;
        QVERIFY(job.start());
        QVERIFY(!job.start()); // one at a time
        QTRY_COMPARE_WITH_TIMEOUT(job.statusText(), QString("Finding faces: 1,000 of 4,000"), kWorkerMs);
        QCOMPARE(job.timeLeft(), QString("About 5 minutes left in this step"));
        QCOMPARE(worker.asked().mid(1), QStringList{"index --json --fetch-thumbnails --fetch-limit 70"});
        QCOMPARE(ended.size(), 0);
        worker.holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(ended.size(), 1, kWorkerMs);
        QCOMPARE(ended[0][0].toString(), message);
        QCOMPARE(ended[0][1].toBool(), failed);
        if (QString::fromLatin1(QTest::currentDataTag()) == QLatin1String("sharpened progress"))
            QCOMPARE(job.photosRead(), 4);
        QVERIFY(!job.isRunning());
        QCOMPARE(job.statusText(), QString());
    }

    // #478: offline, it looks at what is here and leaves the download out, also when iCloud comes back.
    void indexJobLooksAtLocalPhotosOffline() {
        QTemporaryDir dir;
        SearchWorker worker(dir.path());
        worker.status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3},
                       {"faces", QJsonObject{{"waiting", 70}, {"needs_larger", 70}}}});
        worker.build({});
        bool online = false;
        chitra::IndexJob job({dir.path(), dir.path(), false}, SearchWorker::program(dir.path()), [&] { return online; });
        QSignalSpy ended(&job, &chitra::IndexJob::ended);
        const auto run = [&] {
            job.check("faces");
            QTRY_VERIFY_WITH_TIMEOUT(job.plan().value("ready").toBool(), kWorkerMs);
            QVERIFY(job.start());
            const bool wasOnline = std::exchange(online, true);
            QTRY_COMPARE_WITH_TIMEOUT(ended.size(), 1, kWorkerMs);
            online = wasOnline;
        };
        run();
        QCOMPARE(worker.asked().last(), QString("index --json"));
        QCOMPARE(ended[0][0].toString(), QString("The photos on this computer are indexed. The rest need iCloud, which is offline or signed out."));
        QCOMPARE(ended[0][1].toBool(), false); // as it said it would
        ended.clear();
        online = true;
        run();
        QCOMPARE(worker.asked().last(), QString("index --json --fetch-thumbnails --fetch-limit 70"));
        QCOMPARE(ended[0][0].toString(), QString("Finished indexing"));
    }

    void autoIndexGoesOnUntilNothingIsLeft() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->statuses({QJsonObject{{"index", "missing"}, {"provider", "cpu"},
                                          {"missing_bytes", QJsonObject{{"model", 756'000'000}, {"face_model", 39'000'000}}}},
                              lib.status(6000, 30), lib.status(1000, 30), lib.status(0, 30), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QVERIFY2(lib.asks(9), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        const QString status = "status";
        const QStringList all{status, "index --json --once", status, "index --json --once --fetch-thumbnails --fetch-limit 5000 --no-names",
                              status, "index --json --once --fetch-thumbnails --fetch-limit 1000 --no-names",
                              status, "index --json --once --fetch --fetch-limit 30 --make-way --no-names", status};
        QCOMPARE(lib.asked(), all);
        QCOMPARE(lib.state(), QString("idle"));
        lib.worker->makeIndex(); // as the real one has
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), all.size() + 1); // there is an index now: asked once more

        // Nothing new: the worker isn't even asked, after a sync or a start.
        QVERIFY(lib.sync());
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), all.size() + 1);

        // A sync brings a photo.
        lib.worker->statuses({lib.status(0, 0, 1), lib.status(0, 0)});
        QVERIFY(write(lib.dir.filePath("batch-1.sql"), syncUpsertSql(syncRows("new", QDate(2025, 1, 4), 1, 1))));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->totalCount(), 7, kWorkerMs);
        QVERIFY2(lib.asks(all.size() + 4), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().mid(all.size() + 1), (QStringList{status, "index --json --once", status}));
    }

    // #596: an update with another model. Nothing was left to do before it, and nobody has to ask for the new vectors.
    void autoIndexBuildsAgainForAnotherModel() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        QSettings(QDir(lib.opts.dataDir).filePath("settings.ini"), QSettings::IniFormat).setValue("index/settled", "the last version's/");
        lib.worker->statuses({QJsonObject{{"index", "mismatch"}, {"provider", "cpu"},
                                          {"missing_bytes", QJsonObject{{"model", 756'000'000}, {"face_model", 0}}}},
                              lib.status(0, 0)});
        lib.start();
        QVERIFY2(lib.asks(QStringList{"status", "index --json --once", "status"}), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.state(), QString("idle"));
    }

    void autoIndexKeepsStill_data() {
        QTest::addColumn<QByteArray>("setting");
        QTest::addColumn<bool>("online");
        QTest::addColumn<bool>("images");
        QTest::addColumn<bool>("plugged");
        QTest::addColumn<QStringList>("asked");
        QTest::addColumn<QString>("state");
        const QStringList localOnly{"status", "index --json --once", "status"};
        QTest::newRow("manual") << QByteArray("manual") << true << true << true << QStringList() << "off";
        QTest::newRow("on a low battery") << QByteArray("auto") << true << true << false << QStringList() << "battery";
        QTest::newRow("no photo is here yet") << QByteArray("auto") << true << false << true << QStringList() << "idle";
        QTest::newRow("local: no photos are downloaded") << QByteArray("local") << true << true << true << localOnly << "idle";
        QTest::newRow("offline: neither") << QByteArray("auto") << false << true << true << localOnly << "idle";
    }
    void autoIndexKeepsStill() {
        QFETCH(QByteArray, setting);
        QFETCH(bool, online);
        QFETCH(bool, images);
        QFETCH(bool, plugged);
        QFETCH(QStringList, asked);
        QFETCH(QString, state);
        AutoIndexed lib;
        QVERIFY(lib.init(online, images) && lib.plugIn(plugged));
        QVERIFY(writeConfig(lib.opts, "[search]\nindex = \"" + setting + "\"\n"));
        lib.worker->statuses({lib.status(70, 30, 3), lib.status(70, 30)});
        lib.start();
        if (online)
            QVERIFY(lib.sync());
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), asked, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), state, kWorkerMs);
        if (online)
            QVERIFY(lib.sync());
        QCOMPARE(lib.asked(), asked);
        if (state != "battery")
            return;
        // The user can have it all the same, and the next sync finds the computer plugged in.
        lib.worker->status(lib.status(0, 0));
        lib.backend->autoIndex()->resume();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
    }

    // #641: as the app quits with photos left, a run without the window is started, unless something forbids it.
    void indexGoesOnAfterTheWindowOnlyWhenItMay_data() {
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<QString>("then");
        QTest::addColumn<bool>("goesOn");
        QTest::newRow("at work") << QByteArray() << "" << true;
        QTest::newRow("quit before it began") << QByteArray() << "at once" << true;
        QTest::newRow("nothing is left") << QByteArray() << "done" << false;
        QTest::newRow("the setting") << QByteArray("[icloud]\nwork_after_close = false\n") << "" << false;
        QTest::newRow("the setting, just now") << QByteArray() << "off" << false;
        QTest::newRow("manual, just now") << QByteArray() << "manual" << false;
        QTest::newRow("updates paused") << QByteArray() << "pause" << false;
        QTest::newRow("stopped by the user") << QByteArray() << "stop" << false;
        QTest::newRow("on battery") << QByteArray() << "unplug" << true;
        QTest::newRow("on a low battery") << QByteArray() << "battery low" << false;
        QTest::newRow("the library is being removed") << QByteArray() << "remove" << false;
        QTest::newRow("CHITRA_OFFLINE") << QByteArray() << "offline" << false;
        QTest::newRow("the demo") << QByteArray() << "demo" << false;
        QTest::newRow("the first run wasn't announced yet") << QByteArray() << "unannounced" << false;
    }
    void indexGoesOnAfterTheWindowOnlyWhenItMay() {
        QFETCH(QByteArray, config);
        QFETCH(QString, then);
        QFETCH(bool, goesOn);
        AutoIndexed lib;
        QVERIFY(lib.init() && writeConfig(lib.opts, config));
        int started = 0;
        bool alone = false; // the app's own run has ended by then
        lib.opts.startIndexAfterClose = [&] {
            ++started;
            alone = lib.worker->stopped() + (then == "at once") == 1;
        };
        if (then != "unannounced")
            QSettings(QDir(lib.opts.dataDir).filePath("settings.ini"), QSettings::IniFormat).setValue("index/introduced", true);
        lib.opts.autoIndex = then != "offline"; // as defaultOptions() has it
        lib.opts.demo = then == "demo";
        lib.worker->statuses({lib.status(0, 0, then == "done" ? 0 : 3)});
        lib.worker->holdBuild(true);
        lib.worker->hold(then == "unannounced"); // it is asked what there is to do
        lib.start();
        const bool runs = !QStringList{"at once", "done", "offline", "demo", "unannounced"}.contains(then);
        if (then != "at once")
            QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        if (runs)
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        else if (then == "unannounced" || then == "done")
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        if (then == "done")
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        if (then == "off")
            lib.backend->setSetting("icloud.work_after_close", false);
        else if (then == "manual")
            lib.backend->setSetting("search.index", "manual");
        else if (then == "pause")
            lib.backend->toggleSyncPaused();
        else if (then == "stop")
            lib.backend->autoIndex()->stop();
        else if (then == "unplug")
            QVERIFY(lib.plugIn(false, 80));
        else if (then == "battery low")
            QVERIFY(lib.plugIn(false));
        else if (then == "remove")
            lib.backend->signOut(true);
        lib.backend.reset();
        QCOMPARE(started, int(goesOn));
        QCOMPARE(alone, goesOn);
    }

    // It rested because iCloud was offline, goes on and is interrupted: that reason isn't one any more.
    void autoIndexForgetsWhyItRestedAsItGoesOn() {
        AutoIndexed lib;
        QVERIFY(lib.init(/*online=*/false));
        const auto look = [&] { return chitra::AutoIndex::look({lib.opts.dataDir, lib.opts.cacheDir, false}, lib.opts.powerSupplies); };
        lib.worker->status(lib.status(200, 0));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->autoIndex()->waitingFor(), QString("offline"), kWorkerMs);
        lib.backend.reset();
        QCOMPARE(chitra::AutoIndex::waitingFor(look(), "auto"), QString("offline"));
        lib.opts.autoStartICloud = true;
        lib.worker->holdBuild(true);
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().last().startsWith("index"), kWorkerMs);
        lib.backend.reset();
        QCOMPARE(chitra::AutoIndex::waitingFor(look(), "auto"), QString("app"));
    }

    // Another frame of a burst has a tile once its top photo is deleted here (#29): no sync, photo or picture is new.
    void autoIndexSeesWhichFramesOfABurstHaveATile() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        const QString db = QDir(lib.opts.dataDir).filePath("catalog.db");
        const auto seen = [&] { return chitra::AutoIndex::look({lib.opts.dataDir, lib.opts.cacheDir, false}, lib.opts.powerSupplies).fingerprint; };
        const int first = scalarInt(db, "SELECT MIN(rowid) FROM assets WHERE source_id = 'icloud'");
        const auto rows = [&](int a, int b) { return QStringLiteral("(%1, %2)").arg(first + a).arg(first + b); };
        // Two bursts of two: as many frames have a tile after it, and their rowids add up to the same.
        QVERIFY(execSql(db, QStringLiteral("UPDATE assets SET burst_id = CASE WHEN rowid IN %1 THEN 'a' ELSE 'b' END, "
                                           "is_hidden = CASE WHEN rowid IN %2 THEN 0 ELSE 2 END WHERE rowid BETWEEN %3 AND %4;")
                                .arg(rows(0, 1), rows(0, 3)).arg(first).arg(first + 3).toUtf8()));
        QCOMPARE(scalarInt(db, "SELECT COUNT(*) FROM assets WHERE burst_id != '' AND source_id = 'icloud'"), 4);
        const auto before = seen();
        QCOMPARE(seen(), before);
        QVERIFY(execSql(db, QStringLiteral("UPDATE assets SET is_deleted = 1 WHERE rowid IN %1; UPDATE assets SET is_hidden = 0 WHERE rowid IN %2;")
                                .arg(rows(0, 3), rows(1, 2)).toUtf8()));
        QVERIFY(seen() != before);
    }

    // The keys of edited photos come after the sync's token (#678), and can name pictures that are here already.
    void autoIndexSeesThatEditsWereRead() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        const QString db = QDir(lib.opts.dataDir).filePath("catalog.db");
        const auto seen = [&] { return chitra::AutoIndex::look({lib.opts.dataDir, lib.opts.cacheDir, false}, lib.opts.powerSupplies).fingerprint; };
        QVERIFY(execSql(db, "INSERT OR IGNORE INTO sync_zones (source_id, zone_name) VALUES ('icloud', 'PrimarySync')"));
        const auto before = seen();
        QCOMPARE(seen(), before);
        QVERIFY(execSql(db, "UPDATE sync_zones SET edits_backfill_rowid = edits_backfill_rowid + 50"));
        QVERIFY(seen() != before);
    }

    // For `chitra status`: what is so now comes before what was remembered.
    void indexSaysWhyItRestsWithoutTheApp() {
        const auto why = [](bool settled, const char *remembered, bool battery, const char *mode) {
            chitra::AutoIndex::Look look;
            look.photos = true;
            look.settled = settled;
            look.waitingFor = remembered;
            look.power = battery ? chitra::AutoIndex::Power::Low : chitra::AutoIndex::Power::Battery;
            return chitra::AutoIndex::waitingFor(look, mode);
        };
        QCOMPARE(why(true, "", true, "auto"), QString());
        QCOMPARE(why(true, "offline", false, "manual"), QString());
        QCOMPARE(why(true, "offline", false, "auto"), QString("offline"));
        QCOMPARE(why(true, "offline", true, "auto"), QString("battery"));
        QCOMPARE(why(true, "offline", false, "local"), QString("setting"));
        QCOMPARE(why(true, "setting", false, "auto"), QString("app")); // changed since
        QCOMPARE(why(false, "offline", false, "auto"), QString("app"));
        QCOMPARE(why(false, "offline", true, "local"), QString("battery"));
        QCOMPARE(chitra::AutoIndex::waitingFor({}, "auto"), QString());
    }

    // Nothing waits, so iCloud has nothing to add: the worker isn't asked again once it is connected.
    void autoIndexAsksOnceWhenNothingWaits() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.opts.autoStartICloud = true;
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 1);
    }

    // A photo here that couldn't be read does wait: it gets another try then.
    void autoIndexTriesUnreadPhotosAgainOnceConnected() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 1));
        lib.start();
        QVERIFY2(lib.asks(3), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.opts.autoStartICloud = true;
        lib.start();
        QVERIFY2(lib.asks(QStringList{"status", "index --json --once", "status", "status", "index --json --once", "status"}), qPrintable(lib.asked().join(", ")));
    }

    void autoIndexGoesOnOnceICloudIsThere() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.start(); // still offline: known
        QTRY_VERIFY_WITH_TIMEOUT(lib.state() == "idle" && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().size(), 1);
        lib.worker->statuses({lib.status(70, 0), lib.status(0, 0)});
        lib.opts.autoStartICloud = true;
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().contains("index --json --once --fetch-thumbnails --fetch-limit 70 --no-names"), kWorkerMs);
    }

    void autoIndexStopsUntilTheNextStart() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->holdBuild(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        QCOMPARE(lib.state(), QString("working"));
        QVERIFY(lib.backend->autoIndex()->isIntroducing());
        lib.backend->autoIndex()->stop();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("stopped"), kWorkerMs);
        QVERIFY(!lib.backend->autoIndex()->isIntroducing());
        QCOMPARE(lib.worker->stopped(), 1);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);

        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 4, kWorkerMs);
        QCOMPARE(lib.state(), QString("working"));
        QVERIFY(!lib.backend->autoIndex()->isIntroducing()); // said once
        // Turned off meanwhile.
        lib.backend->setSetting("search.index", "manual");
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("off"), kWorkerMs);
        QCOMPARE(lib.worker->stopped(), 2);
        QVERIFY(!lib.backend->isIndexRunning());
    }

    void autoIndexFailsOncePerStart_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("failure");
        QTest::newRow("no network for the models") << "download_failed" << "Couldn’t download search files. Check your connection and try again.";
        QTest::newRow("worker error") << "internal" << "Couldn’t index your photos. See Diagnostics for details.";
    }
    void autoIndexFailsOncePerStart() {
        QFETCH(QString, code);
        QFETCH(QString, failure);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->build({QJsonObject{{"error", QJsonObject{{"code", code}, {"message", "as the test asked"}}}}}, 1);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("failed"), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->failure(), failure);
        QCOMPARE(lib.backend->errorMessage(), QString()); // nobody asked for it: not over the photos
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);
        // Asked to try again.
        lib.worker->build({});
        lib.worker->statuses({lib.status(0, 0, 3), lib.status(0, 0)});
        lib.backend->autoIndex()->resume();
        QVERIFY2(lib.asks(5), qPrintable(lib.asked().join(", ")));
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
        QCOMPARE(lib.asked().size(), 5);
    }

    // Downloads that don't help (iCloud has no larger image, or the cache dropped it unread) aren't
    // repeated: neither in a row nor after every sync. But at the next start, and after a while.
    void autoIndexGivesUpOnWhatDoesNotHelp() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 30));
        // Of the first thumbnails some helped, although as many photos wait as before.
        lib.worker->builds({{lib.fetched(5)}, {lib.fetched(0)}});
        QVERIFY(lib.startConnected());
        QVERIFY2(lib.asks(7), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().size(), 7);
        QCOMPARE(lib.asked().filter("--fetch-thumbnails").size(), 2);
        QCOMPARE(lib.asked().filter("--fetch ").size(), 1);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("downloads"));
        const int asked = lib.asked().size();
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), asked);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), asked + 1);
        QCOMPARE(lib.asked().filter("fetch").size(), 3);
        // What was remembered isn't that all is done.
        lib.start();
        QVERIFY(lib.comesTo([&] { return lib.asked().filter("fetch").size() == 5; }));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        // Asked to try again.
        lib.backend->autoIndex()->resume();
        QVERIFY(lib.comesTo([&] { return lib.asked().filter("fetch").size() == 7; }));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
    }

    // The app can stay open for days.
    void autoIndexTriesDownloadsAgainLater() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(70, 0), lib.status(70, 0), lib.status(0, 0)});
        lib.worker->build({lib.fetched(0)});
        lib.opts.indexDownloadsAgainMs = 0; // it is later at once
        QVERIFY(lib.startConnected());
        QVERIFY2(lib.asks(5), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked().size(), 5);
        QCOMPARE(lib.asked().filter("fetch").size(), 2);
    }

    // A dropped connection says nothing about the photos: the next sync goes on.
    void autoIndexGoesOnAfterADroppedConnection_data() {
        QTest::addColumn<QByteArray>("outcome");
        for (const char *outcome : {"offline", "timed_out"})
            QTest::newRow(outcome) << QByteArray(outcome);
    }
    void autoIndexGoesOnAfterADroppedConnection() {
        QFETCH(QByteArray, outcome);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QVERIFY(lib.sync()); // nothing else will make it look
        lib.worker->status(lib.status(70, 0));
        lib.worker->builds({{lib.fetched(0, outcome.constData())}, {lib.fetched(70)}});
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().filter("fetch").size(), 1);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("offline"));
        lib.worker->statuses({lib.status(70, 0), lib.status(0, 0)});
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().filter("fetch").size(), 2);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString());
    }

    // Where the library's folder can't be shared the connection is fine, and its return changes nothing.
    void autoIndexDoesntBlameTheConnectionForAFolderThatCantBeShared() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0));
        lib.worker->build({lib.fetched(0, "not_shareable")});
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().filter("fetch").isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("downloads"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().filter("fetch").size(), 1);
    }

    // #560: a search only uses the pictures of people that a build has looked at, so new ones lead to one. They
    // come after the sync's photos, and with no photo.
    void autoIndexLooksAtNewPicturesOfPeople() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QVERIFY(lib.sync());
        const QStringList before = lib.asked();
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked(), before);

        QJsonObject waiting = lib.status(0, 0);
        waiting["faces"] = QJsonObject{{"waiting", 0}, {"needs_larger", 0}, {"crops", 1}};
        const auto picture = [&](const QString &crop, const QByteArray &contents) {
            const QString path = chitra::CacheManager::faceCropPath(lib.opts.cacheDir, crop);
            return QDir().mkpath(QFileInfo(path).path()) && write(path, contents);
        };
        QVERIFY(picture("c1", "one") && picture("c2", "two"));
        const struct {
            const char *what;
            QByteArray sql;     // what the sidecar changes after the sync's photos
            QByteArray picture; // of c1 now
        } changes[] = {
            {"a name", "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben'), ('icloud', 'p2', '');"
                       "INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', 'c1', 'p1', 'v', 1), ('icloud', 'c2', 'p2', 'v', 1);", {}},
            {"someone without a name, merged into one with", "UPDATE people SET merge_target = 'p1' WHERE person_id = 'p2';", {}},
            {"another person's picture", "UPDATE people SET merge_target = ''; UPDATE face_crops SET person_id = 'p1';", {}},
            {"another picture", "SELECT 1;", "another"},
            {"downloaded again: the catalog says the same", "SELECT 1;", "another one"},
        };
        QStringList asked = before;
        for (const auto &change : changes) {
            lib.worker->statuses({waiting, lib.status(0, 0)});
            QVERIFY(write(lib.dir.filePath("people.sql"), change.sql));
            QVERIFY(change.picture.isEmpty() || picture("c1", change.picture));
            QVERIFY(lib.sync());
            asked += QStringList({"status", "index --json --once", "status"});
            QVERIFY2(lib.asks(asked), qPrintable(change.what + (": " + lib.asked().join(", "))));
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        }
        // #679: a face somebody confirmed in Photos, after which the faces are to be named again.
        QJsonObject unnamed = lib.status(0, 0);
        unnamed["faces"] = QJsonObject{{"waiting", 0}, {"needs_larger", 0}, {"crops", 0}, {"names_due", true}};
        lib.worker->statuses({unnamed, lib.status(0, 0)});
        QVERIFY(write(lib.dir.filePath("people.sql"), "INSERT INTO asset_faces VALUES ('icloud', 'a1', 0, 'p1', 0.5, 0.5, 0.1, '');"));
        QVERIFY(lib.sync());
        asked += QStringList({"status", "index --json --once", "status"});
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
    }

    // #843: after an update nothing is to be indexed, but no photo has a score as a cover yet.
    void autoIndexScoresCoversOnceAfterAnUpdate() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        QJsonObject unscored = lib.status(0, 0);
        unscored["covers_due"] = true;
        lib.worker->statuses({unscored, lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        const QStringList asked{"status", "index --json --once", "status"};
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), asked);
    }

    // The faces confirmed in photos (#695) are read after the people, and for long the first time: the new
    // pictures of people are looked at when the people pass ends, not when that one does.
    void autoIndexLooksAtNewPicturesOfPeopleWhileFacesAreRead() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QVERIFY(lib.sync());
        QStringList asked = lib.asked();

        QJsonObject waiting = lib.status(0, 0);
        waiting["faces"] = QJsonObject{{"waiting", 0}, {"needs_larger", 0}, {"crops", 1}};
        const QString path = chitra::CacheManager::faceCropPath(lib.opts.cacheDir, "c1");
        QVERIFY(QDir().mkpath(QFileInfo(path).path()) && write(path, "one"));
        lib.worker->statuses({waiting, lib.status(0, 0)});
        QVERIFY(write(lib.dir.filePath("people.sql"),
                      "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"
                      "INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', 'c1', 'p1', 'v', 1);"));
        QVERIFY(write(lib.dir.filePath("faces-pending"), ""));
        QVERIFY(lib.sync());
        asked += QStringList({"status", "index --json --once", "status"});
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
        QCOMPARE(lib.backend->backgroundPhase(), QString("faces"));
    }

    // #679: the faces confirmed in Photos come in a pass of their own after the people's. When it ends after the
    // index has settled, what it brought is still named.
    void autoIndexNamesTheFacesConfirmedAfterThePeople() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QVERIFY(lib.sync());
        QStringList asked = lib.asked();

        // The people pass ends with nothing new; the faces pass goes on until the test says.
        QVERIFY(write(lib.dir.filePath("people.sql"), "SELECT 1;"));
        QVERIFY(write(lib.dir.filePath("faces-pending"), "") && write(lib.dir.filePath("faces-later"), ""));
        QVERIFY(lib.sync());
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->backgroundPhase(), QString("faces"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), asked);

        QJsonObject unnamed = lib.status(0, 0);
        unnamed["faces"] = QJsonObject{{"waiting", 0}, {"needs_larger", 0}, {"crops", 0}, {"names_due", true}};
        lib.worker->statuses({unnamed, lib.status(0, 0)});
        QVERIFY(write(lib.dir.filePath("faces.sql.part"), "INSERT INTO asset_faces VALUES ('icloud', 'a1', 0, 'p1', 0.5, 0.5, 0.1, '');"));
        QVERIFY(QFile::rename(lib.dir.filePath("faces.sql.part"), lib.dir.filePath("faces.sql")));
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->backgroundPhase(), QString(), kWorkerMs);
        asked += QStringList({"status", "index --json --once", "status"});
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
    }

    // #679: the app fetches thumbnails a few thousand at a time. Each step can find faces, so the faces are named
    // once, when no fetching is left: not after each step.
    void autoIndexNamesOnceItsFetchingIsDone() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        const auto unnamed = [](int faces) {
            QJsonObject status = AutoIndexed::status(faces, 0);
            status["faces"] = QJsonObject{{"waiting", faces}, {"needs_larger", faces}, {"names_due", true}};
            return status;
        };
        lib.worker->statuses({unnamed(6000), unnamed(1000), unnamed(0), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QVERIFY2(lib.asks(7), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), (QStringList{"status", "index --json --once --fetch-thumbnails --fetch-limit 5000 --no-names",
                                           "status", "index --json --once --fetch-thumbnails --fetch-limit 1000 --no-names",
                                           "status", "index --json --once", "status"}));
    }

    // A fetch can read photos again without the library looking any different to the app (a thumbnail that was
    // already counted): the names its faces need still come, though a local step ran for that look before.
    void autoIndexNamesAfterAFetchThatChangesNothingItSees() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        QJsonObject unnamed = lib.status(0, 0);
        unnamed["faces"] = QJsonObject{{"waiting", 0}, {"needs_larger", 0}, {"names_due", true}};
        lib.worker->statuses({lib.status(1000, 0, 3), lib.status(1000, 0), unnamed, lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QVERIFY2(lib.asks(7), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), (QStringList{"status", "index --json --once", "status", "index --json --once --fetch-thumbnails --fetch-limit 1000 --no-names",
                                           "status", "index --json --once", "status"}));
    }

    // #993: most photos don't look like they hold text, and reading them takes hours on a slow computer. A build reads
    // some, and the next one some more: after every download, and without waiting for anything to change.
    void autoIndexReadsAllOtherTextLast() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        const auto others = [](int count, int faces = 0, int text = 0, int local = 0) {
            QJsonObject status = AutoIndexed::status(faces, text, local);
            status["text"] = QJsonObject{{"waiting", text + count}, {"needs_larger", text}, {"others", count}};
            return status;
        };
        const auto built = [](bool more) { return QJsonObject{{"event", "done"}, {"text", QJsonObject{{"more", more}}}}; };
        lib.worker->statuses({others(90, 70, 30, 1), others(80, 70, 30), others(85, 0, 30), others(75), others(65), others(30), lib.status(0, 0)});
        lib.worker->builds({{built(true)}, {built(false), lib.fetched(70)}, {built(false), lib.fetched(30)}, {built(true)}, {built(true)}, {built(false)}});
        QVERIFY(lib.startConnected());
        const QString build = "index --json --once", status = "status";
        const QStringList asked{status, build, status, build + " --fetch-thumbnails --fetch-limit 70 --no-names",
                                status, build + " --fetch --fetch-limit 30 --make-way --no-names", status, build, status, build, status, build, status};
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), asked);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString());
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked(), asked); // none are left
    }

    // A step that had to do without the GPU has the rest of them not try it again, until there is something new to do.
    void autoIndexLeavesAGpuThatFailedAlone() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        const auto others = [](int count, int faces = 0) {
            QJsonObject status = AutoIndexed::status(faces, 0);
            status["text"] = QJsonObject{{"waiting", count}, {"needs_larger", 0}, {"others", count}};
            return status;
        };
        const auto built = [](bool more) { return QJsonObject{{"event", "done"}, {"text", QJsonObject{{"more", more}}}}; };
        const QJsonObject warning{{"event", "warning"}, {"code", "gpu_runtime"}, {"message", "using the CPU"}};
        lib.worker->statuses({others(90, 70), others(90), others(60), others(30), lib.status(0, 0), lib.status(0, 0, 5), lib.status(0, 0)});
        lib.worker->builds({{built(false), lib.fetched(70)}, {warning, built(true)}, {built(true)}, {built(false)}, {built(false)}});
        QVERIFY(lib.startConnected());
        const QString build = "index --json --once", status = "status";
        QStringList asked{status, build + " --fetch-thumbnails --fetch-limit 70 --no-names", status, build, status, build + " --cpu",
                          status, build + " --cpu", status};
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), asked);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        asked << status << build << status;
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
    }

    // A download that gives the index nothing in between doesn't end that: the builds of a step that fetches leave those out.
    void autoIndexReadsOtherTextAfterADownloadThatDoesNotHelp() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        const auto others = [](int count, int faces, int local) {
            QJsonObject status = AutoIndexed::status(faces, 0, local);
            status["text"] = QJsonObject{{"waiting", count}, {"needs_larger", 0}, {"others", count}};
            return status;
        };
        const auto built = [](bool more) { return QJsonObject{{"event", "done"}, {"text", QJsonObject{{"more", more}}}}; };
        lib.worker->statuses({others(9, 70, 1), others(5, 70, 0), others(5, 70, 0), others(0, 70, 0)});
        lib.worker->builds({{built(true)}, {built(false), lib.fetched(0)}, {built(false)}});
        QVERIFY(lib.startConnected());
        const QString build = "index --json --once";
        const QStringList asked{"status", build, "status", build + " --fetch-thumbnails --fetch-limit 70 --no-names", "status", build, "status"};
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), asked);
    }

    // One that got no further with them isn't started again until something changes, however many wait.
    void autoIndexStopsWhereNoOtherTextCanBeRead() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        QJsonObject waiting = lib.status(0, 0);
        waiting["text"] = QJsonObject{{"waiting", 5}, {"needs_larger", 0}, {"others", 5}};
        lib.worker->status(waiting);
        const auto built = [](bool more) { return QJsonArray{QJsonObject{{"event", "done"}, {"text", QJsonObject{{"more", more}}}}}; };
        lib.worker->builds({built(true), built(false)});
        QVERIFY(lib.startConnected());
        const QStringList asked{"status", "index --json --once", "status", "index --json --once", "status"};
        QVERIFY2(lib.asks(asked), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), asked);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked(), asked);
    }

    // The connection dropped before those are read, and a sync that ends meanwhile brings it back: the downloads
    // don't wait for the last of them.
    void autoIndexDownloadsAgainBetweenOtherText() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QVERIFY(lib.sync()); // nothing else will make it look
        QJsonObject waiting = lib.status(70, 0);
        waiting["text"] = QJsonObject{{"waiting", 5}, {"needs_larger", 0}, {"others", 5}};
        lib.worker->status(waiting);
        const QJsonObject built{{"event", "done"}, {"text", QJsonObject{{"more", true}}}};
        lib.worker->builds({{lib.fetched(0, "offline")}, {built}});
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        lib.backend->autoIndex()->consider();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().filter("fetch").size(), 1, kWorkerMs);
        const QString build = "index --json --once";
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().last() == build, kWorkerMs);
        lib.worker->holdBuild(true);
        QTRY_VERIFY_WITH_TIMEOUT(lib.worker->isBuildHeld(), kWorkerMs); // this one or a later one
        QCOMPARE(lib.asked().last(), build);
        QCOMPARE(lib.asked().filter("fetch").size(), 1);
        lib.worker->builds({{built}, {lib.fetched(70)}});
        lib.backend->autoIndex()->consider(); // as a sync that ends does
        lib.worker->holdBuild(false);
        QVERIFY2(lib.comesTo([&] { return lib.asked().filter("fetch").size() >= 2; }), qPrintable(lib.asked().join(", ")));
        lib.worker->status(lib.status(0, 0));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
    }

    // Photos that arrive while those here are looked at aren't left for another change to bring up.
    void autoIndexSeesWhatArrivesMeanwhile() {
        AutoIndexed lib;
        QVERIFY(lib.init(false));
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(0, 0, 3), lib.status(0, 0, 1)}); // the last one can't be read
        lib.worker->holdBuild(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        lib.worker->holdBuild(false);
        QVERIFY2(lib.asks(5), qPrintable(lib.asked().join(", ")));
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.asked(), (QStringList{"status", "index --json --once", "status", "index --json --once", "status"}));
    }

    // Stop counts although the run was done before it noticed.
    void autoIndexStopsAlsoWhenTheStepIsDone() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0, 3));
        lib.worker->holdBuild(true);
        lib.worker->finishesOnStop();
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        lib.backend->autoIndex()->stop();
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(lib.worker->stopped(), 1);
        QCOMPARE(lib.state(), QString("stopped"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);
    }

    // It was asked what there is to do when the library went: nothing of it may start afterwards.
    void autoIndexForgetsARemovedLibrary() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->hold(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        lib.backend->signOut(true);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("needs_login"), kWorkerMs);
        QVERIFY(!lib.backend->autoIndex()->isBusy());
        QVERIFY(lib.backend->indexJob()->plan().isEmpty());
        lib.worker->hold(false);
        QVERIFY(QTest::qWaitFor([&] { return !lib.backend->isIndexRunning(); }));
        QCOMPARE(lib.asked().size(), 1);
        QCOMPARE(lib.state(), QString("idle"));
    }

    // A search that finds no index asks for another look, not for work on a low battery.
    void autoIndexDoubtsButNotOnALowBattery() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        lib.worker->statuses({lib.status(0, 0, 3), lib.status(0, 0)});
        QVERIFY(lib.plugIn(false));
        lib.backend->autoIndex()->doubt();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
        QCOMPARE(lib.asked().size(), 1);
        QVERIFY(lib.plugIn(true));
        QVERIFY(lib.sync()); // the doubt wasn't forgotten
        QCOMPARE(lib.asked().size(), 4);
    }

    void autoIndexStopsOnALowBattery_data() {
        QTest::addColumn<bool>("wanted");
        QTest::newRow("by itself") << false;
        QTest::newRow("the user wants it") << true;
    }
    void autoIndexStopsOnALowBattery() {
        QFETCH(bool, wanted);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->hold(true); // plugged in when it looked…
        lib.worker->holdBuild(true);
        QVERIFY(lib.plugIn(!wanted));
        lib.start();
        if (wanted) {
            QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
            lib.backend->autoIndex()->resume();
        }
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        QVERIFY(lib.plugIn(false)); // …and not once it works
        lib.worker->hold(false);
        if (wanted) {
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
            lib.worker->holdBuild(false);
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
            QCOMPARE(lib.worker->stopped(), 0);
            return;
        }
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
        QVERIFY(!lib.backend->isIndexRunning());
        QCOMPARE(lib.backend->noticeMessage(), QString()); // nobody stopped it
        // Plugged in again.
        lib.worker->holdBuild(false);
        lib.worker->status(lib.status(0, 0));
        QVERIFY(lib.plugIn(true) && lib.sync());
        QCOMPARE(lib.state(), QString("idle"));
    }

    // The sheet's plan is left alone while it is open, and its run too; what is left is done after either.
    void autoIndexGoesOnAfterTheSheet_data() {
        QTest::addColumn<QString>("sheet");
        QTest::newRow("closed") << "closed";
        QTest::newRow("its run is done") << "done";
        QTest::newRow("its run was stopped") << "stopped";
    }
    void autoIndexGoesOnAfterTheSheet() {
        QFETCH(QString, sheet);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(0, 0), lib.status(70, 0), lib.status(0, 0)});
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        chitra::IndexJob *job = lib.backend->indexJob();
        job->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(job->kind(), QString("faces"));
        QCOMPARE(job->plan().value("fetch").toInt(), 70);
        QCOMPARE(lib.asked().size(), 2);
        if (sheet == "closed") {
            job->cancelCheck();
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 3, kWorkerMs);
        } else {
            lib.worker->holdBuild(true);
            QVERIFY(job->start());
            job->cancelCheck(); // Start closes it
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 3, kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
            QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("checking"));
            if (sheet == "stopped") {
                job->stop();
                QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("stopped"), kWorkerMs);
                QVERIFY(lib.sync()); // Stop holds
                QCOMPARE(lib.asked().size(), 3);
                return;
            }
            lib.worker->holdBuild(false);
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 4, kWorkerMs);
        }
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString());
    }

    // #993: a run the user starts goes on until no text is left to read: AutoIndex may not go on with it. Its own steps don't.
    void theSheetsRunReadsAllTheText_data() {
        QTest::addColumn<QString>("state");
        for (const char *state : {"idle", "failed", "stopped"})
            QTest::newRow(state) << state;
    }
    void theSheetsRunReadsAllTheText() {
        QFETCH(QString, state);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        QJsonObject others = lib.status(70, 0);
        others["text"] = QJsonObject{{"waiting", 9}, {"needs_larger", 0}, {"others", 9}};
        lib.worker->statuses({lib.status(0, 0, 3), state == "idle" ? lib.status(0, 0) : others, others, lib.status(0, 0)});
        if (state == "failed")
            lib.worker->build({QJsonObject{{"error", QJsonObject{{"code", "internal"}, {"message", "as the test asked"}}}}}, 1);
        else
            lib.worker->holdBuild(true);
        lib.start();
        QVERIFY(lib.asks({"status", "index --json --once"}));
        if (state == "stopped")
            lib.backend->autoIndex()->stop();
        lib.worker->holdBuild(false);
        QVERIFY(lib.comesTo([&] { return lib.state() == state && !lib.backend->autoIndex()->isBusy(); }));
        const qsizetype before = lib.asked().size();
        QCOMPARE(before, state == "idle" ? 3 : 2);
        lib.worker->build({QJsonObject{{"event", "done"}}, lib.fetched(70)});
        chitra::IndexJob *job = lib.backend->indexJob();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs); // for the download
        QSignalSpy ended(job, &chitra::IndexJob::ended);
        job->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        job->cancelCheck(); // Start closes it
        QTRY_COMPARE_WITH_TIMEOUT(ended.size(), 1, kWorkerMs);
        QCOMPARE(lib.asked().mid(before, 2), (QStringList{"status", "index --json --fetch-thumbnails --fetch-limit 70"}));
        QVERIFY(lib.comesTo([&] { return !lib.backend->autoIndex()->isBusy(); }));
        QCOMPARE(lib.state(), state);
        QCOMPARE(lib.asked().size(), before + 2); // it stays as it was: nothing in the library changed
    }

    // A larger image the user opened is looked at too, if a photo waits for one.
    void autoIndexSeesWhatTheUserOpened() {
        AutoIndexed lib;
        QVERIFY(lib.init() && writeConfig(lib.opts, "[search]\nindex = \"local\"\n"));
        lib.worker->makeIndex();
        // Read from its thumbnail so far.
        const auto read = [](int thumbnailOnly, int largerHere) {
            return QJsonObject{{"index", "ok"}, {"provider", "cpu"},
                               {"text", QJsonObject{{"read", 9}, {"thumbnail_only", thumbnailOnly}, {"larger_here", largerHere}}}};
        };
        lib.worker->statuses({read(1, 0), read(1, 1), read(0, 0)});
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("setting"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 1);
        const auto open = [&](const QByteArray &key) {
            return execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                           "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('" + key + "', 'display', 'display/" + key + "');");
        };
        QVERIFY(open("a") && lib.sync());
        QCOMPARE(lib.asked(), (QStringList{"status", "status", "index --json --once", "status"}));
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString()); // none waits now
        QVERIFY(open("b") && lib.sync());
        QCOMPARE(lib.asked().size(), 4);
    }

    // Nothing was left to do at the start; a run of the sheet that the user stops holds all the same.
    void autoIndexSeesTheSheetStoppedAfterAQuietStart() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0));
        lib.start();
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 1);
        lib.worker->status(lib.status(70, 0, 3));
        lib.worker->holdBuild(true);
        chitra::IndexJob *job = lib.backend->indexJob();
        job->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 3, kWorkerMs);
        job->cancelCheck();
        job->stop();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("stopped"), kWorkerMs);
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('more', 'thumb', 'thumbs/more');"));
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 3);
    }

    // Stop and a changed setting while the run is still ending: Stop counts, whichever came first.
    void autoIndexStopCountsWhileTheSettingChanges_data() {
        QTest::addColumn<bool>("stopFirst");
        QTest::addColumn<QString>("setting");
        QTest::addColumn<QString>("state");
        QTest::newRow("the setting, then Stop") << false << "local" << "stopped";
        QTest::newRow("Stop, then the setting") << true << "local" << "stopped";
        QTest::newRow("turned off, then Stop") << false << "manual" << "off";
        QTest::newRow("Stop, then turned off") << true << "manual" << "off";
    }
    void autoIndexStopCountsWhileTheSettingChanges() {
        QFETCH(bool, stopFirst);
        QFETCH(QString, setting);
        QFETCH(QString, state);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->holdBuild(true);
        lib.worker->holdStop(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        if (stopFirst)
            lib.backend->autoIndex()->stop();
        lib.backend->setSetting("search.index", setting);
        if (!stopFirst)
            lib.backend->autoIndex()->stop();
        QVERIFY(lib.backend->isIndexRunning());
        lib.worker->holdStop(false);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(lib.state(), state);
        QVERIFY(lib.sync());
        QCOMPARE(lib.asked().size(), 2);
    }

    // What was remembered with downloads turned off, or offline, isn't why it waits once they could run.
    void autoIndexSaysThereIsNoRoom_data() {
        QTest::addColumn<bool>("offline");
        QTest::newRow("downloads were turned off") << false;
        QTest::newRow("iCloud was offline") << true;
    }
    void autoIndexSaysThereIsNoRoom() {
        QFETCH(bool, offline);
        AutoIndexed lib;
        QVERIFY(lib.init(!offline) && writeConfig(lib.opts, QByteArray("[cache]\nlimit_gb = 2\n") + (offline ? "" : "[search]\nindex = \"local\"\n")));
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                        "VALUES ('big', 'original', 'originals/big', 2140000000, 1790000000000);"));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 30));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->autoIndex()->waitingFor(), QString(offline ? "offline" : "setting"), kWorkerMs);
        if (offline) {
            lib.opts.autoStartICloud = true;
            lib.start();
        } else {
            QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
            lib.backend->setSetting("search.index", "auto");
        }
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->autoIndex()->waitingFor(), QString("room"), kWorkerMs);
    }

    // "Continue" on a low battery counts also while it looks again by itself, as after a sync.
    void autoIndexContinuesWhileItLooks() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 3));
        QVERIFY(lib.plugIn(false));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
        lib.backend->autoIndex()->consider();
        QVERIFY(lib.backend->autoIndex()->isBusy()); // what it sees arrives with the next event
        lib.backend->autoIndex()->resume();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().filter("index").size(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(lib.worker->stopped(), 0);
    }

    // While iCloud can't be reached there is nothing to ask the worker at each start: what waits, and for
    // what, is known.
    void autoIndexRemembersThatItWaitsForICloud() {
        AutoIndexed lib;
        QVERIFY(lib.init() && write(lib.dir.filePath("unreachable"), ""));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0));
        for (int start = 0; start < 3; ++start) {
            lib.start();
            QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("offline"), kWorkerMs);
            QTRY_COMPARE_WITH_TIMEOUT(lib.backend->totalCount(), 6, kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy() && lib.backend->autoIndex()->waitingFor() == "offline", kWorkerMs);
            QCOMPARE(lib.asked().size(), 1);
        }
    }

    // A run that goes on where another was stopped counts what that one did.
    void autoIndexCountsTheWholeLibrary() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        QJsonObject status = lib.status(0, 0, 3'344);
        status["indexed"] = 61'158;
        lib.worker->status(status);
        lib.worker->build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 100}, {"total", 3'344}, {"rate", 20.0}}});
        lib.worker->holdBuild(true);
        lib.start();
        const QLocale here;
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->isIndexRunning() ? lib.backend->indexJob()->statusText() : QString(),
                                  QString("Indexing %1 of %2").arg(here.toString(61'258), here.toString(64'502)), kWorkerMs);
        QVERIFY(lib.backend->indexJob()->timeLeft().contains('3')); // of what is left: 162 s
    }

    // Photos looked at again, in a larger image, were counted already (#551): with nothing else to do the
    // step counts only them.
    void autoIndexCountsPhotosLookedAtAgainOnce_data() {
        QTest::addColumn<QJsonArray>("before");
        QTest::addColumn<QString>("stage");
        QTest::addColumn<int>("again");
        QTest::addColumn<int>("done");
        QTest::addColumn<int>("total");
        const QJsonArray none;
        QTest::newRow("images, again only") << none << "images" << 40 << 10 << 40;
        QTest::newRow("images, new ones too") << none << "images" << 30 << 5'980 << 6'010;
        QTest::newRow("text, again only") << none << "text" << 40 << 10 << 40;
        QTest::newRow("text, new ones too") << none << "text" << 30 << 5'980 << 6'010;
        QTest::newRow("text, new ones only") << none << "text" << 0 << 6'010 << 6'040;
        QTest::newRow("faces, again only") << none << "faces" << 40 << 10 << 40;
        // #993: the photos that don't look like they hold text are read last, in a stage of their own that goes on counting.
        const auto read = [](int total, int again) {
            return QJsonArray{QJsonObject{{"event", "start"}, {"stage", "text"}, {"total", total}, {"again", again}},
                              QJsonObject{{"event", "progress"}, {"stage", "text"}, {"done", total}, {"total", total}, {"rate", 20.0}},
                              QJsonObject{{"event", "start"}, {"stage", "faces"}, {"total", 7}, {"again", 0}}};
        };
        QTest::newRow("text, the others after new ones") << read(5, 0) << "text" << 0 << 6'015 << 6'045;
        QTest::newRow("text, the others after some again") << read(5, 2) << "text" << 0 << 6'013 << 6'043;
        QTest::newRow("text, the others after again only") << read(5, 5) << "text" << 0 << 6'010 << 6'040;
        // And once the app's job is on its own (the setting is manual), one build after another reads them: each starts with
        // all that are left, and counts on from what the builds before did read.
        const auto some = [](int done, int total) {
            return QJsonArray{QJsonObject{{"event", "start"}, {"stage", "text"}, {"total", total}, {"again", 0}},
                              QJsonObject{{"event", "progress"}, {"stage", "text"}, {"done", done}, {"total", total}, {"rate", 20.0}},
                              QJsonObject{{"event", "done"}, {"text", QJsonObject{{"read", done}, {"more", true}}}}};
        };
        QJsonArray builds = some(200, 1'040);
        QTest::newRow("text, the others in the second build") << builds << "text" << 0 << 6'210 << 6'240;
        for (const QJsonValue &event : some(300, 840))
            builds << event;
        QTest::newRow("text, the others in the third build") << builds << "text" << 0 << 6'510 << 6'540;
        // Each batch of downloaded photos is embedded again first, and each stage counts that batch.
        QJsonArray batch{QJsonObject{{"event", "progress"}, {"stage", "fetch"}, {"done", 40}, {"total", 80}}};
        QTest::newRow("images, downloaded") << batch << "images" << 40 << 10 << 40;
        batch << QJsonObject{{"event", "start"}, {"stage", "images"}, {"total", 40}, {"again", 40}}
              << QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 40}, {"total", 40}, {"rate", 20.0}};
        QTest::newRow("text, downloaded") << batch << "text" << 0 << 10 << 40;
        QTest::newRow("faces, downloaded") << batch << "faces" << 0 << 10 << 40;
    }
    void autoIndexCountsPhotosLookedAtAgainOnce() {
        QFETCH(QJsonArray, before);
        QFETCH(QString, stage);
        QFETCH(int, again);
        QFETCH(int, done);
        QFETCH(int, total);
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.worker->makeIndex();
        QJsonObject status = lib.status(0, 0);
        const QJsonObject looked{{"read", 5'990}, {"failed", 10}, {"larger_here", 40}};
        status["indexed"] = 6'000;
        status["text"] = looked;
        status["faces"] = looked;
        lib.worker->status(status);
        before << QJsonObject{{"event", "start"}, {"stage", stage}, {"total", 40}, {"again", again}}
               << QJsonObject{{"event", "progress"}, {"stage", stage}, {"done", 10}, {"total", 40}, {"rate", 20.0}};
        lib.worker->build(before);
        lib.worker->holdBuild(true);
        lib.start();
        const QLocale here;
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->isIndexRunning() ? lib.backend->indexJob()->statusText() : QString(),
                                  QString(stage == "text"    ? "Reading text in photos: %1 of %2"
                                          : stage == "faces" ? "Finding faces: %1 of %2"
                                                             : "Indexing %1 of %2")
                                      .arg(here.toString(done), here.toString(total)), kWorkerMs);
    }

    // On a computer without any photo, neither a sync nor the previews have to end first: they may be off.
    void autoIndexStartsWithTheFirstImage() {
        AutoIndexed lib;
        QVERIFY(lib.init(true, false) && write(lib.dir.filePath("has-thumbs"), ""));
        QVERIFY(writeConfig(lib.opts, "[cache]\nprepare_previews = false\n"));
        lib.worker->statuses({lib.status(0, 0, 1), lib.status(0, 0)});
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->totalCount(), 6, kWorkerMs);
        QVERIFY(lib.sync());
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("photos"));
        QCOMPARE(lib.asked(), QStringList());
        lib.backend->prioritizeViewport(0, lib.backend->rowModel()->rowCount() - 1);
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().contains("index --json --once"), kWorkerMs);
    }

    // Being able to download is enough, also while no sync may follow.
    void autoIndexGoesOnWhileUpdatesArePaused() {
        AutoIndexed lib;
        QVERIFY(lib.init() && write(lib.dir.filePath("signed-out"), ""));
        lib.worker->makeIndex();
        lib.worker->status(lib.status(70, 0));
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("needs_login"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(lib.asked().size() == 1 && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), QString("offline"));
        lib.backend->setSyncPaused(true);

        lib.worker->statuses({lib.status(70, 0), lib.status(0, 0)});
        lib.backend->signIn("qa@example.com", "secret");
        QTRY_COMPARE_WITH_TIMEOUT(lib.backend->authState(), QString("authenticated"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().filter("fetch").size(), 1, kWorkerMs);
    }

    // Thumbnails take the room of the larger images until they have their share of the cache.
    void autoIndexThumbnailsLeaveRoomForWhatWasOpened_data() {
        QTest::addColumn<qint64>("thumbs");
        QTest::addColumn<qint64>("opened");
        QTest::addColumn<QString>("asked"); // a limit of 2 GiB: 1.61 GB for thumbnails
        QTest::newRow("an empty cache") << qint64(0) << qint64(0) << "--fetch-limit 5000 --no-names";
        QTest::newRow("some room") << qint64(0) << qint64(1'947'483'648) << "--fetch-limit 2000 --no-names";
        QTest::newRow("no room") << qint64(0) << qint64(2'140'000'000) << "";
        QTest::newRow("they have their share") << qint64(1'700'000'000) << qint64(530'000'000) << "--fetch-limit 5000 --no-names";
    }
    void autoIndexThumbnailsLeaveRoomForWhatWasOpened() {
        QFETCH(qint64, thumbs);
        QFETCH(qint64, opened);
        QFETCH(QString, asked);
        AutoIndexed lib;
        QVERIFY(lib.init() && writeConfig(lib.opts, "[cache]\nlimit_gb = 2\n"));
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) VALUES "
                        "('big', 'original', 'originals/big', " + QByteArray::number(opened) + ", 1790000000000), "
                        "('thumbs', 'thumb', 'thumbs/all', " + QByteArray::number(thumbs) + ", 1790000000000);"));
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(9000, 0), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QTRY_VERIFY_WITH_TIMEOUT(!lib.asked().isEmpty() && !lib.backend->autoIndex()->isBusy(), kWorkerMs);
        const QStringList fetched = lib.asked().filter("--fetch-thumbnails");
        QCOMPARE(fetched.size(), asked.isEmpty() ? 0 : 1);
        QVERIFY2(asked.isEmpty() || fetched.first().endsWith(asked), qPrintable(fetched.join('\n')));
        QCOMPARE(lib.backend->autoIndex()->waitingFor(), asked.isEmpty() ? QString("room") : QString());
    }

    // Larger images are only downloaded where what the user opened leaves them room.
    void autoIndexLeavesRoomForWhatWasOpened_data() {
        QTest::addColumn<QByteArray>("tier");
        QTest::addColumn<QByteArray>("lastOpened");
        QTest::addColumn<int>("downloads");
        QTest::newRow("opened by the user") << QByteArray("original") << QByteArray("1790000000000") << 0;
        QTest::newRow("downloaded for the index") << QByteArray("original") << QByteArray("1790000000") << 1;
        QTest::newRow("downloaded to make previews of") << QByteArray("preview_source") << QByteArray("1790000000000") << 0;
    }
    void autoIndexLeavesRoomForWhatWasOpened() {
        QFETCH(QByteArray, tier);
        QFETCH(QByteArray, lastOpened);
        QFETCH(int, downloads);
        AutoIndexed lib;
        QVERIFY(lib.init() && writeConfig(lib.opts, "[cache]\nlimit_gb = 2\n"));
        QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
                        "VALUES ('big', '" + tier + "', 'originals/big', 2000000000, " + lastOpened + ");"));
        lib.worker->makeIndex();
        lib.worker->statuses({lib.status(0, 30), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QVERIFY(lib.asks(1 + 2 * downloads));
        QCOMPARE(lib.asked().size(), 1 + 2 * downloads);
        QTRY_VERIFY_WITH_TIMEOUT(!lib.backend->autoIndex()->isBusy(), kWorkerMs);
        QCOMPARE(lib.worker->asked().filter("--fetch ").size(), downloads);
    }

    void powerIsThisComputers_data() {
        using Power = chitra::AutoIndex::Power;
        QTest::addColumn<QList<QByteArrayList>>("supplies"); // type, online, status, scope, capacity
        QTest::addColumn<Power>("power");
        using S = QList<QByteArrayList>;
        const QByteArrayList unplugged{"Mains", "0", "", "", ""};
        const auto battery = [](const char *percent) { return QByteArrayList{"Battery", "", "Discharging", "System", percent}; };
        QTest::newRow("a desktop") << S{} << Power::Mains;
        QTest::newRow("a desktop with a wireless mouse") << S{{"Battery", "1", "Discharging", "Device", "5"}} << Power::Mains;
        QTest::newRow("unplugged") << S{unplugged, battery("95")} << Power::Battery;
        QTest::newRow("just enough") << S{unplugged, battery("20")} << Power::Battery;
        QTest::newRow("low") << S{unplugged, battery("19")} << Power::Low;
        QTest::newRow("it doesn't say how full") << S{unplugged, battery("")} << Power::Low;
        QTest::newRow("a full mouse doesn't help") << S{unplugged, battery("10"), {"Battery", "1", "Discharging", "Device", "90"}} << Power::Low;
        QTest::newRow("one of two is low") << S{unplugged, battery("5"), {"Battery", "", "Not charging", "", "70"}} << Power::Battery;
        QTest::newRow("both are") << S{unplugged, battery("5"), {"Battery", "", "Not charging", "", "10"}} << Power::Low;
        QTest::newRow("plugged in, still low") << S{{"Mains", "1", "", "", ""}, {"Battery", "", "Charging", "", "5"}} << Power::Mains;
        QTest::newRow("by USB-C, with a weak charger") << S{unplugged, {"USB", "1", "", "", ""}, battery("5")} << Power::Mains;
        QTest::newRow("full") << S{{"Mains", "1", "", "", ""}, {"Battery", "", "Full", "", "100"}} << Power::Mains;
    }
    void powerIsThisComputers() {
        QFETCH(QList<QByteArrayList>, supplies);
        QFETCH(chitra::AutoIndex::Power, power);
        QTemporaryDir dir;
        for (qsizetype i = 0; i < supplies.size(); ++i) {
            const QDir supply(dir.filePath(QString::number(i)));
            QVERIFY(supply.mkpath("."));
            static constexpr const char *kFiles[] = {"type", "online", "status", "scope", "capacity"};
            for (qsizetype f = 0; f < 5; ++f) {
                if (!supplies[i][f].isEmpty())
                    QVERIFY(write(supply.filePath(kFiles[f]), supplies[i][f] + '\n'));
            }
        }
        QCOMPARE(chitra::AutoIndex::power(dir.path()), power);
        QCOMPARE(chitra::AutoIndex::power(dir.filePath("none")), chitra::AutoIndex::Power::Mains);
    }

    // #841: with enough charge it goes on gently, also in the steps that download.
    void autoIndexIsGentleOnBattery() {
        AutoIndexed lib;
        QVERIFY(lib.init() && lib.plugIn(false, 80));
        lib.worker->statuses({lib.status(70, 0, 3), lib.status(70, 0), lib.status(0, 0)});
        QVERIFY(lib.startConnected());
        QVERIFY2(lib.asks(QStringList{"status", "index --json --once --gentle", "status",
                                                            "index --json --once --fetch-thumbnails --fetch-limit 70 --no-names --gentle",
                                                            "status"}), qPrintable(lib.asked().join(", ")));
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
    }

    void autoIndexChangesSpeedAsItRuns_data() {
        QTest::addColumn<bool>("plugged"); // as it starts
        QTest::addColumn<bool>("setup");   // the index isn't there yet: the step cut short isn't one that came to nothing
        QTest::newRow("unplugged") << true << false;
        QTest::newRow("plugged in") << false << false;
        QTest::newRow("unplugged during the first run") << true << true;
    }
    void autoIndexChangesSpeedAsItRuns() {
        QFETCH(bool, plugged);
        QFETCH(bool, setup);
        AutoIndexed lib;
        QVERIFY(lib.init(/*online=*/false) && lib.plugIn(plugged, 80)); // signing in makes it look again
        QJsonObject waiting = lib.status(0, 0, 3);
        if (setup)
            waiting["index"] = "missing";
        else
            lib.worker->makeIndex();
        lib.worker->status(waiting);
        lib.worker->hold(true); // as it was when it looked…
        lib.worker->holdBuild(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 1, kWorkerMs);
        QStringList states, launched; // not what the worker was asked: the first may be stopped before it says so
        connect(lib.backend->indexJob(), &chitra::IndexJob::logged, this, [&](const QString &line) {
            if (line.startsWith("Looking at photos: "))
                launched << line.section(' ', 4);
        });
        connect(lib.backend->autoIndex(), &chitra::AutoIndex::changed, this, [&] { states << lib.state(); });
        QVERIFY(lib.plugIn(!plugged, 80)); // …and not once it works
        lib.worker->hold(false);
        const QString fast = "index --json --once", slow = "index --json --once --gentle";
        QTRY_COMPARE_WITH_TIMEOUT(launched, (QStringList{plugged ? fast : slow, plugged ? slow : fast}), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().last(), launched.last(), kWorkerMs);
        QCOMPARE(QSet<QString>(states.begin(), states.end()), QSet<QString>{"working"}); // nobody sees a pause
        QCOMPARE(lib.backend->noticeMessage(), QString());
        lib.worker->status(lib.status(0, 0));
        lib.worker->holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
        QCOMPARE(launched.size(), 2);
    }

    // Nor is anything started over where the speed makes no difference: a download least of all.
    void autoIndexChangesSpeedWhereItMatters_data() {
        QTest::addColumn<QJsonObject>("event");
        QTest::addColumn<bool>("matters");
        const auto at = [](const char *stage, const char *provider) {
            return QJsonObject{{"event", "progress"}, {"stage", stage}, {"done", 1}, {"total", 3}, {"provider", provider}};
        };
        QTest::newRow("the model") << QJsonObject{{"event", "download"}, {"done_bytes", 1}, {"total_bytes", 3}} << false;
        QTest::newRow("the GPU runtime") << QJsonObject{{"event", "gpu_runtime_download"}} << false;
        QTest::newRow("photos") << QJsonObject{{"event", "start"}, {"stage", "fetch"}, {"total", 3}} << false;
        QTest::newRow("on a GPU") << at("images", "cuda") << false;
        QTest::newRow("naming") << at("names", "cpu") << false;
        QTest::newRow("on the CPU") << at("images", "cpu") << true;
    }
    void autoIndexChangesSpeedWhereItMatters() {
        QFETCH(QJsonObject, event);
        QFETCH(bool, matters);
        AutoIndexed lib;
        QVERIFY(lib.init(/*online=*/false));
        lib.opts.indexPowerSeenMs = 0; // each progress looks
        lib.worker->makeIndex();
        lib.worker->status(lib.status(0, 0, 3));
        lib.worker->build({event});
        lib.worker->holdBuild(true);
        lib.start();
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked(), (QStringList{"status", "index --json --once"}), kWorkerMs);
        chitra::IndexJob *const job = lib.backend->indexJob();
        QTRY_COMPARE_WITH_TIMEOUT(job->heedsGentle(), matters, kWorkerMs);
        if (matters)
            QTRY_VERIFY_WITH_TIMEOUT(!job->progress().isEmpty(), kWorkerMs);
        QTest::qWait(5);
        QVERIFY(lib.plugIn(false, 80));
        emit job->statusChanged();
        if (matters) {
            QTRY_COMPARE_WITH_TIMEOUT(lib.asked().last(), QString("index --json --once --gentle"), kWorkerMs);
        } else {
            QTest::qWait(300); // it would take a few
            QVERIFY(job->isRunning() && !job->isStopping());
            QCOMPARE(lib.asked().size(), 2);
            QVERIFY(lib.plugIn(false, 10)); // that does stop it
            emit job->statusChanged();
            QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("battery"), kWorkerMs);
        }
    }

    // What a step read before it was cut short may need naming, whether or not the library looks different.
    void autoIndexNamesAfterAChangeOfSpeed() {
        AutoIndexed lib;
        QVERIFY(lib.init());
        lib.opts.indexPowerSeenMs = 0;
        lib.worker->makeIndex();
        QJsonObject unnamed = lib.status(0, 0);
        unnamed["faces"] = QJsonObject{{"waiting", 0}, {"needs_larger", 0}, {"names_due", true}};
        lib.worker->statuses({lib.status(70, 0, 3), lib.status(70, 0), unnamed, lib.status(0, 0)});
        lib.worker->holdBuild(true);
        QVERIFY(lib.startConnected());
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 2, kWorkerMs);
        lib.worker->hold(true);
        lib.worker->holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 3, kWorkerMs); // the photos here are done
        lib.worker->holdBuild(true);
        lib.worker->hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(lib.asked().size(), 4, kWorkerMs); // it fetches
        QTest::qWait(5);
        QVERIFY(lib.plugIn(false, 80));
        emit lib.backend->indexJob()->statusChanged();
        QVERIFY2(lib.asks(6), qPrintable(lib.asked().join(", ")));
        QCOMPARE(lib.asked().mid(3), (QStringList{"index --json --once --fetch-thumbnails --fetch-limit 70 --no-names", "status",
                                                  "index --json --once --gentle"}));
        lib.worker->holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(lib.state(), QString("idle"), kWorkerMs);
    }

    // An image that chitra-sync recorded for the index as used long ago (`make_way`, see
    // test_shared_server.py) leaves a full cache first; one the user opened since stays theirs.
    void imagesForTheIndexMakeWay() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir) && QDir().mkpath(opts.cacheDir + "/display"));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const auto file = [&](const QString &name) { return opts.cacheDir + "/display/" + name; };
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        for (const auto &[name, used] : {std::pair{"opened", now - 1000}, {"index", now / 1000}, {"opened-since", now / 1000}, {"exported", now}}) {
            QVERIFY(write(file(name), QByteArray(100, 'x')));
            QVERIFY(db.recordCacheEntry(QStringLiteral("icloud|") + name, chitra::CacheTier::Display, QStringLiteral("display/") + name, 100, used));
        }
        chitra::CacheManager cache(&db, opts.cacheDir);
        QVERIFY(!cache.lookupPath("icloud|opened-since", chitra::CacheTier::Display).isEmpty()); // the user opens it
        cache.setOriginalsBudgetBytes(300);
        QCOMPARE(cache.enforceOriginalsBudget(), 1);
        QVERIFY(!QFile::exists(file("index")));
        for (const char *name : {"opened", "opened-since", "exported"})
            QVERIFY(QFile::exists(file(name)));
    }

    // #467: a removal of the library waits until the run is gone, which could make its files anew.
    void indexJobIsGoneBeforeTheLibraryIs_data() {
        QTest::addColumn<QString>("state");
        QTest::addColumn<QByteArray>("command");
        QTest::addColumn<bool>("quit");
        QTest::addColumn<bool>("stops");
        QTest::newRow("another account's") << "account_mismatch" << QByteArray("clear_library") << false << true;
        QTest::newRow("sign out and remove") << "authenticated" << QByteArray("sign_out") << false << true;
        QTest::newRow("quitting meanwhile") << "authenticated" << QByteArray("sign_out") << true << true;
        QTest::newRow("quitting, but it hangs") << "authenticated" << QByteArray("sign_out") << true << false;
    }

    void indexJobIsGoneBeforeTheLibraryIs() {
        QFETCH(QString, state);
        QFETCH(QByteArray, command);
        QFETCH(bool, quit);
        QFETCH(bool, stops);
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        opts.program = SearchWorker::program(opts.dataDir);
        if (!stops) { // the worker of a program, as in the app: both have to go
            QVERIFY(write(dir.filePath("program.py"), "import signal, subprocess, sys\n"
                "worker = subprocess.Popen(sys.argv[1:], start_new_session=True)\n"
                "signal.signal(signal.SIGTERM, lambda *_: worker.terminate())\n"
                "worker.wait()\n"));
            opts.program = QStringList{"python3", dir.filePath("program.py")} + opts.program;
        }
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSidecar(dir.path(), "state, build_pid = '" + state.toUtf8() + "', '"
            + QDir(opts.dataDir).filePath("build-pid").toUtf8() + "'\n" R"PY(
def runs(): # #705: a process on its way out may vanish between two reads, fail one, or show as X
    try:
        pid = Path(build_pid).read_text().strip()
        return bool(pid) and Path('/proc', pid, 'stat').read_text().rsplit(')')[-1].split()[0] not in ('Z', 'X')
    except OSError: # gone, or going (ESRCH)
        return False
for line in sys.stdin:
    msg = json.loads(line)
    note('commands', msg['cmd'] + (' while the build runs' if msg['cmd'] != 'auth_resume' and runs() else ''))
    if msg['cmd'] == 'hello': emit('hello', id=msg.get('id'), ok=True, protocol=15)
    if msg['cmd'] == 'auth_resume': auth(state, apple_id='qa@example.com')
    if msg['cmd'] == 'shutdown': break
)PY", QStringLiteral("sidecar.py"));
        QVERIFY(!opts.syncExecutable.isEmpty());
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 3, 2)));
        SearchWorker worker(opts.dataDir);
        worker.status({{"index", "missing"}, {"provider", "cpu"}});
        worker.build({});
        worker.holdBuild(true);
        worker.holdStop(true);
        const auto sent = [&](const QByteArray &what) {
            QFile log(dir.filePath("commands"));
            return log.open(QIODevice::ReadOnly) ? int(log.readAll().split('\n').count(what)) : 0;
        };
        auto owner = std::make_unique<chitra::Backend>(opts, nullptr);
        chitra::Backend &backend = *owner;
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), state, kWorkerMs);
        chitra::IndexJob *job = backend.indexJob();
        job->check("");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);

        state == "authenticated" ? backend.signOut(true) : backend.clearLibrary();
        QVERIFY(backend.isIndexRunning());
        QVERIFY(!job->start());
        backend.retryAuth(); // it answers this after anything it was sent before
        QTRY_COMPARE_WITH_TIMEOUT(sent("auth_resume"), 2, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), state, kWorkerMs);
        QCOMPARE(sent(command), 0);
        if (quit) { // what was asked for isn't forgotten
            std::thread later;
            if (stops) {
                later = std::thread([&] {
                    QThread::msleep(300); // the time to do it too early
                    worker.holdStop(false);
                });
            }
            owner.reset();
            if (later.joinable())
                later.join();
            QCOMPARE(sent(command + " while the build runs"), 0);
            QCOMPARE(sent(command), 1);
            QCOMPARE(worker.stopped(), stops ? 1 : 0);
            return;
        }
        worker.holdStop(false);
        QTRY_COMPARE_WITH_TIMEOUT(sent(command), 1, kWorkerMs);
        QCOMPARE(worker.stopped(), 1);
        QVERIFY(!backend.isIndexRunning());
        QCOMPARE(backend.authState(), QString("clearing_library"));
        QVERIFY(!job->start()); // nor while it is being removed
        QVERIFY(!backend.isIndexRunning());
    }

    // #467: a search that runs when the build ends may have read the index before: it runs again.
    void indexJobHasTheRunningSearchRunAgain() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        opts.program = SearchWorker::program(opts.dataDir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        worker.find({});
        worker.status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3}});
        worker.build({});
        worker.holdBuild(true);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        backend.indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(backend.indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(backend.indexJob()->start());
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        worker.hold(true);
        QSignalSpy started(backend.search(), &chitra::SearchController::superseded);
        backend.search()->run("dogs");
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs);
        started.clear();
        worker.find({rows[1].id});
        worker.holdBuild(false);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isIndexRunning(), kWorkerMs);
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 1, kWorkerMs);
        QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + rows[1].id);
        QCOMPARE(started.count(), 1); // again, once
        QCOMPARE(worker.asked().size(), 3); // the description is the same
    }

    // #467: a run that ends while one of the people is looked at: Esc comes back to the new numbers.
    void indexJobHasPeopleCountedAgain() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        opts.program = SearchWorker::program(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 2, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Ben');"));
        SearchWorker worker(opts.dataDir);
        worker.people({{"p1", 1}});
        worker.find({rows[0].id});
        worker.status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3}});
        worker.build({});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 4, kWorkerMs);
        const auto photos = [&] { return backend.people()->people().first().toMap()["photos"].toInt(); };
        backend.setView("people");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("people"), kWorkerMs);
        QCOMPARE(photos(), 1);
        backend.openPerson("p1", "Ben");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        worker.people({{"p1", 3}});
        backend.indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(backend.indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(backend.indexJob()->start());
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isIndexRunning(), kWorkerMs);
        QCOMPARE(backend.activeView(), QString("search")); // it had photos already
        backend.leaveSearch();
        QCOMPARE(backend.activeView(), QString("people"));
        QTRY_COMPARE_WITH_TIMEOUT(photos(), 3, kWorkerMs);
    }

    // #467: the whole way, with the real `chitra index` in between: Stop reaches the worker, and so
    // does closing the app. Removing the library stops it too.
    // What an index run that ends asks of a search meanwhile (runAgain) is about that search alone.
    void backendSearchRunsAgainOnlyForItself() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 3, 2);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[1].id});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 6, kWorkerMs);
        chitra::SearchController *search = backend.search();
        QStringList ended; // what was searched for, each time
        const auto note = [&](const chitra::SearchResultPtr &result) { ended << result->query.text; };
        connect(search, &chitra::SearchController::found, this, note);
        const auto has = [&](const char *text) { return worker.asked().contains(QStringLiteral("describe ") + QLatin1String(text)); };
        const auto again = [&] { connect(search, &chitra::SearchController::found, search, [&] { search->runAgain(); }, Qt::SingleShotConnection); };

        // Found, and its photos being read: once more after that.
        again();
        search->run("first");
        QTRY_COMPARE_WITH_TIMEOUT(ended, QStringList({"first", "first"}), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(backend.activeView(), QString("search"));

        // Ended by the user: neither that one nor what was there before.
        worker.hold(true);
        search->run("second");
        QTRY_VERIFY_WITH_TIMEOUT(has("second"), kWorkerMs);
        search->runAgain();
        search->cancel();
        QCoreApplication::sendPostedEvents(search);
        QVERIFY(!search->isRunning());
        search->run("second");
        QTRY_COMPARE_WITH_TIMEOUT(search->text(), QString("second"), kWorkerMs);
        search->runAgain();
        backend.setView("all");
        QCoreApplication::sendPostedEvents(search);
        QVERIFY(!search->isRunning());
        QCOMPARE(ended.size(), 2);

        // Shown, and before it runs again a newer one is started, or that is ended.
        worker.hold(false);
        chitra::SearchController alone({opts.dataDir, opts.cacheDir, false});
        connect(&alone, &chitra::SearchController::found, this, note);
        for (const bool ends : {false, true}) {
            chitra::SearchResultPtr result;
            connect(&alone, &chitra::SearchController::found, this, [&](const chitra::SearchResultPtr &found) { result = found; }, Qt::SingleShotConnection);
            alone.run("third");
            QTRY_VERIFY_WITH_TIMEOUT(result, kWorkerMs);
            alone.runAgain();
            alone.show(result);
            worker.hold(true);
            alone.run("newer");
            if (ends)
                alone.cancel();
            QCoreApplication::sendPostedEvents(&alone);
            QCOMPARE(alone.isRunning(), !ends);
            if (!ends)
                QTRY_COMPARE_WITH_TIMEOUT(alone.text(), QString("newer"), kWorkerMs);
            alone.cancel();
            worker.hold(false);
            QCOMPARE(ended.count("third"), ends ? 2 : 1);
        }
    }

    // A stop asked for while a worker starts is sent once its program runs (#508). Before that the
    // child is a copy of this process, and takes the signal as this process would.
    void indexWorkerIsStoppedOnlyOnceItRuns() {
        int held[2], release[2];
        QVERIFY(::pipe2(held, O_CLOEXEC) == 0 && ::pipe2(release, O_CLOEXEC) == 0);
        QProcess worker;
        worker.setProgram("sleep");
        worker.setArguments({"600"});
        // Held before its program runs: a SIGTERM sent meanwhile waits, and is seen on release.
        worker.setChildProcessModifier([held, release] {
            sigset_t term, waiting;
            sigemptyset(&term);
            sigaddset(&term, SIGTERM);
            sigprocmask(SIG_BLOCK, &term, nullptr);
            char byte = 0;
            if (::write(held[1], &byte, 1) != 1 || ::read(release[0], &byte, 1) != 1)
                _exit(41);
            sigpending(&waiting);
            if (sigismember(&waiting, SIGTERM))
                _exit(42);
            sigprocmask(SIG_UNBLOCK, &term, nullptr);
        });
        worker.start();
        char byte = 0;
        QVERIFY(::read(held[0], &byte, 1) == 1);
        QCOMPARE(worker.state(), QProcess::Starting);
        chitra::indexworker::stop(worker);
        QVERIFY(::write(release[1], &byte, 1) == 1);
        QVERIFY(worker.waitForFinished(kWorkerMs));
        for (const int fd : {held[0], held[1], release[0], release[1]})
            ::close(fd);
        // Ended by the signal, as `sleep`; 42 would be the copy of this process, signalled too early.
        QVERIFY2(worker.exitStatus() == QProcess::CrashExit, qPrintable(QString::number(worker.exitCode())));
    }

    void indexJobStopsTheWorker_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"stop", "quit", "quit, but it hangs", "library removed"})
            QTest::newRow(how) << how;
    }

    void indexJobStopsTheWorker() {
        QFETCH(QString, how);
        QTemporaryDir home;
        auto opts = backendOptions(home);
        opts.dataDir = home.filePath("data/chitra");
        opts.cacheDir = home.filePath("cache/chitra");
        opts.program = {QCoreApplication::applicationDirPath() + "/chitra"};
        const QMap<QByteArray, QByteArray> old{{"XDG_DATA_HOME", qgetenv("XDG_DATA_HOME")}, {"XDG_CACHE_HOME", qgetenv("XDG_CACHE_HOME")}};
        const auto restore = qScopeGuard([&] {
            for (auto it = old.cbegin(); it != old.cend(); ++it)
                it->isNull() ? qunsetenv(it.key()) : qputenv(it.key(), *it);
        });
        qputenv("XDG_DATA_HOME", home.filePath("data").toUtf8());
        qputenv("XDG_CACHE_HOME", home.filePath("cache").toUtf8());
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), syncRows("s", QDate(2025, 1, 3), 3, 2)));
        SearchWorker worker(opts.dataDir);
        worker.removeIndex();
        worker.status({{"index", "missing"}, {"provider", "cpu"}});
        worker.build({QJsonObject{{"event", "start"}, {"stage", "images"}, {"total", 6}, {"provider", "CPUExecutionProvider"}}}, 0);
        worker.holdBuild(true);
        auto backend = std::make_unique<chitra::Backend>(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend->totalCount(), 6, kWorkerMs);
        QVERIFY(!backend->isIndexRunning());
        QCOMPARE(worker.asked(), QStringList()); // nothing by itself
        chitra::IndexJob *job = backend->indexJob();
        job->check("");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        QTRY_COMPARE_WITH_TIMEOUT(job->statusText(), QString("Indexing 0 of 6"), kWorkerMs);
        QVERIFY(backend->isIndexRunning());
        QVERIFY2(worker.asked().last().startsWith("build --json-progress"), qPrintable(worker.asked().last()));
        if (how == "stop") {
            job->stop();
            QCOMPARE(job->statusText(), QString("Stopping…"));
            QTRY_VERIFY_WITH_TIMEOUT(!backend->isIndexRunning(), kWorkerMs);
            QCOMPARE(backend->noticeMessage(), QString("Stopped. Your progress is saved."));
        } else if (how.startsWith("quit")) {
            const bool hangs = how != "quit";
            worker.holdStop(hangs);
            QFile pid(QDir(opts.dataDir).filePath("build-pid"));
            QVERIFY(pid.open(QIODevice::ReadOnly));
            const qint64 build = pid.readAll().trimmed().toLongLong();
            QVERIFY(SearchWorker::lives(build));
            backend.reset();
            QVERIFY(!SearchWorker::lives(build)); // gone with the app, or on its way (#705)
            QCOMPARE(worker.stopped(), hangs ? 0 : 1);
            return;
        } else {
            backend->signOut(true);
            QTRY_VERIFY_WITH_TIMEOUT(!backend->isIndexRunning(), kWorkerMs);
        }
        QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), 1, kWorkerMs);
    }

    // #558: in-RAM day slicing used by date-only search must match CatalogDb::viewFilterSql's
    // boundaries (including undated localDay == 0 exclusion) while sharing GridText arenas.
    void snapshotSliceDaysMatchesSqlBoundaries() {
        chitra::SnapshotPtr base = chitra::makeSnapshot();
        auto addPhoto = [&](const char *id, int localDay, qint64 ts) {
            auto a = fixtures::asset(QString::fromLatin1(id), {}, localDay, ts);
            a.filename = a.assetId + QStringLiteral(".jpg");
            base->add(a);
        };
        addPhoto("d25b", 20250102, 1735800002000LL);
        addPhoto("d25a", 20250102, 1735800001000LL);
        addPhoto("d24dec", 20241231, 1735600000000LL);
        addPhoto("d24jun2", 20240615, 1718400002000LL);
        addPhoto("d24jun1", 20240615, 1718400001000LL);
        addPhoto("d24jan", 20240101, 1704067200000LL);
        addPhoto("d23", 20231231, 1703980800000LL);
        addPhoto("nodate", 0, 0);
        base->text.squeeze();
        base->rebuildDays();
        base->loaded = base->size();
        base->maxRowid = 42;

        const auto ids = [](const chitra::SnapshotPtr &s) {
            QStringList out;
            for (int i = 0; i < s->size(); ++i)
                out << s->photo(i).assetId();
            return out;
        };

        // Full year 2024: exact inclusive bounds, rebased day offsets, shared text arena.
        const chitra::SnapshotPtr y2024 = chitra::sliceDays(*base, 20240101, 20241231);
        QCOMPARE(ids(y2024), (QStringList{"d24dec", "d24jun2", "d24jun1", "d24jan"}));
        QVERIFY(y2024->fullyLoaded());
        QCOMPARE(y2024->maxRowid, qint64(42));
        QCOMPARE(y2024->days.size(), 3);
        QCOMPARE(y2024->days[0].localDay, 20241231);
        QCOMPARE(y2024->days[0].first, 0);
        QCOMPARE(y2024->days[0].count, 1);
        QCOMPARE(y2024->days[1].localDay, 20240615);
        QCOMPARE(y2024->days[1].first, 1);
        QCOMPARE(y2024->days[1].count, 2);
        QCOMPARE(y2024->days[2].localDay, 20240101);
        QCOMPARE(y2024->days[2].first, 3);
        QCOMPARE(y2024->days[2].count, 1);
        QCOMPARE(y2024->text.arenas().constFirst().constData(), base->text.arenas().constFirst().constData());

        // Single day.
        QCOMPARE(ids(chitra::sliceDays(*base, 20240615, 20240615)), (QStringList{"d24jun2", "d24jun1"}));
        // Open-ended upper bound (firstDay only).
        QCOMPARE(ids(chitra::sliceDays(*base, 20241231, 0)), (QStringList{"d25b", "d25a", "d24dec"}));
        // Open-ended lower bound (lastDay only): must exclude undated localDay == 0.
        QCOMPARE(ids(chitra::sliceDays(*base, 0, 20240101)), (QStringList{"d24jan", "d23"}));
        // Gap with no matching photos, and inverted range.
        QVERIFY(chitra::sliceDays(*base, 20240201, 20240501)->isEmpty());
        QVERIFY(chitra::sliceDays(*base, 20241231, 20240101)->isEmpty());
    }

    // #862: a search's photos picked from the whole library in memory are the very rows CatalogDb reads back for it,
    // in the same order, over seeded random libraries: days, times and ids that tie, ids that sort by their bytes, both
    // libraries, Shared Albums and uploads, hidden and deleted photos. The hits come from Catalog::match, as the search
    // field's do, or are any photos at all. Written after the library was read, a favorite or a delete changes no photo
    // it finds, and a new photo makes it read the catalog instead; once read again, the library is the catalog's.
    void searchFromMemoryIsTheCatalogsRead() {
        const QStringList ids = {"a", "a0", "a00", "B", "b", "b-1", "Z", "\u00e9", "e\u0301", "\u65e5", "~", "0", "q\"", "s\\", "t\t"};
        const QStringList cameras = {"Apple iPhone 15", "Canon EOS R5", "Sony A7"};
        const int days[] = {0, 20231231, 20240101, 20240101, 20240615, 20250102};
        int compared = 0, fellBack = 0, photos = 0, nearbyPhotos = 0;
        for (int seed = 1; seed <= 60; ++seed) {
            std::mt19937 random(seed);
            const auto below = [&](int n) { return int(random() % unsigned(n)); };
            QTemporaryDir dir;
            const QString data = dir.filePath("data"), dbPath = data + "/catalog.db";
            QVERIFY(QDir().mkpath(data));
            {
                chitra::CatalogDb db(dbPath);
                QVERIFY(db.open());
                QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
                if (seed % 3 != 0)
                    QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
                QVERIFY(db.upsertSource({"upload", "upload", "Uploads", "{}", 0, 0}));
            }
            QStringList keys; // "source|id" of every row
            int added = 0;
            const auto insert = [&](int count) {
                QByteArray sql = "BEGIN;";
                for (int i = 0; i < count; ++i) {
                    const int pick = below(20);
                    const QString source = pick < 16 ? "icloud" : pick < 18 ? "icloud_shared" : "upload";
                    const QString id = ids[below(int(ids.size()))] + (below(3) == 0 ? QString() : QString::number(added));
                    if (keys.contains(source + '|' + id))
                        continue;
                    keys << source + '|' + id;
                    ++added;
                    const QByteArray s = source.toUtf8(), a = id.toUtf8(), n = QByteArray::number(added);
                    const int day = days[below(6)];
                    const qint64 capture = day == 0 ? 0 : 1700000000000LL + below(4) * 1000;
                    sql += "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, thumb_checksum) VALUES ('" + s
                        + "', 'm" + n + "', 'IMG_" + n + (below(5) == 0 ? ".PNG" : ".HEIC") + "', '" + (below(6) == 0 ? "video" : "image")
                        + "', " + QByteArray::number(100 + below(4000)) + ", " + QByteArray::number(100 + below(4000)) + ", 't" + n + "');";
                    sql += "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, tz_offset_sec, local_day, "
                           "added_epoch_ms, is_favorite, is_hidden, is_deleted, is_live_photo, has_adjustments, edited_checksum, media_kinds, "
                           "duration_ms) VALUES ('" + s + "', '" + a + "', '" + (below(3) == 0 ? "SharedSync-1" : "PrimarySync") + "', 'm" + n
                        + "', " + QByteArray::number(capture) + ", " + QByteArray::number(below(3) * 3600) + ", " + QByteArray::number(day)
                        + ", " + QByteArray::number(1000 + below(9) * 1000) + ", " + QByteArray::number(below(3) == 0) + ", "
                        + QByteArray::number(below(12) == 0) + ", " + QByteArray::number(below(12) == 0) + ", " + QByteArray::number(below(4) == 0)
                        + ", " + QByteArray::number(below(5) == 0) + ", '" + (below(4) == 0 ? "e" + n : QByteArray()) + "', "
                        + QByteArray::number(1 << below(9)) + ", " + QByteArray::number(below(90000)) + ");";
                    const QStringList camera = cameras[below(3)].split(' ');
                    sql += "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) VALUES ('" + s + "', '" + a + "', '"
                        + camera[0].toUtf8() + "', '" + camera.mid(1).join(' ').toUtf8() + "');";
                }
                QVERIFY(execSql(dbPath, sql + "COMMIT;"));
            };
            insert(20 + below(200));
            if (QTest::currentTestFailed())
                return;
            const chitra::Library library = chitra::Library(below(3));
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            // As CatalogLoader reads the whole library, and a search's photos.
            const auto read = [&](chitra::CatalogFilter filter) {
                filter.library = db.effectiveLibrary(filter.library);
                chitra::SnapshotPtr snap = chitra::makeSnapshot();
                const auto add = [&](const chitra::GridAssetRow &row) {
                    snap->add(row);
                    return true;
                };
                db.beginRead();
                bool ok = db.streamGridAssets(filter, -1, add);
                for (const auto &group : filter.hits ? filter.hits->below : std::vector<chitra::SearchHits::Group>()) {
                    snap->beginBelow(group.day);
                    chitra::CatalogFilter below = filter;
                    below.hits = group.hits;
                    ok = db.streamGridAssets(below, -1, add) && ok;
                }
                db.endRead();
                snap->text.squeeze();
                snap->rebuildDays();
                snap->loaded = snap->size();
                return ok ? snap : nullptr;
            };
            chitra::CatalogFilter whole;
            whole.library = library;
            chitra::SnapshotPtr memory = read(whole);
            QVERIFY(memory && memory->daysMonotonic());
            const auto inMemory = [&](const chitra::PhotoKeys &hits) {
                for (qsizetype at = 0; at < hits.size(); ++at) {
                    bool found = false;
                    for (int i = 0; !found && i < memory->size(); ++i)
                        found = memory->photo(i).hasKey(hits.source(at), hits.id(at));
                    if (!found)
                        return false;
                }
                return true;
            };
            const auto keysOf = [](const chitra::CatalogSnapshot &s) {
                QStringList out;
                for (int i = 0; i < s.size(); ++i)
                    out << s.photo(i).compositeKey();
                return out;
            };
            // exact: every field of every photo and the days; else the photos, in order.
            // inMemory: each of the hits is in memory, so it must be taken from there.
            const auto compare = [&](const chitra::PhotoKeys &hits, int firstDay, int lastDay, bool exact, bool matched) {
                chitra::CatalogFilter filter;
                filter.library = library;
                auto shared = std::make_shared<chitra::SearchHits>();
                if (below(2) == 0) {
                    shared->keys = hits;
                } else { // some of them in groups below, in orders of their own; or all, as of a checked ranking (#994)
                    std::vector<qsizetype> parts[4];
                    const int groups = 1 + below(4);
                    const bool all = below(4) == 0;
                    for (qsizetype at = 0; at < hits.size(); ++at) {
                        if (all || below(3) == 0)
                            parts[below(groups)].push_back(at);
                        else
                            shared->keys.add(hits.source(at), hits.id(at));
                    }
                    for (int i = 0; i < groups; ++i) {
                        std::shuffle(parts[i].begin(), parts[i].end(), random);
                        auto group = std::make_shared<chitra::SearchHits>();
                        group->ranked = true;
                        for (const qsizetype at : parts[i])
                            group->keys.add(hits.source(at), hits.id(at));
                        shared->below.push_back({chitra::kBestDay - i, group});
                    }
                }
                filter.hits = shared;
                filter.firstDay = firstDay;
                filter.lastDay = lastDay;
                const chitra::SnapshotPtr sql = read(filter);
                const chitra::SnapshotPtr ram = chitra::pickHits(*memory, *shared, firstDay, lastDay);
                QVERIFY(sql);
                const QByteArray where = QByteArray("seed ") + QByteArray::number(seed) + " library " + QByteArray::number(int(library))
                    + " days " + QByteArray::number(firstDay) + ".." + QByteArray::number(lastDay);
                if (!ram) {
                    QVERIFY2(!inMemory(hits), where + ": every photo is in memory, but it read the catalog");
                    QVERIFY2(!matched, where + ": photos a search found aren't in memory");
                    ++fellBack;
                    return;
                }
                QVERIFY2(inMemory(hits), where);
                QCOMPARE(keysOf(*ram), keysOf(*sql));
                QCOMPARE(ram->below.size(), sql->below.size());
                nearbyPhotos += ram->size() - ram->ownCount();
                if (exact) {
                    for (int i = 0; i < sql->size(); ++i)
                        QVERIFY2(ram->photo(i) == sql->photo(i), where + " photo " + QByteArray::number(i));
                    QCOMPARE(ram->days.size(), sql->days.size());
                    for (int d = 0; d < sql->days.size(); ++d) {
                        QCOMPARE(ram->days[d].localDay, sql->days[d].localDay);
                        QCOMPARE(ram->days[d].first, sql->days[d].first);
                        QCOMPARE(ram->days[d].count, sql->days[d].count);
                    }
                    QVERIFY(ram->fullyLoaded() && !ram->ranked);
                    if (!ram->isEmpty())
                        QCOMPARE(ram->text.arenas().constFirst().constData(), memory->text.arenas().constFirst().constData());
                }
                ++compared;
                photos += ram->size();
            };
            // What the search field finds: by date, favorite, kind and camera, in the library chosen.
            const auto searches = [&](bool exact, bool matched) {
                chitra::query::Catalog catalog(data, dir.filePath("cache"));
                QString error;
                QVERIFY2(catalog.open(&error), qPrintable(error));
                for (int search = 0; search < 8; ++search) {
                    chitra::query::Filters filters;
                    filters.library = library;
                    int firstDay = 0, lastDay = 0;
                    if (below(2) == 0) {
                        firstDay = days[1 + below(5)];
                        lastDay = below(2) == 0 ? 0 : std::max(firstDay, days[1 + below(5)]);
                        if (below(4) == 0) { // up to a day
                            lastDay = firstDay;
                            firstDay = 0;
                        }
                        if (firstDay > 0)
                            filters.from = QDate(firstDay / 10000, firstDay / 100 % 100, firstDay % 100);
                        if (lastDay > 0)
                            filters.to = QDate(lastDay / 10000, lastDay / 100 % 100, lastDay % 100);
                    }
                    filters.favorite = below(4) == 0;
                    if (below(4) == 0)
                        filters.mediaKinds << (1 << below(9));
                    if (below(3) == 0)
                        filters.cameras << cameras[below(3)];
                    const chitra::query::Matches matches = catalog.match(filters, [] { return false; }, &error);
                    QVERIFY2(error.isEmpty(), qPrintable(error));
                    chitra::PhotoKeys hits;
                    for (const chitra::query::Matches::Match &photo : matches.photos)
                        hits.add(photo.source.toStdString(), photo.id.toStdString());
                    compare(hits, firstDay, lastDay, exact, matched);
                    if (QTest::currentTestFailed())
                        return;
                }
            };
            searches(true, true);
            if (QTest::currentTestFailed())
                return;
            // Any photos at all, in any order: those of the other library, Shared Albums, hidden, deleted or unknown too.
            for (int search = 0; search < 8; ++search) {
                QStringList some = keys;
                std::shuffle(some.begin(), some.end(), random);
                some = some.mid(0, below(int(some.size()) + 1));
                if (below(4) == 0)
                    some << "icloud|nowhere";
                chitra::PhotoKeys hits;
                for (const QString &key : some)
                    hits.add(key.section('|', 0, 0).toStdString(), key.section('|', 1).toStdString());
                const int firstDay = below(3) == 0 ? days[1 + below(5)] : 0;
                compare(hits, firstDay, below(3) == 0 ? days[1 + below(5)] : 0, true, false);
                if (QTest::currentTestFailed())
                    return;
            }
            // Written after memory was read and not read since: a favorite and a delete, as the sidecar writes them…
            QByteArray writes = "BEGIN;";
            for (int i = 0; i < 1 + below(6); ++i) {
                const QString key = keys[below(int(keys.size()))];
                writes += "UPDATE assets SET " + QByteArray(below(2) == 0 ? "is_favorite = 1 - is_favorite" : "is_deleted = 1")
                    + " WHERE source_id = '" + key.section('|', 0, 0).toUtf8() + "' AND asset_id = '" + key.section('|', 1).toUtf8() + "';";
            }
            QVERIFY(execSql(dbPath, writes + "COMMIT;"));
            searches(false, true);
            if (QTest::currentTestFailed())
                return;
            // …and new photos: whatever a search finds of them, it reads from the catalog (compare checks that).
            insert(1 + below(5));
            if (QTest::currentTestFailed())
                return;
            searches(false, false);
            if (QTest::currentTestFailed())
                return;
            // After the sync the library is read again, and is the catalog's.
            memory = read(whole);
            searches(true, true);
            if (QTest::currentTestFailed())
                return;
        }
        qInfo("%d searches compared (%d photos), %d read from the catalog", compared, photos, fellBack);
        QVERIFY(compared > 1500 && photos > 20000 && nearbyPhotos > 2000 && fellBack > 300); // both ways, many times
    }

    // A search after a ranked one, which the catalog read, is still taken from memory. A photo deleted or hidden after
    // a search found it, and before its grid is built with no batch yet, is left out as the catalog's read leaves it
    // out; and the first change to the edited version of a photo a search took from memory reaches the viewer, though
    // such a snapshot doesn't know its photos' edits (#864).
    void searchFromMemoryAfterAWriteIsTheCatalogs() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 20, 10);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        using Kind = chitra::CatalogLoader::Message::Kind;
        chitra::CatalogLoader loader(dbPath);
        QVector<chitra::CatalogLoader::Message> messages;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) { messages.push_back(std::move(m)); });
        const auto take = [&](Kind kind) {
            chitra::CatalogLoader::Message out;
            const auto of = [&](const chitra::CatalogLoader::Message &m) { return m.kind == kind || m.kind == Kind::Failed; };
            if (QTest::qWaitFor([&] { return std::any_of(messages.cbegin(), messages.cend(), of); }, 10000))
                out = std::move(*std::find_if(messages.begin(), messages.end(), of));
            messages.clear();
            return out;
        };
        const auto keysOf = [](const chitra::SnapshotPtr &s) {
            QStringList out;
            for (int i = 0; s && i < s->size(); ++i)
                out << s->photo(i).compositeKey();
            return out;
        };
        const auto catalogsRead = [&](const chitra::CatalogFilter &filter) {
            chitra::CatalogDb db(dbPath);
            QStringList out;
            if (db.open())
                db.streamGridAssets(filter, -1, [&](const chitra::GridAssetRow &row) {
                    out << QString::fromUtf8(row.sourceId.data(), qsizetype(row.sourceId.size())) + '|'
                            + QString::fromUtf8(row.assetId.data(), qsizetype(row.assetId.size()));
                    return true;
                });
            return out;
        };
        loader.startFullLoad(1, {}, 0, 0);
        const chitra::SnapshotPtr library = take(Kind::FirstPart).snapshot;
        QVERIFY(library && library->fullyLoaded());
        QCOMPARE(library->size(), 200);
        const auto fromLibrary = [&](const chitra::SnapshotPtr &s) {
            return s->text.arenas().constFirst().constData() == library->text.arenas().constFirst().constData();
        };
        auto hits = std::make_shared<chitra::SearchHits>();
        for (qsizetype i = 0; i < seed.size(); i += 2)
            hits->keys.add("icloud", seed[i].id.toStdString());
        chitra::CatalogFilter search;
        search.hits = hits;
        // A ranked search first, which the catalog reads (#864 review).
        auto best = std::make_shared<chitra::SearchHits>();
        best->keys.add("icloud", seed[7].id.toStdString());
        best->ranked = true;
        chitra::CatalogFilter ranked;
        ranked.hits = best;
        loader.startFullLoad(2, ranked, 0, 0);
        QCOMPARE(keysOf(take(Kind::FirstPart).snapshot), QStringList{"icloud|" + seed[7].id});

        // Nothing written since the library was read: from memory.
        loader.startSearchInMemory(2, search, library, {}, 0, 0);
        const chitra::SnapshotPtr picked = take(Kind::FirstPart).snapshot;
        QVERIFY(picked);
        QCOMPARE(keysOf(picked).size(), 100);
        QCOMPARE(keysOf(picked), catalogsRead(search));
        QVERIFY(fromLibrary(picked));
        // Read again with nothing written (after another read, which this verify can't count on), it has no new edit...
        chitra::CatalogFilter favorites;
        favorites.favoritesOnly = true;
        loader.startFullLoad(3, favorites, 0, 0);
        QVERIFY(take(Kind::FirstPart).snapshot);
        loader.startUpdate(3, search, 0, 0, picked, true);
        const chitra::CatalogLoader::Message unchanged = take(Kind::Update);
        QCOMPARE(unchanged.kind, Kind::Update);
        QVERIFY(!unchanged.changed);
        QVERIFY(!unchanged.editedChanged);
        // ...and its first verify after only the edited version of one of them changed says so.
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'e-2' WHERE asset_id = '" + seed[4].id.toUtf8() + "';"));
        loader.startUpdate(4, search, 0, 0, picked, true);
        const chitra::CatalogLoader::Message update = take(Kind::Update);
        QCOMPARE(update.kind, Kind::Update);
        QVERIFY(!update.changed);
        QVERIFY(update.editedChanged);
        QVERIFY(update.snapshot->editedHashValid);

        // Found, then deleted and hidden before the grid is built, with no batch yet: the catalog is read, without them.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + seed[0].id.toUtf8() + "';"
                                "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + seed[2].id.toUtf8() + "';"));
        loader.startSearchInMemory(5, search, library, {}, 0, 0);
        const chitra::SnapshotPtr after = take(Kind::FirstPart).snapshot;
        QVERIFY(after);
        QCOMPARE(keysOf(after), catalogsRead(search));
        QCOMPARE(keysOf(after).size(), 98);
        QVERIFY(!fromLibrary(after));
    }

    // #558: date-only search slices an up-to-date library snapshot in RAM (including when
    // refining from another search), falls back to SQLite from filtered views, and refreshes
    // counts, snapshots and cached people when catalog.db changes.
    void dateSearchFastPathMatchesSqlAndTracksCatalogChanges() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // 3 days in Jan 2025 (Jan 1..3) + 3 days in Dec 2024 (Dec 29..31), 2 photos/day.
        QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 3), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath,
                        "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE '%-001';"
                        "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + rows[0].id.toUtf8() + "';"));
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 12, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(backend.hasSharedLibrary(), kWorkerMs);
        chitra::SearchController *search = backend.search();

        const auto shown = [&] {
            QStringList out;
            for (int i = 0; i < model->totalAssets(); ++i)
                out << model->compositeKeyAt(i).section('|', 1);
            return out;
        };

        // 1. From All Photos (in-RAM slice) -> refine to another date (slices from parked All Photos).
        search->run("2024");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("search") && !search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 6);
        const QStringList inRam2024 = shown();

        search->run("January 2025");
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 6);
        const QStringList inRamJan2025 = shown();
        QVERIFY(inRamJan2025 != inRam2024);
        QCOMPARE(inRamJan2025.first(), rows[0].id);

        // Empty date range via in-RAM slice.
        search->run("2019");
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 0);
        QCOMPARE(backend.allCount(), 12);
        QCOMPARE(backend.favoritesCount(), 1);

        // 2. From Favorites (SQLite fallback via CatalogLoader and its cached counts):
        // must match the in-RAM slice byte-for-byte.
        backend.setView("favorites");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 1, kWorkerMs);
        search->run("2024");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("search") && !search->isRunning(), kWorkerMs);
        QCOMPARE(shown(), inRam2024);
        QCOMPARE(backend.allCount(), 12);
        QCOMPARE(backend.favoritesCount(), 1);

        // 3. Library switcher (Personal only): half the 2024 photos.
        backend.leaveSearch();
        backend.setView("all");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 12, kWorkerMs);
        backend.setLibrary("personal");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 6, kWorkerMs);
        search->run("2024");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("search") && !search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 3);
        backend.leaveSearch();
        backend.setLibrary("both");
        QTRY_COMPARE_WITH_TIMEOUT(model->totalAssets(), 12, kWorkerMs);

        // 4. External DB write (favorite + delete + new named person) moves the catalog's revision:
        // counts cache, parked snapshot, and SearchController's cached people names.
        QVERIFY(execSql(dbPath,
                        "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + rows[6].id.toUtf8() + "';"
                        "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + rows[7].id.toUtf8() + "';"
                        "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Elena');"));
        backend.setView("favorites"); // triggers CatalogLoader full load at the new revision
        QTRY_COMPARE_WITH_TIMEOUT(backend.favoritesCount(), 2, kWorkerMs);
        QCOMPARE(backend.allCount(), 11);
        QCOMPARE(backend.peopleCount(), 1);

        // Searching "2024" now sees the deletion (5 instead of 6).
        search->run("2024");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("search") && !search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 5);

        // Newly synced person name is recognized by SearchController's updated named-people list.
        SearchWorker worker(opts.dataDir);
        worker.faces("p1", {rows[0].id});
        backend.leaveSearch();
        search->run("Elena");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("search") && !search->isRunning(), kWorkerMs);
        QCOMPARE(shown(), QStringList(rows[0].id)); // as words, "Elena" would be a description
    }

    // #558: the photos in memory answer a date search only while they are the catalog's. From a
    // batch of sync's until it has been read (its reload waits to gather more) and the pass after
    // the sync has run, the catalog itself is read: for the photos, from the library and from
    // another search, and for the name of someone who came with the batch.
    void dateSearchReadsTheCatalogWhileABatchWaits() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // January 2025, and enough of it that a batch waits for more instead of being read at once.
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 31), 31, 8);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 248, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::ICloudSource *sync = backend.icloudSource();
        int added = 0;
        const auto batch = [&](const QByteArray &also = {}) {
            SyncRow row;
            row.id = QStringLiteral("new-%1").arg(++added);
            row.localDay = 20250110 + added;
            row.captureMs = QDateTime(QDate(2025, 1, 10 + added), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            const bool ok = execSql(dbPath, syncUpsertSql({row}) + also);
            emit sync->syncProgress("icloud", 0, 0, "indexing");
            emit sync->catalogChanged(false);
            return ok;
        };
        // The pass after a sync, seen by a favorite that only it reads.
        int favorites = 0;
        const auto syncEnds = [&] {
            const bool ok = execSql(dbPath, "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + rows[favorites++].id.toUtf8() + "';");
            emit sync->syncProgress("icloud", 0, 0, "idle");
            return ok;
        };
        // The text of the photos shown: a search answered from memory shares the library's.
        const auto text = [&] { return model->snapshot()->text.arenas().constFirst().constData(); };

        // The first batch is read at once. After the sync, memory is the catalog again.
        QVERIFY(batch());
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 249, kWorkerMs);
        QVERIFY(syncEnds());
        QTRY_COMPARE_WITH_TIMEOUT(backend.favoritesCount(), 1, kWorkerMs);
        const char *library = text();
        search->run("January 2025");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("search") && !search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 249);
        QCOMPARE(text(), library);

        // A batch that waits, while the library is parked behind a search: its photo is found.
        QVERIFY(batch());
        search->run("2025");
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 250);
        QVERIFY(text() != library);

        // Someone named in a batch is a person to the search that follows, not words.
        SearchWorker worker(opts.dataDir);
        worker.faces("p1", {rows[0].id});
        QVERIFY(batch("INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Elena');"));
        search->run("Elena");
        QTRY_VERIFY_WITH_TIMEOUT(!search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 1); // as words, "Elena" would be a description
        QCOMPARE(model->compositeKeyAt(0), "icloud|" + rows[0].id);

        // And with the library on screen.
        backend.leaveSearch();
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("all") && model->loadedCount() == 251, kWorkerMs);
        QVERIFY(syncEnds());
        QTRY_COMPARE_WITH_TIMEOUT(backend.favoritesCount(), 2, kWorkerMs);
        library = text();
        QVERIFY(batch());
        search->run("2025");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("search") && !search->isRunning(), kWorkerMs);
        QCOMPARE(model->totalAssets(), 252);
        QVERIFY(text() != library);
    }

    // #862: a search that isn't ranked takes its photos from the library in memory while that is the catalog's, and
    // they are the photos the catalog reads for it, in its order: settled, and right after the sync; but with a favorite
    // or a delete written that no batch told of yet, while a batch waits, and with a photo found that memory doesn't hold
    // yet, the catalog is read.
    void searchTakesThePhotosInMemoryWhileTheyAreTheCatalogs() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // December 2024 and January 2025, and enough that a batch waits for more instead of being read at once.
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 15), 31, 8);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QStringList hers; // every third photo, and those that come
        for (qsizetype i = 0; i < rows.size(); i += 3)
            hers << rows[i].id;
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p1', 'Elena');"
                                "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('" + rows[3].id.toUtf8() + "', '" + rows[4].id.toUtf8() + "');"));
        SearchWorker worker(opts.dataDir);
        worker.faces("p1", hers);
        LibraryReads reads;
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 248, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::ICloudSource *sync = backend.icloudSource();
        chitra::SearchResultPtr found;
        connect(search, &chitra::SearchController::found, this, [&](const chitra::SearchResultPtr &result) { found = result; });

        const auto shown = [&] {
            QStringList out;
            for (int i = 0; i < model->totalAssets(); ++i)
                out << model->compositeKeyAt(i);
            return out;
        };
        // What the catalog reads for the search shown, now.
        const auto catalogsRead = [&] {
            chitra::CatalogFilter filter;
            filter.hits = found->hits;
            if (const chitra::SearchChip *date = found->query.date()) {
                filter.firstDay = date->firstDay;
                filter.lastDay = date->lastDay;
            }
            chitra::CatalogDb db(dbPath);
            QStringList out;
            if (db.open())
                db.streamGridAssets(filter, -1, [&](const chitra::GridAssetRow &row) {
                    out << QString::fromUtf8(row.sourceId.data(), qsizetype(row.sourceId.size())) + '|'
                            + QString::fromUtf8(row.assetId.data(), qsizetype(row.assetId.size()));
                    return true;
                });
            return out;
        };
        // Photos taken from memory share the text of the library's (held here, so that no other text can take its place).
        chitra::SnapshotPtr library = model->snapshot();
        const auto fromLibrary = [&] {
            return model->snapshot()->text.arenas().constFirst().constData() == library->text.arenas().constFirst().constData();
        };
        const auto run = [&](const QString &typed) {
            found.reset();
            search->run(typed);
            return QTest::qWaitFor([&] { return backend.activeView() == QString("search") && !search->isRunning() && found; }, kWorkerMs);
        };
        const auto leave = [&](int photos) {
            backend.leaveSearch();
            return QTest::qWaitFor([&] { return backend.activeView() == QString("all") && model->loadedCount() == photos; }, kWorkerMs);
        };

        // Settled: a person, and with a date or a favorite too. Nothing is read back.
        for (const QString &typed : {QString("Elena"), QString("Elena December 2024"), QString("Elena favorites")}) {
            const int grid = reads.count(LibraryReads::Grid);
            QVERIFY2(run(typed), qPrintable(typed));
            QCOMPARE(reads.count(LibraryReads::Grid), grid);
            QVERIFY(model->totalAssets() > 0);
            QCOMPARE(shown(), catalogsRead());
            QVERIFY(fromLibrary());
            QVERIFY(leave(248));
        }
        QCOMPARE(model->totalAssets(), 248);
        QVERIFY(run("Elena"));
        QCOMPARE(model->totalAssets(), int(hers.size()));
        // A sync that brought nothing reads them no more than the library's (#851).
        const int grid = reads.count(LibraryReads::Grid);
        emit sync->syncProgress("icloud", 0, 0, "changes");
        emit sync->syncProgress("icloud", 0, 0, "idle");
        QVERIFY(backend.isReadingCatalog());
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isReadingCatalog(), kWorkerMs);
        QCOMPARE(reads.count(LibraryReads::Grid), grid);
        QCOMPARE(model->totalAssets(), int(hers.size()));

        // A delete and a favorite the sidecar wrote, before its batch is here: memory is no longer the catalog's, which is
        // read. (The library parked behind the search reads what it missed of that sync first.)
        QVERIFY(leave(248));
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isReadingCatalog(), kWorkerMs);
        library = model->snapshot();
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + hers[1].toUtf8() + "';"
                                "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + hers[2].toUtf8() + "';"));
        for (const QString &typed : {QString("Elena"), QString("Elena favorites")}) {
            QVERIFY2(run(typed), qPrintable(typed));
            QCOMPARE(shown(), catalogsRead());
            QVERIFY(!fromLibrary());
            QVERIFY(leave(248));
        }
        QVERIFY(run("Elena"));
        QCOMPARE(model->totalAssets(), int(hers.size()) - 1);
        QVERIFY(run("Elena favorites"));
        QVERIFY(shown().contains("icloud|" + hers[2]));

        // A batch with a new photo of hers waits for more: the catalog is read, and has it.
        QVERIFY(leave(248));
        SyncRow row;
        row.id = "new-1";
        row.localDay = 20250115;
        row.captureMs = QDateTime(QDate(2025, 1, 15), QTime(23, 0), QTimeZone::UTC).toMSecsSinceEpoch();
        QVERIFY(execSql(dbPath, syncUpsertSql({row})));
        hers << row.id;
        worker.people({}); // a face_photos row for it
        worker.faces("p1", hers);
        emit sync->syncProgress("icloud", 0, 0, "indexing");
        emit sync->catalogChanged(false);
        QVERIFY(run("Elena"));
        QCOMPARE(shown(), catalogsRead());
        QCOMPARE(shown().first(), "icloud|new-1");
        QVERIFY(!fromLibrary());
        // Another that moves a photo of hers to another day: memory would still have it where it was.
        QVERIFY(leave(248));
        QVERIFY(execSql(dbPath, "UPDATE assets SET local_day = 20241220, capture_epoch_ms = "
                                    + QByteArray::number(QDateTime(QDate(2024, 12, 20), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch())
                                    + " WHERE asset_id = '" + hers[3].toUtf8() + "';"));
        emit sync->catalogChanged(false);
        QVERIFY(run("Elena"));
        QCOMPARE(shown(), catalogsRead());
        QVERIFY(shown().indexOf("icloud|" + hers[3]) > shown().indexOf("icloud|" + hers[20]));
        QVERIFY(!fromLibrary());

        // Right after the sync the library is the catalog's again, and the search is taken from it. The pass after
        // the sync is seen by a favorite that only it reads.
        backend.leaveSearch();
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == QString("all") && model->compositeKeyAt(0) == "icloud|new-1", kWorkerMs);
        QCOMPARE(backend.favoritesCount(), 2);
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + rows[5].id.toUtf8() + "';"));
        emit sync->syncProgress("icloud", 0, 0, "idle");
        QTRY_COMPARE_WITH_TIMEOUT(backend.favoritesCount(), 3, kWorkerMs);
        QCOMPARE(model->loadedCount(), 248);
        library = model->snapshot();
        QVERIFY(run("Elena"));
        QCOMPARE(shown(), catalogsRead());
        QVERIFY(fromLibrary());

        // A photo of hers that the sidecar wrote before telling: not in memory, so the catalog is read.
        QVERIFY(leave(248));
        row.id = "new-2";
        row.captureMs -= 60000;
        QVERIFY(execSql(dbPath, syncUpsertSql({row})));
        hers << row.id;
        worker.people({});
        worker.faces("p1", hers);
        QVERIFY(run("Elena"));
        QCOMPARE(shown(), catalogsRead());
        QVERIFY(shown().contains("icloud|new-2"));
        QVERIFY(!fromLibrary());
    }

    // #932: the photos most like one, by the vectors the index has. Each photo's is an angle here, and "like" is close
    // to the angle of this one, so the order is not that of a description (the smallest first), nor by date.
    void similarPhotosAreRankedByLikeness() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 6), 6, 2);
        const auto id = [&](int row) { return rows[row].id; };
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Ben', 1);"
                                "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + id(9).toUtf8() + "';"));
        SearchWorker worker(opts.dataDir);
        const auto at = [](double degrees) { return std::cos(degrees * M_PI / 180); };
        // Row 4 is the photo asked about. The hidden one is the most like it, row 0 is less like it than a description
        // may be to be shown, and rows 10 and 11 aren't indexed.
        const QMap<int, double> angles{{0, 135}, {1, 45}, {2, 0}, {3, 30}, {4, 40}, {5, 62}, {6, 41}, {7, 10}, {8, 54}, {9, 40}};
        QStringList ids;
        QList<double> scores;
        for (auto it = angles.cbegin(); it != angles.cend(); ++it) {
            ids << id(it.key());
            scores << at(*it);
        }
        worker.find(ids, scores);
        worker.people({{"p1", 0}});
        worker.faces("p1", {id(5), id(3), id(1), id(4)});
        chitra::Backend backend(opts, nullptr);
        chitra::PhotoRowModel *model = backend.rowModel();
        QTRY_COMPARE_WITH_TIMEOUT(model->loadedCount(), 11, kWorkerMs);
        const auto shown = [&] {
            QStringList out;
            for (int i = 0; i < model->totalAssets(); ++i)
                out << model->compositeKeyAt(i);
            return out;
        };
        const auto photos = [&](const QList<int> &which) {
            QStringList out;
            for (int row : which)
                out << "icloud|" + id(row);
            return out;
        };
        const auto chips = [&] {
            QStringList out;
            for (const QVariant &chip : backend.search()->chips())
                out << chip.toMap()["kind"].toString() + ':' + chip.toMap()["label"].toString();
            return out.join(", ");
        };

        // Whether it is offered says nothing of the photo, and asks nothing.
        QVERIFY(backend.canFindSimilar("icloud|" + id(4)) && backend.canFindSimilar("icloud|" + id(10)));
        QVERIFY(!backend.canFindSimilar("icloud_shared|" + id(4)) && !backend.canFindSimilar("upload|1") && !backend.canFindSimilar(""));
        QVERIFY(!backend.existingSearch());

        backend.setFocusedIndex(4);
        backend.findSimilar("icloud|" + id(4));
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QCOMPARE(shown(), photos({6, 1, 3, 8, 5, 7, 2, 0})); // without the photo itself
        chitra::SearchController *search = backend.search();
        QCOMPARE(chips(), QString("similar:Similar to this photo"));
        QCOMPARE(search->chips().first().toMap()["photo"].toString(), "icloud|" + id(4));
        QVERIFY(search->isRanked() && !search->isCapped());
        QCOMPARE(search->problem(), QString());
        QCOMPARE(search->unlocated(), 0);
        // As `chitra search --like` has them.
        {
            QString error;
            chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
            chitra::IndexReader index(opts.dataDir);
            chitra::query::IndexSearch like;
            like.withoutId = id(4);
            QVERIFY(catalog.open(&error) && index.open(false) && index.storedVector("icloud", id(4), &like.vector));
            QStringList listed;
            for (const QJsonValue &photo : catalog.search({}, {}, index, like, &error)["assets"].toArray())
                listed << "icloud|" + photo["id"].toString();
            QCOMPARE(listed, shown());
        }

        // Others narrow it, in the same order; the photo's chip is before them.
        search->run("Ben");
        QTRY_COMPARE_WITH_TIMEOUT(shown(), photos({1, 3, 5}), kWorkerMs);
        QCOMPARE(chips(), QString("similar:Similar to this photo, person:Ben"));
        search->run("January 5, 2025");
        QTRY_COMPARE_WITH_TIMEOUT(shown(), photos({3}), kWorkerMs);
        search->removeChip(2, "");
        QTRY_COMPARE_WITH_TIMEOUT(shown(), photos({1, 3, 5}), kWorkerMs);
        search->removeChip(0, ""); // now they are Ben's, by date
        QTRY_COMPARE_WITH_TIMEOUT(shown(), photos({1, 3, 4, 5}), kWorkerMs);
        QCOMPARE(chips(), QString("person:Ben"));

        // Of another photo: another search, not a part of this one. Backspace takes the chip and leaves no words.
        backend.findSimilar("icloud|" + id(2));
        QTRY_COMPARE_WITH_TIMEOUT(shown(), photos({7, 3, 4, 6, 1, 8, 5, 0}), kWorkerMs);
        QCOMPARE(chips(), QString("similar:Similar to this photo"));
        QCOMPARE(search->takeLastChipAsText(), QString());
        QCOMPARE(chips(), QString());
        backend.revertSearch();
        QCOMPARE(chips(), QString("similar:Similar to this photo"));

        // No model for any of it. A description ranks too, and takes the chip's place.
        QCOMPARE(worker.asked(), QStringList());
        QCOMPARE(worker.helpers(), QList<qint64>());
        search->run("Ben dogs");
        QTRY_COMPARE_WITH_TIMEOUT(chips(), QString("person:Ben"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), photos({3, 4, 1, 5}), kWorkerMs);
        QCOMPARE(search->text(), QString("dogs"));
        QCOMPARE(worker.asked().size(), 1);

        // One step of history for each photo, however often its search changed: back at what the second was opened from,
        // and then at the photo the first began with.
        backend.goBack();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), photos({1, 3, 4, 5}), kWorkerMs);
        QCOMPARE(chips(), QString("person:Ben"));
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("all"));
        QCOMPARE(model->compositeKeyAt(backend.focusedIndex()), "icloud|" + id(4));

        // It isn't kept as a recent search, which would outlive the photo.
        QStringList recents;
        for (const QVariant &recent : search->suggestions()->recents())
            recents << recent.toMap()["names"].toStringList().join('+');
        QCOMPARE(recents, QStringList({"Ben+dogs", "Ben"}));
    }

    // From the viewer, and only the best of many.
    void similarPhotosFromTheViewer() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 6), 105, 2);
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
        SearchWorker worker(opts.dataDir);
        QStringList ids;
        QList<double> scores;
        for (const SyncRow &row : rows) {
            scores << std::cos(double(ids.size()) / 210);
            ids << row.id;
        }
        worker.find(ids, scores);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 210, kWorkerMs);
        backend.openViewer(209);
        backend.findSimilar(backend.viewerAsset()["compositeKey"].toString());
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("search"), kWorkerMs);
        QVERIFY(!backend.viewerOpen());
        QCOMPARE(backend.totalCount(), chitra::SearchController::kMaxRanked);
        QVERIFY(backend.search()->isCapped());
        QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + ids[208]);
        QCOMPARE(backend.rowModel()->compositeKeyAt(199), "icloud|" + ids[9]);
        backend.goBack();
        QTRY_VERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerAsset()["compositeKey"].toString(), "icloud|" + ids[209]);
    }

    // What is opened from a photo found by a search is a step of its own: Back is that photo, or where it is in the
    // grid, and then what was before the search. Changing the search is none.
    void openedFromResultsGoesBackToThem() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 6), 4, 3);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath,
                                "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Ben', 1);"));
        SearchWorker worker(opts.dataDir);
        worker.names({});
        worker.nameFace("p1", rows[1].id, QRect(1, 1, 2, 2), QSize(10, 10));
        QStringList ids;
        QList<double> scores;
        for (const SyncRow &row : rows) {
            scores << 1 - ids.size() / 100.0;
            ids << row.id;
        }
        worker.find(ids, scores);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(rows.size()), kWorkerMs);
        const auto chips = [&] {
            QStringList out;
            for (const QVariant &chip : backend.search()->chips())
                out << chip.toMap()["kind"].toString();
            return out;
        };
        const auto shown = [&](const char *kind) {
            return backend.activeView() == "search" && !backend.search()->isRunning() && !backend.viewerOpen() && chips() == QStringList{kind};
        };
        backend.search()->run("2025");
        QTRY_VERIFY_WITH_TIMEOUT(shown("date"), kWorkerMs);
        const QString photo = "icloud|" + ids[1];
        const auto at = [&] { return backend.rowModel()->indexForKey(photo); };
        const std::pair<const char *, std::function<void()>> opened[] = {
            {"similar", [&] { backend.findSimilar(photo); }},
            {"person", [&] { backend.openPerson("p1", "Ben"); }},
        };
        for (const auto &[kind, open] : opened) {
            backend.openViewer(at());
            open();
            QTRY_VERIFY_WITH_TIMEOUT(shown(kind), kWorkerMs);
            backend.search()->rerun(); // the same again
            QTRY_VERIFY_WITH_TIMEOUT(shown(kind), kWorkerMs);
            backend.goBack();
            QTRY_VERIFY(backend.viewerOpen());
            QCOMPARE(backend.viewerAsset()["compositeKey"].toString(), photo);
            QCOMPARE(chips(), QStringList{"date"});
            backend.goBack(); // out of the photo
            QTRY_VERIFY(shown("date") && backend.totalCount() == rows.size() && at() >= 0);

            backend.setFocusedIndex(at());
            open();
            QTRY_VERIFY_WITH_TIMEOUT(shown(kind), kWorkerMs);
            backend.goBack();
            QTRY_VERIFY(shown("date") && backend.totalCount() == rows.size() && at() >= 0);
            QTRY_COMPARE(backend.focusedIndex(), at());
        }
        backend.goBack();
        QTRY_COMPARE(backend.activeView(), QString("all"));
    }

    // The shelf counts for a photo to be like as for a description: as if it weren't there.
    void similarPhotosLeaveTheShelfAlone() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 6), 6, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Ben', 1);"));
        SearchWorker worker(opts.dataDir);
        worker.find({rows[0].id, rows[1].id, rows[2].id});
        worker.people({{"p1", 2}});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 12, kWorkerMs);
        chitra::SearchSuggestions *shelf = backend.search()->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        const QVariantList people = shelf->people();
        const int counts = shelf->countsBegun();
        QCOMPARE(people.size(), 1);
        backend.findSimilar("icloud|" + rows[2].id);
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 2, kWorkerMs);
        QVERIFY(shelf->isReady());
        QCOMPARE(shelf->countsBegun(), counts);
        QCOMPARE(shelf->people(), people);
        // And a pick goes beside it.
        QVERIFY(backend.search()->pickPerson("Ben"));
        QCOMPARE(backend.search()->pickedChips(), 2);
        QTRY_COMPARE_WITH_TIMEOUT(backend.search()->chips().size(), 2, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.search()->isRunning(), kWorkerMs);
        QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + rows[1].id);
        QCOMPARE(backend.totalCount(), 2);
        // A description typed before the pick takes the photo's place at once.
        QVERIFY(backend.search()->pickDates(20250106, 20250106, "dogs"));
        QCOMPARE(backend.search()->pickedChips(), 2);
        QTRY_COMPARE_WITH_TIMEOUT(backend.search()->text(), QString("dogs"), kWorkerMs);
        QCOMPARE(backend.search()->chips().first().toMap()["kind"].toString(), QString("person"));
    }

    void similarPhotosSayWhyThereAreNone() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 1, 6), 2, 2);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const QString key = "icloud|" + rows[1].id;
        {
            chitra::Backend backend(opts, nullptr); // no index: not offered
            QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
            QVERIFY(!backend.canFindSimilar(key));
            backend.findSimilar(key);
            QVERIFY(!backend.existingSearch());
        }
        SearchWorker worker(opts.dataDir);
        worker.find({rows[0].id, rows[2].id});
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 4, kWorkerMs);
        backend.findSimilar(key);
        QTRY_COMPARE_WITH_TIMEOUT(backend.search()->problem(), QString("not-indexed"), kWorkerMs);
        QCOMPARE(backend.activeView(), QString("search"));
        QCOMPARE(backend.totalCount(), 0);
        // Indexed since: the same search finds them.
        worker.find({rows[0].id, rows[1].id, rows[2].id}, {1, 0.8, 0.7});
        backend.search()->rerun();
        QTRY_COMPARE_WITH_TIMEOUT(backend.totalCount(), 2, kWorkerMs);
        QCOMPARE(backend.rowModel()->compositeKeyAt(0), "icloud|" + rows[2].id);
        QCOMPARE(backend.search()->problem(), QString());
        // Not of what was deleted, whatever the index has.
        backend.leaveSearch();
        backend.setView("deleted");
        QTRY_COMPARE_WITH_TIMEOUT(backend.activeView(), QString("deleted"), kWorkerMs);
        QVERIFY(!backend.canFindSimilar(key));
        backend.setView("all");
        QTRY_VERIFY_WITH_TIMEOUT(backend.activeView() == "all" && backend.canFindSimilar(key), kWorkerMs);
        // The index went while the app ran.
        worker.removeIndex();
        backend.findSimilar(key);
        QTRY_COMPARE_WITH_TIMEOUT(backend.search()->problem(), QString("no-index"), kWorkerMs);
        QCOMPARE(worker.asked(), QStringList());
    }
};

CHITRA_TEST_CLASS_IN_PARTS(SearchTests, 2)

#include "chitra_tests_search.moc"
