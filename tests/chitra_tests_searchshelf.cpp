// Core tests: the shelf under the search field (#697), the order of its chips, places typed together and
// stretches of dates. Run with `chitra_tests SearchShelfTests [testFunction...]`.
#include "chitra_test_support.h"
#include "indexjob.h"
#include "searchcontroller.h"
#include "searchsuggestions.h"
#include "townnames.h"
#include "translator.h"

#include <QSemaphore>
#include <QSettings>
#include <QSignalSpy>
#include <QUrl>

namespace {

QString thumb(const QString &id) {
    return "image://chitra/thumb/" + QString::fromUtf8(QUrl::toPercentEncoding("icloud|" + id));
}

// A library of 40 days, one photo each, from 3 January 2026 back to 25 November 2025: row i is i days before.
// Rows 0-4 are in Tokyo, 5-9 in Ottawa, 10-11 in Santiago; Anna is in 0 1 2 5 6, Ben in 1 2 3 10, Cy in 2 20,
// and the dog Rex in 0 1.
struct ShelfLibrary {
    QTemporaryDir dir;
    chitra::Backend::Options opts = backendOptions(dir);
    QVector<SyncRow> rows = syncRows("s", QDate(2026, 1, 3), 40, 1);
    std::unique_ptr<SearchWorker> worker;

    bool make() {
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        if (!QDir().mkpath(opts.dataDir) || !seedICloudCatalog(dbPath, rows))
            return false;
        const auto at = [&](std::initializer_list<int> which, const char *latitude, const char *longitude) {
            QByteArray sql;
            for (const int row : which)
                sql += QByteArray("UPDATE assets SET latitude = ") + latitude + ", longitude = " + longitude + " WHERE asset_id = '"
                    + rows[row].id.toUtf8() + "';";
            return sql;
        };
        if (!execSql(dbPath, at({0, 1, 2, 3, 4}, "35.68", "139.69") + at({5, 6, 7, 8, 9}, "45.42", "-75.7") + at({10, 11}, "-33.45", "-70.67")
                                 + "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Anna', 1), "
                                   "('icloud', 'p2', 'Ben', 1), ('icloud', 'p3', 'Cy', 1), ('icloud', 'p4', 'Rex', 3);"))
            return false;
        worker = std::make_unique<SearchWorker>(opts.dataDir);
        const auto ids = [&](std::initializer_list<int> which) {
            QStringList out;
            for (const int row : which)
                out << rows[row].id;
            return out;
        };
        worker->faces("p1", ids({0, 1, 2, 5, 6}));
        worker->faces("p2", ids({1, 2, 3, 10}));
        worker->faces("p3", ids({2, 20}));
        worker->faces("p4", ids({0, 1}));
        return true;
    }
    // The rows the grid shows, by number.
    QString shown(chitra::Backend &backend) const {
        QStringList found;
        for (int i = 0; i < backend.rowModel()->totalAssets(); ++i) {
            const QString id = backend.rowModel()->compositeKeyAt(i).section('|', 1);
            found << QString::number(std::find_if(rows.cbegin(), rows.cend(), [&](const SyncRow &row) { return row.id == id; }) - rows.cbegin());
        }
        return found.join(' ');
    }
    // How a list reads: "name photos" for each, or the fields given.
    static QString listed(const QVariantList &list, const QStringList &fields) {
        QStringList out;
        for (const QVariant &entry : list) {
            QStringList values;
            for (const QString &field : fields)
                values << entry.toMap().value(field).toString();
            out << values.join(' ');
        }
        return out.join(", ");
    }
};

// The id the shelf has for a place, by its label.
int placeId(chitra::SearchSuggestions *shelf, const QString &label) {
    for (const QVariant &place : shelf->places()) {
        if (place.toMap().value("label").toString() == label)
            return place.toMap().value("id").toInt();
    }
    return -1;
}

// The names of the catalog's places, as SearchController gives them to the shelf.
std::shared_ptr<const chitra::SearchNames> placeNames(const chitra::Backend::Options &opts) {
    chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
    QString error;
    chitra::query::Names found;
    if (catalog.open(&error))
        found = catalog.names(&error);
    auto names = std::make_shared<chitra::SearchNames>();
    for (const chitra::query::Names::Place &place : found.places) {
        names->add(place.names, {chitra::SearchChip::Place, place.label, {}, {place.key}, 0, 0, place.region});
        if (!place.members.isEmpty())
            names->addGroup({place.region, place.names, place.members});
    }
    return names;
}

bool searchEnds(chitra::SearchController *search) {
    return QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs);
}

} // namespace

class SearchShelfTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void init() { QLocale::setDefault(QLocale("en_US")); } // for the labels of months
    void cleanup() { QLocale::setDefault(QLocale::system()); }

    void chipsKeepToGroups() {
        using Chip = chitra::SearchChip;
        QVector<Chip> chips;
        for (const auto &[kind, label] : {std::pair{Chip::Words, "exit"}, {Chip::FileName, "IMG_1"}, {Chip::Camera, "X"}, {Chip::FileName, "IMG_2"}, {Chip::Date, "2025"}, {Chip::Place, "Japan"},
                                          {Chip::Person, "Anna"}, {Chip::Album, "Trip"}, {Chip::Place, "Chile"}, {Chip::Person, "Ben"}}) {
            Chip chip;
            chip.kind = kind;
            chip.label = label;
            chips << chip;
        }
        chitra::groupChips(&chips);
        QStringList labels;
        for (const Chip &chip : chips)
            labels << chip.label;
        QCOMPARE(labels.join(' '), QString("Anna Ben Japan Chile 2025 X Trip IMG_1 IMG_2 exit"));

        // Whatever order they are typed in.
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        search->run("\"exit\" 2025 japan anna");
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"kind", "label"}), QString("person Anna, place Japan, date 2025, words exit"));
        // Backspace takes the last of them as it shows them.
        QCOMPARE(search->takeLastChipAsText(), QString("\"exit\""));
        search->run("chile");
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QString("Anna, Japan, Chile, 2025"));
        search->removeChip(0, {});
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QString("Japan, Chile, 2025"));
        QCOMPARE(library.shown(backend), QString("3 4 10 11")); // in either place, in 2025
    }

    void placesTypedTogetherMeanEither() {
        ShelfLibrary library;
        QVERIFY(library.make());
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('" + library.rows[1].id.toUtf8() + "', '"
                            + library.rows[7].id.toUtf8() + "', '" + library.rows[30].id.toUtf8() + "');"));
        chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        QHash<QString, int> regions;
        for (const auto &place : catalog.names(&error).places)
            regions.insert(place.label, place.region);
        QVERIFY2(regions.contains("Japan") && regions.contains("Canada") && regions.contains("Chile"), qPrintable(regions.keys().join('|')));
        const auto find = [&](const chitra::query::Filters &filters) {
            QStringList found;
            for (const auto &photo : catalog.match(filters, [] { return false; }, &error).photos)
                found << QString::number(std::find_if(library.rows.cbegin(), library.rows.cend(), [&](const SyncRow &row) { return row.id == photo.id; })
                                         - library.rows.cbegin());
            return found.join(' ') + error;
        };
        chitra::query::Filters filters;
        filters.regions = {regions["Japan"], regions["Chile"]};
        QCOMPARE(find(filters), QString("0 1 2 3 4 10 11"));
        filters.regions << regions["Canada"];
        QCOMPARE(find(filters), QString("0 1 2 3 4 5 6 7 8 9 10 11"));
        filters.favorite = true; // the other filters still all hold
        QCOMPARE(find(filters), QString("1 7"));
        filters.regions = {regions["Chile"]};
        QCOMPARE(find(filters), QString());

        // Typed, with a person, who must be there too.
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        backend.search()->run("japan canada");
        QVERIFY(searchEnds(backend.search()));
        QCOMPARE(library.shown(backend), QString("0 1 2 3 4 5 6 7 8 9"));
        backend.leaveSearch();
        backend.search()->run("ben japan chile");
        QVERIFY(searchEnds(backend.search()));
        QCOMPARE(library.shown(backend), QString("1 2 3 10"));
    }

    void datesTypedAsAStretch_data() {
        QTest::addColumn<QString>("typed");
        QTest::addColumn<QString>("expected");
        QTest::addColumn<QString>("locale");
        const auto row = [](const char *name, const QString &typed, const QString &expected, const QString &locale = "en_US") {
            QTest::newRow(name) << typed << expected << locale;
        };
        row("days", "sep 12 2025 to nov 8 2025", "date(20250912-20251108)");
        row("months, one year", QStringLiteral("sep \u2013 nov 2025"), "date(20250901-20251130)");
        row("days, one year", QStringLiteral("sep 12 \u2013 nov 8 2025"), "date(20250912-20251108)");
        row("over new year", QStringLiteral("dec 2025 \u2013 jan 2026"), "date(20251201-20260131)");
        row("december before", QStringLiteral("dec \u2013 jan 2026"), "date(20251201-20260131)");
        row("numbers", "2023-11 to 2025-06", "date(20231101-20250630)");
        row("years", QStringLiteral("2019 \u2013 2021"), "date(20190101-20211231)");
        row("unspaced dash", QStringLiteral("2019\u20132021"), "date(20190101-20211231)");
        row("spaced hyphen", "2019 - 2021", "date(20190101-20211231)");
        row("unspaced hyphen", "2023-2025", "date(20230101-20251231)");
        row("unspaced hyphen, with words", "snow 2023-2025 beach", "date(20230101-20251231) text(snow beach)");
        row("unspaced dash, with words", QStringLiteral("snow 2023\u20132025"), "date(20230101-20251231) text(snow)");
        row("a year and its month", "2023-11", "date(20231101-20231130)");
        row("unspaced hyphen, arabic digits", QStringLiteral("\u0662\u0660\u0662\u0663-\u0662\u0660\u0662\u0665"), "date(20230101-20251231)", "ar_EG");
        row("two dots", "2019..2021 snow", "date(20190101-20211231) text(snow)");
        row("reversed", "nov 2025 to sep 2025", "date(20250901-20251130)");
        row("with a name", "Ben Ode 2019 to 2021 beach", "date(20190101-20211231) person(Ben Ode) text(beach)");
        row("not dates", "back to school", "text(back to school)");
        row("one end", "trip to 2019", "date(20190101-20191231) text(trip to)");
        // The year once, on the first end (#710).
        row("year first", QStringLiteral("2025\u5e749\u6708 \u2013 11\u6708"), "date(20250901-20251130)", "ja_JP");
        row("year first, days", QStringLiteral("2025\u5e749\u670812\u65e5 \u2013 11\u67088\u65e5"), "date(20250912-20251108)", "ja_JP");
        row("year first, january after", QStringLiteral("2025\u5e7412\u6708 \u2013 1\u6708"), "date(20251201-20260131)", "zh_CN");
        row("year first, korean", QStringLiteral("2025\ub144 9\uc6d4 \u2013 11\uc6d4"), "date(20250901-20251130)", "ko_KR");
        row("year on the first end", QStringLiteral("sep 2025 \u2013 nov"), "date(20250901-20251130)");
        row("year before the month", "2025 sep to nov", "date(20250901-20251130)");
        row("russian year", QStringLiteral("2 \u044f\u043d\u0432. 2025 \u0433."), "date(20250102-20250102)", "ru_RU");
        // A leap day takes the year beside the one carried over, as any other day would (#710).
        row("leap day, the year before", QStringLiteral("feb 29 \u2013 jan 2025"), "date(20240229-20250131)");
        row("leap day, the year after", QStringLiteral("dec 2023 \u2013 feb 29"), "date(20231201-20240229)");
        row("german months", QStringLiteral("September \u2013 November 2025"), "date(20250901-20251130)", "de_DE");
        row("english word in german", QStringLiteral("M\u00e4rz to Mai 2020"), "date(20200301-20200531)", "de_DE");
    }
    void datesTypedAsAStretch() {
        QFETCH(QString, typed);
        QFETCH(QString, expected);
        QFETCH(QString, locale);
        QCOMPARE(described(parseSearch(typed, {}, {"Ben Ode"}, QLocale(locale), 2026)), expected);
    }

    // The word between two dates in the app's language, as well as the English one.
    void datesTypedAsAStretchInTheLanguage() {
        QTemporaryDir dir;
        const QString language = dir.filePath("language");
        for (const auto &[code, locale, typed] : {std::tuple{"de", "de_DE", "September bis November 2025"},
                                                  std::tuple{"de", "de_DE", "September to November 2025"},
                                                  std::tuple{"ja", "ja_JP", "2025\u5e749\u6708\u304b\u30892025\u5e7411\u6708"}}) {
            QVERIFY(write(language, QByteArray(code) + "\n"));
            Translator translator(language);
            QCoreApplication::installTranslator(&translator);
            const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });
            QCOMPARE(described(parseSearch(QString::fromUtf8(typed), {}, {}, QLocale(locale), 2026)), QString("date(20250901-20251130)"));
        }
        // Two whole dates and the word between them, in as many words as the language takes for them.
        QVERIFY(write(language, "es\n"));
        Translator spanish(language);
        QCoreApplication::installTranslator(&spanish);
        const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&spanish); });
        QCOMPARE(described(parseSearch("12 de septiembre de 2025 a 8 de noviembre de 2025", {}, {}, QLocale("es_ES"), 2026)),
                 QString("date(20250912-20251108)"));
        // The year only at the end, in front of it as these languages write it (#710).
        for (const auto &[locale, typed] : {std::pair{"ja_JP", "9\u670812\u65e5 \u2013 2025\u5e7411\u67088\u65e5"},
                                            std::pair{"zh_CN", "9\u670812\u65e5\u20142025\u5e7411\u67088\u65e5"},
                                            std::pair{"ko_KR", "9\uc6d4 12\uc77c \u2013 2025\ub144 11\uc6d4 8\uc77c"},
                                            std::pair{"ja_JP", "12\u6708 \u2013 2026\u5e741\u6708"}}) {
            const QString expected = QString(locale) == "ja_JP" && QString::fromUtf8(typed).startsWith("12") ? "date(20251201-20260131)" : "date(20250912-20251108)";
            QCOMPARE(described(parseSearch(QString::fromUtf8(typed), {}, {}, QLocale(locale), 2026)) + " | " + QString::fromUtf8(typed),
                     expected + " | " + QString::fromUtf8(typed));
        }
    }

    // "yesterday" and the like are the days they mean today, in the app's language and in English (#917).
    void relativeDatesAreDays() {
        QTemporaryDir dir;
        const QString language = dir.filePath("language");
        const auto inLanguage = [&](const QString &code, const auto &check) {
            QVERIFY(write(language, code.toUtf8() + "\n"));
            Translator translator(language);
            QCoreApplication::installTranslator(&translator);
            const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });
            check();
        };
        const auto read = [](const QString &typed, const QString &locale, const QDate &today, const QStringList &people = {}) {
            chitra::SearchNames names;
            for (const QString &person : people)
                names.addPerson(person);
            return described(chitra::readSearch(typed, {}, names, QLocale(locale), today).query);
        };
        // A Friday, so that every one of them crosses into the year before.
        const QDate today(2027, 1, 1);
        const QStringList keys{"today", "yesterday", "this week", "last week", "this month", "last month", "this year", "last year"};
        const QStringList mondayFirst{"20270101-20270101", "20261231-20261231", "20261228-20270103", "20261221-20261227",
                                      "20270101-20270131", "20261201-20261231", "20270101-20271231", "20260101-20261231"};
        inLanguage("en", [&] {
            for (qsizetype i = 0; i < keys.size(); ++i)
                QCOMPARE(read(keys[i], "en_GB", today), "date(" + mondayFirst[i] + ")");
            // The week begins on Sunday here, also on a Sunday.
            QCOMPARE(read("this week", "en_US", today), QString("date(20261227-20270102)"));
            QCOMPARE(read("last week", "en_US", QDate(2026, 12, 27)), QString("date(20261220-20261226)"));
            QCOMPARE(read("this week", "en_GB", QDate(2026, 12, 27)), QString("date(20261221-20261227)"));
            QCOMPARE(read("last month", "en_US", QDate(2028, 3, 31)), QString("date(20280201-20280229)"));
            QCOMPARE(read("Ben on the beach Last Week", "en_GB", today, {"Ben Ode"}),
                     QString("date(20261221-20261227) person(Ben Ode) text(on the beach)"));
            QCOMPARE(read("the last weekend", "en_GB", today), QString("text(the last weekend)"));
            QCOMPARE(read("\"last week\"", "en_GB", today), QString("words(last week)"));
        });
        // As each language has them, every way it lists; and in English there too.
        for (const QString &file : QDir(":/i18n").entryList({"*.json"}, QDir::Files)) {
            const QString code = file.chopped(5);
            const QJsonObject catalog = QJsonDocument::fromJson(fixtures::readFile(":/i18n/" + file)).object();
            inLanguage(code, [&] {
                for (qsizetype i = 0; i < keys.size(); ++i) {
                    const QStringList ways = catalog.value(keys[i]).toString().split(',') << keys[i];
                    for (const QString &way : ways) {
                        const QString found = read(way.trimmed(), "en_GB", today);
                        QVERIFY2(found == "date(" + mondayFirst[i] + ")", qPrintable(code + ": " + way + " is " + found));
                    }
                }
            });
        }
        inLanguage("fr", [&] { QCOMPARE(read("l'annee derniere", "fr_FR", today), QString("date(20260101-20261231)")); });
        // Without spaces around it.
        inLanguage("ja", [&] {
            QCOMPARE(read(QStringLiteral("\u5148\u9031\u306e\u732b"), "ja_JP", today), QStringLiteral("date(20261220-20261226) text(\u306e\u732b)"));
            // A file's name stays whole, whatever it has in it: "yesterday.jpg", "Hanako.jpg".
            for (const QString &file : {QStringLiteral("\u6628\u65e5.jpg"), QStringLiteral("\u82b1\u5b50.jpg")}) {
                chitra::SearchNames names;
                names.addPerson(QStringLiteral("\u82b1\u5b50"));
                const auto query = chitra::readSearch(file, {}, names, QLocale("ja_JP"), today).query;
                QCOMPARE(query.chips.size(), 1);
                QCOMPARE(query.chips.first().kind, chitra::SearchChip::FileName);
                QCOMPARE(query.chips.first().names, QStringList{file});
                QVERIFY(query.text.isEmpty());
            }
        });
        // The longest wins: "last week" over somebody called as its last two characters.
        inLanguage("zh-CN", [&] {
            QCOMPARE(read(QStringLiteral("\u4e0a\u4e2a\u661f\u671f"), "zh_CN", today, {QStringLiteral("\u661f\u671f")}),
                     described(chitra::readSearch("last week", {}, {}, QLocale("zh_CN"), today).query));
        });
    }

    // What a date chip says, typed as it shows it, searches for the same days, in every language Chitra speaks:
    // Backspace turns it back into words, and someone may type what they saw (#710).
    void dateChipsReadBackInEveryLanguage_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("first");
        QTest::addColumn<int>("last");
        for (const QString &file : QDir(":/i18n").entryList({"*.json"})) {
            const QString code = file.chopped(5);
            for (const auto &[name, first, last] : {std::tuple{"months", 20250901, 20251130}, std::tuple{"days", 20250912, 20251108},
                                                    std::tuple{"new year", 20241230, 20250102}, std::tuple{"months, new year", 20251201, 20260131}})
                QTest::newRow(qPrintable(code + ", " + name)) << code << first << last;
        }
    }
    void dateChipsReadBackInEveryLanguage() {
        QFETCH(QString, language);
        QFETCH(int, first);
        QFETCH(int, last);
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("language"), language.toUtf8() + "\n"));
        Translator translator(dir.filePath("language"));
        QCoreApplication::installTranslator(&translator);
        const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });
        const QLocale locale = Translator::formatLocale(language);
        const QString label = chitra::dateChip(first, last, locale).label;
        QCOMPARE(described(parseSearch(label, {}, {}, locale, 2026)) + " | " + label, QStringLiteral("date(%1-%2) | %3").arg(first).arg(last).arg(label));
    }

    void dateChipsSayWhatTheyCover() {
        const QLocale en("en_US");
        const auto chip = [&](int first, int last) {
            const chitra::SearchChip date = chitra::dateChip(first, last, en);
            return date.label + " | " + date.typed;
        };
        QCOMPARE(chip(20190101, 20211231), QStringLiteral("2019 \u2013 2021 | 2019 \u2013 2021"));
        // A stretch has the months' short names, and its year once where both ends share it.
        QCOMPARE(chip(20251201, 20260131), QStringLiteral("Dec 2025 \u2013 Jan 2026 | 2025-12 \u2013 2026-01"));
        QCOMPARE(chip(20250901, 20251130), QStringLiteral("Sep \u2013 Nov 2025 | 2025-09 \u2013 2025-11"));
        QCOMPARE(chip(20251101, 20251130), QStringLiteral("November 2025 | 2025-11"));
        QCOMPARE(chip(20250101, 20251231), QStringLiteral("2025 | 2025"));
        QCOMPARE(chip(20251108, 20250912), chip(20250912, 20251108)); // either way round
        QCOMPARE(chip(20250912, 20251108), QStringLiteral("Sep 12 \u2013 Nov 8, 2025 | 2025-09-12 \u2013 2025-11-08"));
        QCOMPARE(chip(20241230, 20250102), QStringLiteral("Dec 30, 2024 \u2013 Jan 2, 2025 | 2024-12-30 \u2013 2025-01-02"));
        // In every language Chitra speaks: the short names, each year once, nothing of the format left over.
        QDir catalogs(":/i18n");
        for (const QString &file : catalogs.entryList({"*.json"})) {
            const QLocale locale = Translator::formatLocale(file.chopped(5));
            for (const auto &[first, last] : {std::pair{20250912, 20251108}, std::pair{20250901, 20251130}, std::pair{20241230, 20250102}}) {
                const QString label = chitra::dateChip(first, last, locale).label;
                const QString year = locale.toString(QDate(2025, 1, 1), "yyyy");
                QVERIFY2(label.count(year) == 1 && !label.contains('\'') && !label.contains("MMM") && !label.contains("dd"),
                         qPrintable(file + ": " + label));
                QVERIFY2(!label.contains(locale.monthName(9, QLocale::LongFormat)) || locale.monthName(9, QLocale::LongFormat) == locale.monthName(9, QLocale::ShortFormat),
                         qPrintable(file + ": " + label));
            }
        }
        QCOMPARE(chitra::dateChip(20250912, 20251108, QLocale("ja_JP")).label, QStringLiteral("2025\u5e749\u670812\u65e5 \u2013 11\u67088\u65e5"));
        QCOMPARE(chitra::dateChip(20250912, 20251108, QLocale("de_DE")).label, QStringLiteral("12. Sept. \u2013 8. Nov. 2025"));
        // What it says it covers reads back as the same days.
        for (const auto &[first, last] : {std::pair{20190101, 20211231}, std::pair{20251201, 20260131}, std::pair{20250912, 20251108}}) {
            const QString typed = chitra::dateChip(first, last, en).typed;
            QCOMPARE(described(parseSearch(typed, {}, {}, en, 2026)), QStringLiteral("date(%1-%2)").arg(first).arg(last));
        }
    }

    // Dates the picker offers outside the years a number typed is read as (a camera's clock in 9999, a scan dated
    // 1850) turn back into words that read as the same days: months and days as ISO 8601 writes them, of any year.
    // A number alone is still a year only among the years photos have (#710).
    void datesOfAnyYearReadBack() {
        const QLocale en("en_US");
        const auto chip = [&](int first, int last) {
            const chitra::SearchChip date = chitra::dateChip(first, last, en);
            return date.label + " | " + date.typed + " | " + described(parseSearch(date.typed, {}, {}, en, 2026));
        };
        QCOMPARE(chip(99990101, 99991231), QStringLiteral("9999 | 9999-01 \u2013 9999-12 | date(99990101-99991231)"));
        QCOMPARE(chip(99991201, 99991231), QStringLiteral("December 9999 | 9999-12 | date(99991201-99991231)"));
        QCOMPARE(chip(99991231, 99991231), QStringLiteral("Friday, December 31, 9999 | 9999-12-31 | date(99991231-99991231)"));
        QCOMPARE(chip(18500101, 18501231), QStringLiteral("1850 | 1850-01 \u2013 1850-12 | date(18500101-18501231)"));
        QCOMPARE(chip(19700101, 99991231), QStringLiteral("1970 \u2013 9999 | 1970-01 \u2013 9999-12 | date(19700101-99991231)"));
        QCOMPARE(chip(99981101, 99990131), QStringLiteral("Nov 9998 \u2013 Jan 9999 | 9998-11 \u2013 9999-01 | date(99981101-99990131)"));
        QCOMPARE(chip(20250101, 20251231), QStringLiteral("2025 | 2025 | date(20250101-20251231)")); // as before
        for (const char *typed : {"9999 sunset", "1850 cards", "0001-01 trip"})
            QCOMPARE(described(parseSearch(typed, {}, {}, en, 2026)).startsWith("text("), strcmp(typed, "0001-01 trip") != 0);
    }

    // The shelf: who and where, and when, among the photos of the chips, each with a photo of theirs.
    void shelfOffersWhatNarrowsTheSearch() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        QVERIFY(!shelf->isReady());
        QCOMPARE(shelf->countsBegun(), 0); // nothing is counted while the shelf isn't open
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        const auto &rows = library.rows;

        // Everyone named, by their photos; never the dog.
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos", "together"}), QString("Anna 5 false, Ben 4 false, Cy 2 false"));
        // A state with all of its country's photos says no more than the country.
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));
        QCOMPARE(shelf->places().value(0).toMap().value("cover").toString(), thumb(rows[5].id));
        QCOMPARE(shelf->places().value(1).toMap().value("cover").toString(), thumb(rows[0].id));
        QCOMPARE(shelf->places().value(2).toMap().value("cover").toString(), thumb(rows[10].id));
        QCOMPARE(ShelfLibrary::listed(shelf->years(), {"year", "firstDay", "lastDay", "photos"}),
                 QString("2026 20260101 20261231 3, 2025 20250101 20251231 37"));
        QCOMPARE(shelf->years().value(0).toMap().value("cover").toString(), thumb(rows[0].id));
        QCOMPARE(shelf->years().value(1).toMap().value("cover").toString(), thumb(rows[3].id));
        QCOMPARE(ShelfLibrary::listed(shelf->months(), {"firstDay", "lastDay", "label", "photos"}),
                 QString("20251101 20251130 Nov 2025 6, 20251201 20251231 Dec 31, 20260101 20260131 Jan 2026 3"));
        QCOMPARE(ShelfLibrary::listed(shelf->months(), {"cover"}), QStringList({thumb(rows[34].id), thumb(rows[3].id), thumb(rows[0].id)}).join(", "));
        QCOMPARE(ShelfLibrary::listed(shelf->bars(), {"firstDay", "photos"}), QString("20251101 6, 20251201 31, 20260101 3"));
        shelf->loadDays(20251229, 20260102);
        QCOMPARE(ShelfLibrary::listed(shelf->days(), {"firstDay", "label", "photos"}),
                 QString("20251229 29 1, 20251230 30 1, 20251231 31 1, 20260101 1 1, 20260102 2 1"));
        // Read out, and under the picture: the year where one begins.
        QCOMPARE(ShelfLibrary::listed(shelf->days(), {"name"}), QString("Dec 29, 2025, Dec 30, Dec 31, Jan 1, 2026, Jan 2"));
        QCOMPARE(shelf->days().value(0).toMap().value("cover").toString(), thumb(rows[5].id));

        // After Anna: who is in photos with her, and where they are.
        QSignalSpy readiness(shelf, &chitra::SearchSuggestions::readyChanged);
        QVERIFY(search->pickPerson("Anna"));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("0 1 2 5 6"));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QVERIFY(readiness.size() >= 2); // not ready while counting, with the lists of before
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos", "together"}), QString("Ben 2 true, Cy 1 true"));
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 2, Japan 3")); // in their places
        QCOMPARE(ShelfLibrary::listed(shelf->years(), {"year", "photos"}), QString("2026 3, 2025 2"));
        // Her months for the picker; under them, the timeline of the whole library still (#710).
        QCOMPARE(ShelfLibrary::listed(shelf->months(), {"firstDay", "photos"}), QString("20251201 2, 20260101 3"));
        QCOMPARE(ShelfLibrary::listed(shelf->bars(), {"firstDay", "photos"}), QString("20251101 6, 20251201 31, 20260101 3"));
        QVERIFY(!search->pickPerson("Anna")); // there already

        // Both of them: only photos with both. A place, and the shelf offers no other.
        QVERIFY(search->pickPerson("Ben"));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("1 2"));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Cy 1"));
        search->removeChip(1, {});
        QVERIFY(searchEnds(search));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        const int japan = placeId(shelf, "Japan");
        QVERIFY(search->pickPlace(japan));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("0 1 2"));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(shelf->places(), QVariantList());
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"kind", "label"}), QString("person Anna, place Japan"));

        // Dates over New Year, in place of those there are; the picker still offers every month.
        backend.leaveSearch();
        QVERIFY(search->pickDates(20251201, 20260131));
        QVERIFY(searchEnds(search));
        QStringList stretch;
        for (int row = 0; row <= 33; ++row)
            stretch << QString::number(row);
        QCOMPARE(library.shown(backend), stretch.join(' '));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QStringLiteral("Dec 2025 \u2013 Jan 2026"));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"firstDay", "lastDay"}), QString("20251201 20260131")); // for the picker
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(shelf->years(), QVariantList());
        QCOMPARE(ShelfLibrary::listed(shelf->months(), {"firstDay", "photos"}), QString("20251101 6, 20251201 31, 20260101 3"));
        QVERIFY(search->pickDates(20251130, 20251130));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("34"));
        QCOMPARE(search->chips().size(), 1);
    }

    // A search that found photos can be picked again, from a list that outlives the app.
    // Opened in People, or typed in another case: the tiles would say the same.
    void searchesThatReadTheSameAreOne() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::SearchSuggestions shelf({library.opts.dataDir, library.opts.cacheDir, false});
        QSignalSpy loaded(&shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        using Chip = chitra::SearchChip;
        for (const chitra::SearchQuery &query : {chitra::SearchQuery{{Chip{Chip::Person, "Anna", "anna", {"Anna"}}}, {}},
                                                 chitra::SearchQuery{{}, "Beach"}, chitra::SearchQuery{{}, "beach"},
                                                 chitra::SearchQuery{{Chip{Chip::Person, "Anna", "Anna", {"p-anna"}}}, {}}}) {
            shelf.remember(query, {});
            shelf.endSearch();
        }
        QCOMPARE(shelf.recents().size(), 2);
        QCOMPARE(shelf.recent(0)->query.chips.value(0).names, QStringList{"p-anna"}); // the newest
        QCOMPARE(shelf.recent(1)->query.text, QString("beach"));
        // Searched for again while the shelf is open, and then forgotten there: it doesn't come back.
        shelf.setActive(true);
        shelf.remember({{}, "Beach"}, {});
        QCOMPARE(shelf.recent(1)->query.text, QString("beach"));
        shelf.forgetRecent(1);
        shelf.setActive(false);
        shelf.remember({{}, "sunset"}, {});
        QCOMPARE(ShelfLibrary::listed(shelf.recents(), {"chips"}), QString("0, 1"));
    }

    // Saved before that was so, they become one when they are read.
    void savedSearchesThatReadTheSameBecomeOne() {
        QTemporaryDir dir;
        const auto anna = [](const char *id, const char *cover) {
            return QStringLiteral("{\"text\":\"\",\"cover\":\"%1\",\"chips\":[{\"kind\":0,\"label\":\"Anna\",\"names\":[\"%2\"]}]}").arg(cover, id);
        };
        {
            QSettings settings(dir.filePath("settings.ini"), QSettings::IniFormat);
            settings.setValue("search/recents", "[" + anna("p-anna", "icloud|new") + ",{\"text\":\"beach\",\"cover\":\"\",\"chips\":[]}," + anna("Anna", "icloud|old") + "]");
        }
        chitra::SearchSuggestions shelf({dir.path(), dir.path(), false});
        QSignalSpy loaded(&shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        QCOMPARE(shelf.recents().size(), 2);
        QCOMPARE(shelf.recent(0)->query.chips.value(0).names, QStringList{"p-anna"}); // the newer one, in its place
        QCOMPARE(shelf.recent(1)->query.text, QString("beach"));
    }

    void recentSearchesAreKept() {
        ShelfLibrary library;
        QVERIFY(library.make());
        QString before;
        {
            chitra::Backend backend(library.opts, nullptr);
            QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
            chitra::SearchController *search = backend.search();
            chitra::SearchSuggestions *shelf = search->suggestions();
            QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
            QVERIFY(loaded.wait(kWorkerMs));
            for (const char *typed : {"anna", "japan", "anna japan", "ben 2025", "anna japan"}) {
                backend.leaveSearch();
                search->run(typed);
                QVERIFY(searchEnds(search));
            }
            const QLocale locale;
            QCOMPARE(ShelfLibrary::listed(shelf->recents(), {"label", "chips"}),
                     locale.createSeparatedList({"Anna", "Japan"}) + " 2, " + locale.createSeparatedList({"Ben", "2025"}) + " 2, Japan 1, Anna 1");
            // A photo it found.
            QCOMPARE(shelf->recents().value(0).toMap().value("cover").toString(), thumb(library.rows[0].id));
            QCOMPARE(shelf->recents().value(1).toMap().value("cover").toString(), thumb(library.rows[3].id));
            // Picked again: what it was, whatever there was before.
            backend.leaveSearch();
            search->run("cy");
            QVERIFY(searchEnds(search));
            QVERIFY(search->pickRecent(2)); // Cy is first now
            QVERIFY(searchEnds(search));
            QCOMPARE(library.shown(backend), QString("3 10"));
            QCOMPARE(ShelfLibrary::listed(shelf->recents(), {"chips"}), QString("2, 1, 2, 1, 1"));
            QCOMPARE(shelf->recents().value(0).toMap().value("label").toString(), locale.createSeparatedList({"Ben", "2025"}));
            QVERIFY(!search->pickRecent(5));
            for (int i = 4; i > 0; --i)
                shelf->forgetRecent(i);
            before = ShelfLibrary::listed(shelf->recents(), {"label"});
            QCOMPARE(before, locale.createSeparatedList({"Ben", "2025"}));
        }
        // At most 12, newest first, and as they were after a restart. Each of these is a search of its own.
        QVariantList kept;
        {
            chitra::SearchSuggestions shelf({library.opts.dataDir, library.opts.cacheDir, false});
            QSignalSpy loaded(&shelf, &chitra::SearchSuggestions::recentsChanged);
            using Chip = chitra::SearchChip;
            const Chip anna{Chip::Person, "Anna", "anna", {"Anna"}};
            for (int year = 2007; year < 2020; ++year) {
                shelf.remember({{anna, chitra::dateChip(year * 10000 + 101, year * 10000 + 1231, QLocale())}, {}}, {});
                shelf.endSearch();
            }
            shelf.remember({{anna}, {}}, {}); // one chip
            shelf.endSearch();
            shelf.remember({{}, "beach"}, {}); // a description alone
            shelf.endSearch();
            shelf.remember({{}, {}}, {}); // nothing at all
            shelf.endSearch();
            // "No location" is no place of the map, and comes back as it was (#664).
            shelf.remember({{anna, Chip{Chip::Place, "No location", {}, {}, 0, 0, Chip::kNoLocation}, Chip{Chip::FileName, "IMG_1", "IMG_1", {"IMG_1"}}}, "dogs"}, {});
            QVERIFY(loaded.wait(kWorkerMs));
            QCOMPARE(shelf.recents().size(), chitra::SearchSuggestions::kMaxRecents);
            QCOMPARE(shelf.recents().value(0).toMap().value("label").toString(), QLocale().createSeparatedList({"Anna", "No location", "IMG_1", "dogs"}));
            QCOMPARE(ShelfLibrary::listed(shelf.recents().mid(1, 2), {"label", "chips"}), QString("beach 0, Anna 1"));
            QCOMPARE(shelf.recents().value(3).toMap().value("label").toString(), QLocale().createSeparatedList({"Anna", "2019"}));
            QCOMPARE(shelf.recents().last().toMap().value("label").toString(), QLocale().createSeparatedList({"Anna", "2011"}));
            QVERIFY(!ShelfLibrary::listed(shelf.recents(), {"label"}).contains(before)); // the oldest went
            kept = shelf.recents();
        } // saved by now
        chitra::SearchSuggestions again({library.opts.dataDir, library.opts.cacheDir, false});
        QTRY_COMPARE_WITH_TIMEOUT(again.recents(), kept, kWorkerMs);
        QCOMPARE(again.recent(0)->query.chips.last().kind, chitra::SearchChip::FileName); // #929
    }

    // What only narrows the search before takes its place, until the field is empty again.
    void aNarrowingSearchTakesThePlaceOfTheOneBefore_data() {
        QTest::addColumn<QString>("searches"); // "|": the field was emptied
        QTest::addColumn<QString>("listed");
        QTest::newRow("one more person") << "Anna;Anna Ben" << "Anna Ben";
        QTest::newRow("a place beside someone") << "Anna;Anna @Japan" << "Anna @Japan";
        QTest::newRow("someone beside a place") << "@Japan;Anna @Japan" << "Anna @Japan";
        QTest::newRow("another place, which widens it") << "@Japan;@Japan @Canada" << "@Japan @Canada; @Japan";
        QTest::newRow("another file name, which widens it") << "Img_1;Img_1 Img_2" << "Img_1 Img_2; Img_1";
        QTest::newRow("a place beside a file name") << "Img_1;Img_1 @Japan" << "Img_1 @Japan";
        QTest::newRow("another year") << "Anna 2019;Anna 2020" << "Anna 2020; Anna 2019";
        QTest::newRow("a longer description") << "beach;beach shells" << "beach shells";
        QTest::newRow("another description") << "beach;sunset" << "sunset; beach";
        QTest::newRow("a chip beside it") << "beach;Anna beach" << "Anna beach";
        QTest::newRow("a description beside the chip") << "Anna;Anna beach" << "Anna beach";
        QTest::newRow("the description dropped") << "Anna beach;Anna" << "Anna; Anna beach";
        QTest::newRow("a chip taken back") << "Anna Ben;Anna" << "Anna; Anna Ben";
        QTest::newRow("an emptied field") << "Anna|Anna Ben" << "Anna Ben; Anna";
        QTest::newRow("searched again, then narrowed") << "beach|sunset|beach;beach shells" << "beach shells; sunset";
        QTest::newRow("each once") << "Anna|beach|Anna" << "Anna; beach";
    }
    void aNarrowingSearchTakesThePlaceOfTheOneBefore() {
        QFETCH(QString, searches);
        QFETCH(QString, listed);
        // Capitalized words, places with an @ and years are chips, the rest is the description.
        const auto query = [](const QString &typed) {
            chitra::SearchQuery out;
            QStringList text;
            for (const QString &word : typed.split(' ')) {
                if (word.startsWith('@'))
                    out.chips << chitra::SearchChip{chitra::SearchChip::Place, word, word, {word}};
                else if (word.contains('_'))
                    out.chips << chitra::SearchChip{chitra::SearchChip::FileName, word, word, {word}};
                else if (word.at(0).isUpper())
                    out.chips << chitra::SearchChip{chitra::SearchChip::Person, word, word, {word}};
                else if (word.at(0).isDigit())
                    out.chips << chitra::dateChip(word.toInt() * 10000 + 101, word.toInt() * 10000 + 1231, QLocale());
                else
                    text << word;
            }
            out.text = text.join(' ');
            return out;
        };
        const auto shown = [](const chitra::SearchSuggestions &shelf) {
            QStringList out;
            for (int i = 0; const auto *recent = shelf.recent(i); ++i) {
                QStringList words;
                for (const chitra::SearchChip &chip : recent->query.chips)
                    words << (chip.kind == chitra::SearchChip::Date ? QString::number(chip.firstDay / 10000) : chip.label);
                if (!recent->query.text.isEmpty())
                    words << recent->query.text;
                out << words.join(' ');
            }
            return out.join("; ");
        };
        // Both before the saved searches are read and after.
        for (const bool loadedFirst : {true, false}) {
            QTemporaryDir dir;
            chitra::SearchSuggestions shelf({dir.path(), dir.path(), false});
            QSignalSpy loaded(&shelf, &chitra::SearchSuggestions::recentsChanged);
            if (loadedFirst)
                QVERIFY(loaded.wait(kWorkerMs));
            for (const QString &session : searches.split('|')) {
                for (const QString &typed : session.split(';'))
                    shelf.remember(query(typed), {});
                shelf.endSearch();
            }
            if (!loadedFirst)
                QVERIFY(loaded.wait(kWorkerMs));
            QCOMPARE(shown(shelf), listed);
        }
    }

    // The same through the field: an emptied field ends a search, a description alone doesn't, and only what found
    // photos is kept.
    void everySearchThatFoundPhotosIsRecent() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        const auto labels = [&] { return ShelfLibrary::listed(shelf->recents(), {"label"}); };
        const auto find = [&](const QString &typed) {
            search->run(typed);
            QVERIFY(searchEnds(search));
        };
        library.worker->find({library.rows[1].id});
        find("beach");
        find("beach shells");
        QCOMPARE(labels(), QString("beach shells"));
        find("sunset");
        QCOMPARE(labels(), QString("sunset, beach shells"));
        library.worker->find({});
        find("nothing");
        QCOMPARE(backend.totalCount(), 0);
        library.worker->fail("index_missing", 11);
        find("broken");
        QCOMPARE(labels(), QString("sunset, beach shells"));
        backend.leaveSearch();

        QVERIFY(search->pickPerson("Anna"));
        QVERIFY(searchEnds(search));
        QCOMPARE(labels(), QString("Anna, sunset, beach shells"));
        QVERIFY(search->pickPerson("Ben"));
        QVERIFY(searchEnds(search));
        QCOMPARE(labels(), QString("Anna and Ben, sunset, beach shells"));
        QVERIFY(search->pickDates(20251201, 20251231)); // finds nothing: the last that found photos stays
        QVERIFY(searchEnds(search));
        QCOMPARE(backend.totalCount(), 0);
        QCOMPARE(labels(), QString("Anna and Ben, sunset, beach shells"));
        search->removeChip(2, {});
        QVERIFY(searchEnds(search));
        search->removeChip(1, {}); // wider: a search of its own, and the narrow one stays
        QVERIFY(searchEnds(search));
        QCOMPARE(labels(), QString("Anna, Anna and Ben, sunset, beach shells"));
        // A filter for the view, of one chip.
        backend.leaveSearch();
        find("2026");
        QTRY_COMPARE_WITH_TIMEOUT(labels(), QString("2026, Anna, Anna and Ben, sunset, beach shells"), kWorkerMs);
    }

    // While the shelf is open its recent searches stay where they are, without the one shown; what is picked or
    // removed is what was listed there. They are saved at once all the same.
    void anOpenShelfKeepsItsRecentSearchesInPlace() {
        QTemporaryDir dir;
        chitra::SearchSuggestions shelf({dir.path(), dir.path(), false});
        QSignalSpy changed(&shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(changed.wait(kWorkerMs));
        const auto remember = [&](const char *text) {
            shelf.remember({{}, text}, {});
            shelf.endSearch();
        };
        const auto labels = [](const chitra::SearchSuggestions &of) { return ShelfLibrary::listed(of.recents(), {"label", "index"}); };
        remember("a");
        remember("b");
        remember("c");
        shelf.setText("b");
        shelf.setActive(true);
        QCOMPARE(labels(shelf), QString("c 0, a 1"));
        changed.clear();
        shelf.setText("a");
        remember("a"); // picked: it moves, but not yet on screen
        remember("d");
        QCOMPARE(labels(shelf), QString("c 0, a 1"));
        QCOMPARE(changed.size(), 0);
        QCOMPARE(shelf.recent(1)->query.text, QString("a"));
        const QString ini = QDir(dir.path()).filePath("settings.ini");
        QTRY_VERIFY_WITH_TIMEOUT(QSettings(ini, QSettings::IniFormat).value("search/recents").toString().contains(R"("text":"d")"), kWorkerMs);
        shelf.forgetRecent(1); // "a", though it is elsewhere in the list by now
        QCOMPARE(labels(shelf), QString("c 0"));
        shelf.setActive(false);
        QCOMPARE(labels(shelf), QString("c 0")); // still on screen for a moment
        shelf.setText({});
        shelf.setActive(true);
        QCOMPARE(labels(shelf), QString("d 0, c 1, b 2"));
    }

    // A recent search says how its chips combine, as the bar does: people and, places or.
    void recentSearchesSayHowChipsCombine() {
        QTemporaryDir dir;
        chitra::SearchSuggestions shelf({dir.path(), dir.path(), false});
        QSignalSpy loaded(&shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        using Chip = chitra::SearchChip;
        const Chip anna{Chip::Person, "Anna", "anna", {"Anna"}}, ben{Chip::Person, "Ben", "ben", {"Ben"}};
        const Chip japan{Chip::Place, "Japan", "japan", {}, 0, 0, 1}, chile{Chip::Place, "Chile", "chile", {}, 0, 0, 2},
            peru{Chip::Place, "Peru", "peru", {}, 0, 0, 3};
        const Chip exit{Chip::Words, "exit", "\"exit\"", {}};
        shelf.remember({{anna, ben, japan, chile, peru, chitra::dateChip(20250101, 20251231, QLocale()), exit}, "snow"}, {});
        QCOMPARE(shelf.recents().value(0).toMap().value("label").toString(),
                 QStringLiteral("Anna and Ben, Japan or Chile or Peru, 2025, \u201cexit\u201d, and snow"));
        shelf.endSearch();
        shelf.remember({{japan, chile}, {}}, {});
        QCOMPARE(shelf.recents().value(0).toMap().value("label").toString(), QString("Japan or Chile"));
    }

    // Removing the library leaves nothing of it in the shelf: no recent search, here or in settings.ini, after a
    // restart neither, and no list counted for it.
    void removingTheLibraryForgetsTheShelf() {
        ShelfLibrary library;
        QVERIFY(library.make());
        library.opts.syncExecutable = fakeSidecar(library.dir.path(), R"PY(
def sign_out(msg):
    emit('library_cleared')
    auth('needs_login', apple_id='')
serve(auth_resume=lambda msg: auth(apple_id=''), sign_out=sign_out)
)PY");
        QVERIFY(!library.opts.syncExecutable.isEmpty());
        library.opts.autoStartICloud = true;
        const QString ini = QDir(library.opts.dataDir).filePath("settings.ini");
        {
            chitra::Backend backend(library.opts, nullptr);
            QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
            chitra::SearchController *search = backend.search();
            chitra::SearchSuggestions *shelf = search->suggestions();
            QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
            QVERIFY(loaded.wait(kWorkerMs));
            search->run("anna japan");
            QVERIFY(searchEnds(search));
            QCOMPARE(shelf->recents().size(), 1);
            QTRY_VERIFY_WITH_TIMEOUT(QSettings(ini, QSettings::IniFormat).contains("search/recents"), kWorkerMs);
            backend.leaveSearch();
            shelf->setActive(true);
            QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->people().isEmpty() && !shelf->years().isEmpty(), kWorkerMs);
            shelf->setActive(false);

            QSignalSpy forgotten(shelf, &chitra::SearchSuggestions::forgotten);
            backend.signOut(true);
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("needs_login"), kWorkerMs);
            QCOMPARE(forgotten.size(), 1);
            QCOMPARE(shelf->recents(), QVariantList());
            QCOMPARE(shelf->people(), QVariantList()); // nor their faces, until counted again
            QCOMPARE(shelf->years(), QVariantList());
            QVERIFY(!shelf->isReady());
            QTRY_VERIFY_WITH_TIMEOUT(!QSettings(ini, QSettings::IniFormat).contains("search/recents"), kWorkerMs);
        }
        chitra::SearchSuggestions again({library.opts.dataDir, library.opts.cacheDir, false});
        QSignalSpy loaded(&again, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        QCOMPARE(again.recents(), QVariantList());

        // Recent searches of an earlier run go too when this run never opened the search field.
        QSettings(ini, QSettings::IniFormat).setValue("search/recents", QStringLiteral("[]"));
        {
            chitra::Backend backend(library.opts, nullptr);
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
            backend.signOut(true);
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("needs_login"), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!QSettings(ini, QSettings::IniFormat).contains("search/recents"), kWorkerMs);
        }

        // And a shelf made right after that reads none of them, however long the app's other work holds up forgetting
        // them: here every worker of Backend's is busy (#710).
        const QByteArray kept = QStringLiteral("[{\"chips\":[%1,%1],\"text\":\"\",\"cover\":\"\"}]")
                                    .arg(R"({"kind":0,"label":"Anna","typed":"anna","names":["Anna"],"firstDay":0,"lastDay":0,"id":0})")
                                    .toUtf8();
        QSettings(ini, QSettings::IniFormat).setValue("search/recents", QString::fromUtf8(kept));
        {
            chitra::SearchSuggestions shown({library.opts.dataDir, library.opts.cacheDir, false});
            QSignalSpy loaded(&shown, &chitra::SearchSuggestions::recentsChanged);
            QVERIFY(loaded.wait(kWorkerMs));
            QCOMPARE(shown.recents().size(), 1); // what is there to forget
        }
        QThreadPool *pool = nullptr;
        library.opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        {
            chitra::Backend backend(library.opts, nullptr);
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
            QVERIFY(pool && pool->waitForDone(kWorkerMs));
            QSemaphore started, release;
            const auto unpark = qScopeGuard([&] {
                release.release(64);
                pool->waitForDone(kWorkerMs); // they use the semaphores
            });
            const int workers = pool->maxThreadCount();
            for (int i = 0; i < workers; ++i)
                pool->start([&] { started.release(); release.tryAcquire(1, kWorkerMs); });
            QVERIFY(started.tryAcquire(workers, kWorkerMs));
            backend.signOut(true);
            QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("needs_login"), kWorkerMs);
            chitra::SearchSuggestions *shelf = backend.search()->suggestions();
            QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
            QVERIFY(loaded.wait(kWorkerMs));
            QCOMPARE(shelf->recents(), QVariantList());
            QTRY_VERIFY_WITH_TIMEOUT(!QSettings(ini, QSettings::IniFormat).contains("search/recents"), kWorkerMs);
        }
    }

    // What would find nothing new is not offered: someone in none of the photos, the one year all of them are in,
    // the one place all of them are in.
    void shelfOffersNothingUseless() {
        ShelfLibrary library;
        QVERIFY(library.make());
        // Dee is named and in no photo. Eve has no reference picture to go by: who knows.
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p5', 'Dee', 1), "
                        "('icloud', 'p6', 'Eve', 1);"));
        library.worker->faces("p5", {});
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos", "together"}), QString("Anna 5 false, Ben 4 false, Cy 2 false, Eve -1 false"));
        QCOMPARE(shelf->years().size(), 2);

        // Anna in Japan: all three photos in January 2026.
        QVERIFY(search->pickPerson("Anna"));
        QVERIFY(searchEnds(search));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QVERIFY(search->pickPlace(ShelfLibrary::listed(shelf->places(), {"label", "id"}).section("Japan ", 1).section(',', 0, 0).toInt()));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("0 1 2"));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(shelf->years(), QVariantList()); // all in 2026
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos", "together"}), QString("Ben 2 true, Cy 1 true")); // not Eve, who can't be said to be with Anna

        // Ben in 2026: two photos, both in Tokyo, so no place.
        backend.leaveSearch();
        QVERIFY(search->pickPerson("Ben"));
        QVERIFY(searchEnds(search));
        QVERIFY(search->pickDates(20260101, 20261231));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("1 2"));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(shelf->places(), QVariantList());
    }

    // Without the index people can't be counted: no "together", no numbers, and places and years are still offered.
    void shelfWithoutTheIndex() {
        ShelfLibrary library;
        QVERIFY(library.make());
        library.worker.reset();
        for (const char *file : {"index.db", "index.db-wal", "index.db-shm"})
            QFile::remove(QDir(library.opts.dataDir).filePath(file));
        QVERIFY(!QFile::exists(QDir(library.opts.dataDir).filePath("index.db")));
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos", "together"}), QString("Anna -1 false, Ben -1 false, Cy -1 false"));
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));

        QVERIFY(search->pickPerson("Anna"));
        QVERIFY(searchEnds(search));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos", "together"}), QString("Ben -1 false, Cy -1 false"));
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada -1, Japan -1, Chile -1"));
        QCOMPARE(ShelfLibrary::listed(shelf->years(), {"year", "photos"}), QString("2026 -1, 2025 -1"));
        QVERIFY(!shelf->months().isEmpty());
        QCOMPARE(shelf->months().value(0).toMap().value("photos").toInt(), -1);
    }

    // Backspace at the start of the field takes the last chip back as its words, also one from the shelf: a place
    // has no typed words of its own, and none of an earlier run's recent searches has them either (#710).
    void backspaceTurnsPicksBackIntoWords() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        // What Backspace puts in the field, and how the field reads it: words, not the chip again.
        const auto back = [&](bool picked) {
            if (!picked || !searchEnds(search))
                return QString("not picked");
            const QString words = search->takeLastChipAsText();
            search->read(words);
            const QString reading = ShelfLibrary::listed(search->reading(), {"kind", "label"});
            search->stopReading();
            backend.leaveSearch();
            return words + " | " + reading;
        };
        QCOMPARE(back(search->pickPerson("Anna")), QString("Anna | text Anna"));
        QCOMPARE(back(search->pickPlace(placeId(shelf, "Japan"))), QString("Japan | text Japan"));
        QCOMPARE(back(search->pickDates(20251201, 20260131)), QStringLiteral("2025-12 \u2013 2026-01 | text 2025-12 \u2013 2026-01"));
        using Chip = chitra::SearchChip;
        shelf->setActive(false); // open, it would list what it did when it opened
        shelf->remember({{Chip{Chip::Person, "Anna", "anna", {"Anna"}}, Chip{Chip::Place, "Japan", {}, {}, 0, 0, placeId(shelf, "Japan")}}, {}},
                        "icloud|" + library.rows[0].id);
        shelf->endSearch();
        QCOMPARE(back(search->pickRecent(0)), QString("Japan | text Japan"));
        // Words with nothing in them are no words to keep as they are.
        const chitra::SearchReading empty = chitra::readSearch({}, {}, chitra::SearchNames(), QLocale(), QDate(2026, 7, 1), {chitra::SearchTurn{{}, 0, true, {}}});
        QVERIFY(empty.pieces.isEmpty() && empty.query.isEmpty());
    }

    // A second pick before the first one's photos came builds on the first: both chips are searched for (#710).
    void aSecondPickBuildsOnTheFirst() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        library.worker->holdIndex(true); // Anna's photos wait for the index
        QVERIFY(search->pickPerson("Anna"));
        QVERIFY(search->pickPlace(placeId(shelf, "Japan")));
        QVERIFY(!search->pickPerson("Anna")); // there already
        library.worker->holdIndex(false);
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"kind", "label"}), QString("person Anna, place Japan"));
        QCOMPARE(library.shown(backend), QString("0 1 2"));
    }

    // The picture of a group is its best photo (#843), by the index's scores and the catalog's facts: another for a
    // place than for its days. Without scores the facts decide, and the counts are the same however it is.
    void shelfCoversAreTheBestPhotos() {
        using chitra::query::ShelfPlaces;
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QVector<SyncRow> rows = syncRows("c", QDate(2026, 1, 3), 2, 4); // 0-3 on the 3rd, 4-7 on the 2nd
        QVERIFY(seedICloudCatalog(dbPath, rows));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 35.68, longitude = 139.69 WHERE asset_id != '" + rows[7].id.toUtf8() + "';"
                                "INSERT INTO asset_towns SELECT rowid, latitude, longitude, 'Tokyo' FROM assets WHERE latitude IS NOT NULL;"
                                "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Anna', 1);"));
        SearchWorker worker(opts.dataDir);
        worker.faces("p1", {rows[0].id, rows[5].id});
        const auto change = [&](int row, const char *set) {
            return execSql(dbPath, QByteArray("UPDATE assets SET ") + set + " WHERE asset_id = '" + rows[row].id.toUtf8() + "';");
        };
        const auto at = [&](const chitra::query::Shelf::Group &group) {
            const auto row = std::find_if(rows.cbegin(), rows.cend(), [&](const SyncRow &r) { return group.cover == "icloud|" + r.id; });
            return row == rows.cend() ? -1 : int(row - rows.cbegin());
        };
        // The rows of the covers: of the 3rd, the 2nd, all, Japan (and its state, which has all of its photos), Tokyo.
        chitra::query::Shelf found;
        const auto covers = [&](bool indexed = true, bool people = true) -> QString {
            QString error;
            const auto none = [] { return false; };
            chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
            chitra::IndexReader index(opts.dataDir), again(opts.dataDir);
            if (!catalog.open(&error) || (indexed && !(index.open(false) && again.open(false))))
                return "not open: " + error;
            found = catalog.shelf({}, indexed ? &index : nullptr, {}, ShelfPlaces::Regions, indexed && people, none, &error);
            const auto towns = catalog.shelf({}, indexed ? &again : nullptr, {}, ShelfPlaces::Towns, false, none, &error);
            if (!error.isEmpty() || found.total != 8 || found.days.size() != 2 || found.regions.size() != 1 || towns.towns.size() != 1)
                return "wrong groups: " + error;
            if (found.days.at(20260103).photos != 4 || found.days.at(20260102).photos != 4 || found.best.photos != 8
                || found.regions.cbegin()->photos != 7 || towns.towns.value("Tokyo").photos != 7)
                return "wrong counts";
            if (indexed && people && found.people.value("Anna").photos != 2)
                return "wrong people";
            return QStringLiteral("%1 %2 %3 %4 %5").arg(at(found.days.at(20260103))).arg(at(found.days.at(20260102))).arg(at(found.best))
                .arg(at(*found.regions.cbegin())).arg(at(towns.towns.value("Tokyo")));
        };
        // Nothing tells them apart: the newest.
        QCOMPARE(covers(false), QString("0 4 0 0 0"));
        QCOMPARE(covers(), QString("0 4 0 0 0"));
        // The catalog's facts, the same without an index, without scores, and in an index from before there were any.
        QVERIFY(change(2, "has_adjustments = 1"));     // a receipt, cropped
        QVERIFY(change(4, "media_kinds = 1"));         // a video
        QVERIFY(change(5, "media_kinds = 128"));       // a screenshot
        for (const bool indexed : {false, true})
            QCOMPARE(covers(indexed), QString("2 6 2 2 2"));
        worker.dropLooks();
        QCOMPARE(covers(), QString("2 6 2 2 2"));
        QCOMPARE(int(found.days.at(20260103).focusX), -1);

        worker.removeIndex();
        SearchWorker scored(opts.dataDir);
        scored.faces("p1", {rows[0].id, rows[5].id});
        scored.look(rows[2].id, -600);
        QCOMPARE(covers(), QString("0 6 0 0 0")); // the edited receipt loses to an ordinary photo
        QVERIFY(change(3, "is_favorite = 1"));
        QCOMPARE(covers(), QString("3 6 3 3 3")); // a favorite wins
        scored.look(rows[3].id, -1000);
        QCOMPARE(covers(), QString("0 6 0 0 0")); // but not one that nobody would want there
        scored.look(rows[1].id, 80, 0, 30, 20);
        QCOMPARE(covers(), QString("1 6 1 1 1"));
        QCOMPARE(int(found.days.at(20260103).focusX), 30);
        QCOMPARE(int(found.best.focusY), 20);
        // What shows the place is the picture of the place only, and also where people can't be counted.
        scored.look(rows[6].id, 0, 500, 70, 60);
        for (const bool people : {true, false}) {
            QCOMPARE(covers(true, people), QString("1 6 1 6 6"));
            QCOMPARE(int(found.regions.cbegin()->focusX), 70);
        }
        scored.look(rows[7].id, 60, 600); // without a location it is of no place
        QCOMPARE(covers(), QString("1 7 1 6 6"));
    }

    // The best photo of a country is in one of its states. The country takes another one, so that the two tiles differ,
    // and of another day, so that they don't show the same scene. The states keep their best (#867).
    void aCountryHasAnotherCoverThanItsStates() {
        using chitra::query::ShelfPlaces;
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // 0-2 on the 5th in California, 3-5 on the 4th there, 6-8 on the 3rd in Nevada, 9-11 on the 2nd in Ontario.
        const QVector<SyncRow> rows = syncRows("c", QDate(2026, 1, 5), 4, 3);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto move = [&](std::initializer_list<int> which, const char *position) {
            QByteArray sql;
            for (const int row : which)
                sql += QByteArray("UPDATE assets SET ") + position + " WHERE asset_id = '" + rows[row].id.toUtf8() + "';";
            return execSql(dbPath, sql);
        };
        const char *const california = "latitude = 37.75, longitude = -119.6", *const nevada = "latitude = 39.5, longitude = -117.0",
                   *const ontario = "latitude = 45.42, longitude = -75.7";
        QVERIFY(move({0, 1, 2, 3, 4, 5}, california) && move({6, 7, 8}, nevada) && move({9, 10, 11}, ontario));
        SearchWorker worker(opts.dataDir);
        worker.look(rows[0].id, 0, 500);
        worker.look(rows[1].id, 0, 450); // the same scene
        worker.look(rows[3].id, 0, 300, 20, 30);
        worker.look(rows[6].id, 0, 400);
        const auto covers = [&](const chitra::query::Filters &filters = {}) -> QString {
            QString error;
            chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
            chitra::IndexReader index(opts.dataDir);
            if (!catalog.open(&error) || !index.open(false))
                return "not open: " + error;
            const auto found = catalog.shelf(filters, &index, {}, ShelfPlaces::Regions, false, [] { return false; }, &error);
            QStringList out;
            chitra::Regions regions(QStringLiteral(":/regions/world.crg"));
            for (auto it = found.regions.cbegin(); it != found.regions.cend(); ++it) {
                const auto row = std::find_if(rows.cbegin(), rows.cend(), [&](const SyncRow &r) { return it->cover == "icloud|" + r.id; });
                out << QStringLiteral("%1 %2 of %3 at %4").arg(regions.region(it.key()).name).arg(row - rows.cbegin()).arg(it->photos).arg(it->focusX);
            }
            out.sort();
            return error + out.join(", ");
        };
        // Not 1, of the day of California's, nor 6, which is Nevada's. Canada has no state's tile beside it.
        QCOMPARE(covers(), QString("California 0 of 6 at -1, Canada 9 of 3 at -1, Nevada 6 of 3 at -1, United States 3 of 9 at 20"));
        // The other day has only poor ones: another of the same day, before the same one twice.
        for (const int row : {3, 4, 5})
            worker.look(rows[row].id, -600);
        QCOMPARE(covers(), QString("California 0 of 6 at -1, Canada 9 of 3 at -1, Nevada 6 of 3 at -1, United States 1 of 9 at -1"));
        // Nothing else is any good: the same one twice, before a receipt.
        for (const int row : {1, 2, 7, 8})
            worker.look(rows[row].id, -600);
        QCOMPARE(covers(), QString("California 0 of 6 at -1, Canada 9 of 3 at -1, Nevada 6 of 3 at -1, United States 0 of 9 at -1"));
        // A photo of each state: nothing else is there.
        chitra::query::Filters one;
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('" + rows[0].id.toUtf8() + "', '" + rows[6].id.toUtf8() + "');"));
        one.favorite = true;
        QCOMPARE(covers(one), QString("California 0 of 1 at -1, Nevada 6 of 1 at -1, United States 0 of 2 at -1"));
        // The best photo of the country is in none of its states that have a tile: nothing repeats.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_favorite = 0;"));
        QVERIFY(move({6, 7, 8}, california));
        QCOMPARE(covers(), QString("Canada 9 of 3 at -1, United States 0 of 9 at -1"));
    }

    // Every list of the shelf has the best cover of its group, with the point to crop around.
    void shelfListsHaveTheBestCovers() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const auto &rows = library.rows;
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "INSERT INTO asset_towns SELECT rowid, latitude, longitude, 'Ottawa' FROM assets WHERE latitude > 45;"));
        library.worker->look(rows[8].id, 200, 0, 90, 10);  // 26 December, in Ottawa
        library.worker->look(rows[6].id, 0, 500, 40, 100); // 28 December, too
        chitra::SearchSuggestions shelf({library.opts.dataDir, library.opts.cacheDir, false});
        auto names = std::make_shared<chitra::SearchNames>(*placeNames(library.opts));
        names->add({"Ottawa"}, {chitra::SearchChip::Place, "Ottawa", {}, {"Ottawa"}, 0, 0, chitra::SearchChip::kTown});
        shelf.setNames(names);
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.years().isEmpty(), kWorkerMs);
        const auto listed = [](const QVariantList &list) { return ShelfLibrary::listed(list, {"cover", "focusX", "focusY"}); };
        const auto entry = [&](int row, const char *focus) { return thumb(rows[row].id) + ' ' + focus; };
        QCOMPARE(listed(shelf.years()), entry(0, "0.5 0.5") + ", " + entry(8, "0.9 0.1"));
        QCOMPARE(listed(shelf.months()), entry(34, "0.5 0.5") + ", " + entry(8, "0.9 0.1") + ", " + entry(0, "0.5 0.5"));
        shelf.loadDays(20251226, 20251228);
        QCOMPARE(listed(shelf.days()), entry(8, "0.9 0.1") + ", " + entry(7, "0.5 0.5") + ", " + entry(6, "0.4 1"));
        QCOMPARE(ShelfLibrary::listed(shelf.places(), {"label"}), QString("Canada, Japan, Chile"));
        QCOMPARE(listed(shelf.places()), entry(6, "0.4 1") + ", " + entry(0, "0.5 0.5") + ", " + entry(10, "0.5 0.5"));
        shelf.setTyped("otta");
        QTRY_COMPARE_WITH_TIMEOUT(listed(shelf.towns()), entry(6, "0.4 1"), kWorkerMs);
    }

    // A recent search gets the best photo that the shelf's count for its chips finds, kept between runs. One with a
    // description keeps its best match.
    void recentSearchesHaveTheBestPhoto() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const auto &rows = library.rows;
        library.worker->look(rows[2].id, 200, 0, 20, 30);
        const auto pictures = [](chitra::SearchSuggestions *shelf) { return ShelfLibrary::listed(shelf->recents(), {"cover", "focusX", "focusY"}); };
        const QString best = thumb(rows[2].id) + " 0.2 0.3";
        {
            chitra::Backend backend(library.opts, nullptr);
            QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
            chitra::SearchController *search = backend.search();
            chitra::SearchSuggestions *shelf = search->suggestions();
            QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
            QVERIFY(loaded.wait(kWorkerMs));
            search->run("anna japan");
            QVERIFY(searchEnds(search));
            QCOMPARE(pictures(shelf), thumb(rows[0].id) + " 0.5 0.5"); // nothing is counted with the shelf closed
            QCOMPARE(shelf->countsBegun(), 0);
            shelf->setActive(true); // over the search, which it leaves out
            QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
            QCOMPARE(shelf->countsBegun(), 1); // the shelf's own
            shelf->setActive(false);
            backend.leaveSearch();
            shelf->setActive(true);
            QCOMPARE(pictures(shelf), best);
            // Searched for again with the shelf closed, it stays.
            shelf->setActive(false);
            backend.leaveSearch();
            search->run("anna japan");
            QVERIFY(searchEnds(search));
            QCOMPARE(pictures(shelf), best);
            // The count is there before the search ends, or after: the same.
            backend.leaveSearch();
            shelf->setActive(true);
            QVERIFY(search->pickPerson("Anna"));
            QVERIFY(searchEnds(search));
            QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
            QVERIFY(search->pickPerson("Ben"));
            QVERIFY(searchEnds(search));
            QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
            shelf->setActive(false); // and opened again, over no search
            backend.leaveSearch();
            shelf->setActive(true);
            QTRY_COMPARE_WITH_TIMEOUT(pictures(shelf), best + ", " + best, kWorkerMs);
        }
        chitra::SearchSuggestions again({library.opts.dataDir, library.opts.cacheDir, false});
        QTRY_COMPARE_WITH_TIMEOUT(pictures(&again), best + ", " + best, kWorkerMs);

        // The count is of the chips alone, and the description has a best match among them.
        again.forgetRecent(1);
        const QVector<chitra::SearchChip> chips{{chitra::SearchChip::Person, "Anna", "anna", {"Anna"}},
                                                {chitra::SearchChip::Person, "Cy", "cy", {"Cy"}}};
        again.setNames(placeNames(library.opts));
        again.setChips(chips);
        again.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(again.isReady(), kWorkerMs);
        again.setActive(false);
        again.remember({chips, "dogs"}, "icloud|" + rows[1].id);
        QCOMPARE(pictures(&again), thumb(rows[1].id) + " 0.5 0.5, " + best);
        again.endSearch();
        again.remember({chips, {}}, "icloud|" + rows[1].id); // the count is there already
        QCOMPARE(pictures(&again), best + ", " + thumb(rows[1].id) + " 0.5 0.5, " + best);
    }

    // The picture of a search by description is its best match, cropped around the faces in it.
    void aDescribedSearchsPictureHasItsFaces() {
        ShelfLibrary library;
        QVERIFY(library.make());
        library.worker->find({library.rows[1].id, library.rows[2].id}, {0.5, 0.4});
        library.worker->look(library.rows[1].id, 0, 0, 90, 10);
        library.worker->look(library.rows[2].id, 300, 0, 20, 30);
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        QSignalSpy loaded(search->suggestions(), &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        search->run("anna japan dogs");
        QVERIFY(searchEnds(search));
        QCOMPARE(search->text(), QString("dogs"));
        QCOMPARE(ShelfLibrary::listed(search->suggestions()->recents(), {"cover", "focusX", "focusY"}), thumb(library.rows[1].id) + " 0.9 0.1");
    }

    // A date and a kind of photo filter the view, and find their photos only as it reads them: such a search is kept
    // as a recent one once it has some, with the first of them for its picture (#710).
    void viewFiltersAreRememberedWithTheirPhotos() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        search->run("favorites 2026"); // there are none
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"kind"}), QString("date, kind"));
        QCOMPARE(backend.activeView(), QString("search"));
        QCOMPARE(backend.totalCount(), 0);
        QCOMPARE(shelf->recents(), QVariantList());

        backend.leaveSearch();
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('" + library.rows[1].id.toUtf8() + "', '"
                            + library.rows[30].id.toUtf8() + "');"));
        search->run("favorites 2026");
        QVERIFY(searchEnds(search));
        QTRY_COMPARE_WITH_TIMEOUT(library.shown(backend), QString("1"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(shelf->recents().size(), 1, kWorkerMs);
        QCOMPARE(shelf->recents().value(0).toMap().value("chips").toInt(), 2);
        // Its picture once the shelf has checked it: the catalog changed since the shelf last counted.
        backend.leaveSearch(); // over the search, it would leave that one out
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(shelf->recents().value(0).toMap().value("cover").toString(), thumb(library.rows[1].id));
    }

    // A shelf closed while it counts stops counting, and counts again when it opens (#710).
    void closingTheShelfStopsItsCount() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchSuggestions *shelf = backend.search()->suggestions();
        library.worker->holdIndex(true); // the count waits for the index
        shelf->setActive(true);
        // It begins once the recent searches are read, and then goes on until it is stopped: on its way to the index or
        // waiting for it, a count that wasn't stopped would still be counting below.
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isCounting(), kWorkerMs);
        shelf->setActive(false);
        QTRY_VERIFY(!shelf->isCounting()); // while the index is still held
        QVERIFY(!shelf->isReady());
        library.worker->holdIndex(false);
        const int begun = shelf->countsBegun();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna 5, Ben 4, Cy 2"));
        QCOMPARE(shelf->countsBegun(), begun + 1);
    }

    // Changes to the catalog (a sync's batches) or the index while the shelf is open start no count and change nothing
    // on screen. Opened again, it shows the old lists at once and counts once; a change during that count brings one
    // more the next time it opens (#738).
    void changesWaitForTheShelfToOpenAgain() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting() && !shelf->places().isEmpty(), kWorkerMs);
        const auto lists = [&] {
            return QVariantList{shelf->people(), shelf->places(), shelf->years(), shelf->months(), shelf->bars(), shelf->recents()};
        };
        const QVariantList before = lists();
        QCOMPARE(ShelfLibrary::listed(shelf->years(), {"year", "photos"}), QString("2026 3, 2025 37"));
        const int begun = shelf->countsBegun();
        QSignalSpy changed(shelf, &chitra::SearchSuggestions::changed), readiness(shelf, &chitra::SearchSuggestions::readyChanged),
            recents(shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + library.rows[0].id.toUtf8() + "';"));
        for (int i = 0; i < 5; ++i)
            search->catalogChanged();
        search->indexChanged();
        QCoreApplication::processEvents(); // whatever they would bring
        QVERIFY(!shelf->isCounting());
        QCOMPARE(shelf->countsBegun(), begun);
        QVERIFY(shelf->isReady());
        QVERIFY(lists() == before);
        QCOMPARE(changed.size() + readiness.size() + recents.size(), 0);

        // Opened again: the old lists at once, and new ones once counted.
        shelf->setActive(false);
        library.worker->holdIndex(true); // the count waits for the index
        shelf->setActive(true);
        QCOMPARE(shelf->countsBegun(), begun + 1);
        QVERIFY(shelf->isReady());
        QVERIFY(lists() == before);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isCounting(), kWorkerMs);
        search->catalogChanged(); // while it counts: it still finishes
        library.worker->holdIndex(false);
        QTRY_VERIFY_WITH_TIMEOUT(!shelf->isCounting() && ShelfLibrary::listed(shelf->years(), {"year", "photos"}) == "2026 2, 2025 37", kWorkerMs);
        QVERIFY(shelf->isReady());
        QCOMPARE(readiness.size(), 0);
        QCOMPARE(shelf->countsBegun(), begun + 1);

        // The change during that count: counted when it opens again, once.
        shelf->setActive(false);
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(!shelf->isCounting(), kWorkerMs);
        QCOMPARE(shelf->countsBegun(), begun + 2);
        shelf->setActive(false);
        shelf->setActive(true);
        QCOMPARE(shelf->countsBegun(), begun + 2); // nothing changed since
    }

    // A pick while the shelf counts as it opens again counts its chips instead, and the lists are ready with them
    // (#738).
    void aPickWhileTheShelfOpensAgainCountsThePick() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting() && !shelf->places().isEmpty(), kWorkerMs);
        shelf->setActive(false);
        search->catalogChanged();
        library.worker->holdIndex(true);
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isCounting(), kWorkerMs);
        QVERIFY(search->pickPerson("Anna"));
        library.worker->holdIndex(false);
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QString("Anna"));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting()
                                     && ShelfLibrary::listed(shelf->people(), {"name", "photos"}) == "Ben 2, Cy 1", kWorkerMs);
    }

    // One batch from a sync while the shelf is open counts nothing; the shelf counts once when it opens again, and
    // has the new photo then (#738).
    void aSyncBatchIsCountedWhenTheShelfOpensAgain() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const QString dbPath = QDir(library.opts.dataDir).filePath("catalog.db");
        library.opts.syncExecutable = writeBatchSidecar(library.dir, dbPath);
        QVERIFY(!library.opts.syncExecutable.isEmpty());
        library.opts.autoStartICloud = true;
        chitra::Backend backend(library.opts, nullptr);
        // Each sync, from its first busy phase to the idle that ends it.
        int syncs = 0;
        bool busy = false;
        connect(&backend, &chitra::Backend::syncChanged, this, [&] {
            if (backend.syncPhase() != "idle")
                busy = true;
            else if (std::exchange(busy, false))
                ++syncs;
        });
        chitra::SearchSuggestions *shelf = backend.search()->suggestions();
        shelf->setActive(true);
        // All is said and done: the sync, the reads of the catalog after it, and the count.
        const auto settled = [&](int synced) {
            return syncs == synced && !backend.isReadingCatalog() && shelf->isReady() && !shelf->isCounting();
        };
        QTRY_VERIFY_WITH_TIMEOUT(settled(1) && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(backend.authState(), QString("authenticated"));
        QCOMPARE(backend.totalCount(), 40);
        // The first sync may have changed the catalog during the first count: what that brings is counted now.
        shelf->setActive(false);
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(settled(1), kWorkerMs);
        const int begun = shelf->countsBegun();
        QVERIFY(write(library.dir.filePath("batch-1.sql"), syncUpsertSql(syncRows("new", QDate(2026, 1, 4), 1, 1))));
        backend.refreshNow();
        QTRY_VERIFY_WITH_TIMEOUT(settled(2), kWorkerMs);
        QCOMPARE(backend.totalCount(), 41);
        QCOMPARE(shelf->countsBegun(), begun);
        QCOMPARE(ShelfLibrary::listed(shelf->years(), {"year", "photos"}), QString("2026 3, 2025 37"));
        shelf->setActive(false);
        shelf->setActive(true);
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf->years(), {"year", "photos"}), QString("2026 4, 2025 37"), kWorkerMs);
        QCOMPARE(shelf->countsBegun(), begun + 1);
    }

    // People found by a build of the index are counted when the shelf opens again, as for a change to the catalog;
    // while it is open nothing changes (#738).
    void indexBuildsCountTheShelfAgain() {
        ShelfLibrary library;
        library.opts.program = SearchWorker::program(library.opts.dataDir);
        QVERIFY(library.make());
        library.worker->status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3}});
        library.worker->build({});
        library.worker->holdBuild(true);
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchSuggestions *shelf = backend.search()->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna 5, Ben 4, Cy 2"));
        backend.indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(backend.indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(backend.indexJob()->start());
        library.worker->faces("p3", {library.rows[2].id, library.rows[20].id, library.rows[21].id, library.rows[22].id});
        library.worker->holdBuild(false);
        const int begun = shelf->countsBegun();
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isIndexRunning(), kWorkerMs); // and the shelf told
        QCOMPARE(shelf->countsBegun(), begun);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna 5, Ben 4, Cy 2"));
        shelf->setActive(false);
        shelf->setActive(true);
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna 5, Ben 4, Cy 4"), kWorkerMs);
        QVERIFY(shelf->isReady());
    }

    // An index with the text in photos but no faces: the shelf of a search for words still has its places and dates (#710).
    void shelfOfWordsWithoutFaces() {
        ShelfLibrary library;
        QVERIFY(library.make());
        library.worker->find({library.rows[0].id, library.rows[5].id, library.rows[10].id}); // with the text in them
        library.worker->damageFaces();
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        search->run("\"invoice\"");
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("0 5 10"));
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 1, Japan 1, Chile 1"));
        QCOMPARE(ShelfLibrary::listed(shelf->years(), {"year", "photos"}), QString("2026 1, 2025 2"));
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna -1, Ben -1, Cy -1"));
    }

    // A build of the index that finds more of someone puts them where their photos in the whole library say, also
    // when the shelf was first counted for a search: not only the numbers change (#710), once it opens again (#738).
    void indexBuildsReorderThePeople() {
        ShelfLibrary library;
        library.opts.program = SearchWorker::program(library.opts.dataDir);
        QVERIFY(library.make());
        library.worker->status({{"index", "ok"}, {"provider", "cpu"}, {"pending", 3}});
        library.worker->build({});
        library.worker->holdBuild(true);
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        search->run("japan");
        QVERIFY(searchEnds(search));
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna 3, Ben 3, Cy 1")); // 5, 4 and 2 in all
        backend.indexJob()->check("faces");
        QTRY_VERIFY_WITH_TIMEOUT(backend.indexJob()->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(backend.indexJob()->start());
        const auto &rows = library.rows;
        library.worker->faces("p3", {rows[2].id, rows[20].id, rows[21].id, rows[22].id, rows[23].id, rows[24].id}); // 6
        const int begun = shelf->countsBegun();
        library.worker->holdBuild(false);
        QTRY_VERIFY_WITH_TIMEOUT(!backend.isIndexRunning(), kWorkerMs); // and the shelf told
        QCOMPARE(shelf->countsBegun(), begun);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna 3, Ben 3, Cy 1")); // until it opens again
        shelf->setActive(false);
        shelf->setActive(true);
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Cy 1, Anna 3, Ben 3"), kWorkerMs);
        QVERIFY(shelf->isReady());
    }

    // Names read while the library is removed are of the library that went: nothing typed afterwards is read by
    // them (#710).
    void namesOfARemovedLibraryAreDropped() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        const auto reading = [&] { return ShelfLibrary::listed(search->reading(), {"kind", "label"}); };
        search->read("anna");
        QTRY_COMPARE_WITH_TIMEOUT(reading(), QString("person Anna"), kWorkerMs);
        search->stopReading();
        // The field has the keyboard as the library changes: its names are read again. They have been read, and
        // are on their way to this thread, when the library is removed.
        search->catalogChanged();
        search->prepare();
        QDeadlineTimer deadline(kWorkerMs);
        while (search->isLoadingNames() && !deadline.hasExpired())
            QTest::qSleep(5); // no events: what they bring waits
        QVERIFY(!search->isLoadingNames());
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"), "DELETE FROM people;"));
        search->forgetLibrary();
        QCoreApplication::processEvents(); // they come
        search->read("anna");
        QCOMPARE(reading(), QString()); // until the names of what is there now are read
        QTRY_COMPARE_WITH_TIMEOUT(reading(), QString("text anna"), kWorkerMs);
    }

    // People and places stay where they are when something is picked (Q63): by their photos in the whole library,
    // also when the shelf first opens on a search. Only a person picked has those in photos with them come first.
    void peopleAndPlacesStayPut() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        search->run("anna");
        QVERIFY(searchEnds(search));
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 2, Japan 3"));
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Ben 2, Cy 1"));
        // From New Year's Eve to New Year's Day there is more of Ben than of Anna.
        backend.leaveSearch();
        QVERIFY(search->pickDates(20251230, 20260101));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("2 3 4"));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->people(), {"name", "photos"}), QString("Anna 1, Ben 2, Cy 1"));
    }

    // A place a sync brings is offered when the shelf opens again, though nothing is typed: its name is read again
    // then (#710, #738).
    void newPlacesComeWhenTheShelfOpensAgain() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label"}), QString("Canada, Japan, Chile"));
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE assets SET latitude = -12.05, longitude = -77.04 WHERE asset_id = '" + library.rows[30].id.toUtf8() + "';"));
        search->catalogChanged();
        QVERIFY(!search->isLoadingNames()); // nothing is typed
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label"}), QString("Canada, Japan, Chile"));
        shelf->setActive(false);
        shelf->setActive(true);
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2, Peru 1"), kWorkerMs);
        QVERIFY(shelf->isReady());
    }

    // Names read before a sync and still on their way when the shelf opens again are of the catalog before it: the
    // shelf has them read once more and waits for those, rather than leave out a place the sync brought (#738).
    void namesReadBeforeASyncAreReadAgainForTheShelf() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting() && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label"}), QString("Canada, Japan, Chile"));
        shelf->setActive(false);
        // Names are read, and on their way to this thread, when a sync brings a photo in Lima.
        search->catalogChanged();
        search->prepare();
        QDeadlineTimer deadline(kWorkerMs);
        while (search->isLoadingNames() && !deadline.hasExpired())
            QTest::qSleep(5); // no events: what they bring waits
        QVERIFY(!search->isLoadingNames());
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE assets SET latitude = -12.05, longitude = -77.04 WHERE asset_id = '" + library.rows[30].id.toUtf8() + "';"));
        search->catalogChanged();
        shelf->setActive(true); // they come, and are read again
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2, Peru 1"), kWorkerMs);
        QVERIFY(shelf->isReady());
    }

    // Names that come while the shelf is closed, read before a sync, are kept from it: it doesn't change its lists by
    // them, and when it opens it waits for new ones and its count, and changes once with both (#738).
    void outdatedNamesWaitForTheShelfToOpen() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const QString dbPath = QDir(library.opts.dataDir).filePath("catalog.db");
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting() && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));
        shelf->setActive(false);
        // Both photos in Chile are hidden, and names are read, without Chile; on their way, a sync brings a photo in Lima.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 1 WHERE asset_id IN ('" + library.rows[10].id.toUtf8() + "', '"
                                    + library.rows[11].id.toUtf8() + "');"));
        search->catalogChanged();
        search->prepare();
        QDeadlineTimer deadline(kWorkerMs);
        while (search->isLoadingNames() && !deadline.hasExpired())
            QTest::qSleep(5); // no events: what they bring waits
        QVERIFY(!search->isLoadingNames());
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = -12.05, longitude = -77.04 WHERE asset_id = '"
                                    + library.rows[30].id.toUtf8() + "';"));
        search->catalogChanged();
        QSignalSpy changed(shelf, &chitra::SearchSuggestions::changed);
        QCoreApplication::processEvents(); // they come, to a closed shelf
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));
        QCOMPARE(changed.size(), 0);
        shelf->setActive(true);
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf->places(), {"label", "photos"}), QString("Canada 5, Japan 5, Peru 1"), kWorkerMs);
        QCOMPARE(changed.size(), 1); // all at once
        QVERIFY(shelf->isReady());
    }

    // A date chosen in the picker wins over one typed and not searched for yet (#710).
    void aPickedDateWinsOverATypedOne() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        search->read("anna 2025");
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(search->reading(), {"kind", "label"}), QString("person Anna, date 2025"), kWorkerMs);
        QVERIFY(search->pickDates(20251201, 20251231, QString("anna 2025")));
        search->stopReading();
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"kind", "label"}), QString("person Anna, date December 2025"));
        QCOMPARE(library.shown(backend), QString("5 6"));
    }

    // Enter, a chip's × and Backspace right after a pick, before its photos came, keep the pick (#710).
    void whatFollowsAPickBuildsOnIt() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        const int japan = placeId(shelf, "Japan");
        search->run("anna ben");
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("1 2"));

        // Enter.
        library.worker->holdIndex(true); // the photos of the pick wait for the index
        QVERIFY(search->pickPlace(japan));
        search->run({});
        library.worker->holdIndex(false);
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QString("Anna, Ben, Japan"));

        // The × of a chip in the field: Ben, the second.
        library.worker->holdIndex(true);
        QVERIFY(search->pickPerson("Cy"));
        search->removeChip(1, {});
        library.worker->holdIndex(false);
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QString("Anna, Cy, Japan"));
        QCOMPARE(library.shown(backend), QString("2"));

        // Backspace takes the last chip of the pick.
        library.worker->holdIndex(true);
        QVERIFY(search->pickDates(20260101, 20261231));
        QCOMPARE(search->takeLastChipAsText(), QString("2026"));
        library.worker->holdIndex(false);
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QString("Anna, Cy, Japan"));
    }

    // Enter with words right after a pick, while the names are read again, waits for them with the pick: the chips it
    // waits with are its own, not those of the pick it stops (#710; a use after free under ASan).
    void enterWhileNamesAreReadKeepsThePick() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady(), kWorkerMs);
        library.worker->holdIndex(true); // Anna's photos wait for the index
        QVERIFY(search->pickPerson("Anna"));
        // Searched for: the pick is the only one to hold its chips now.
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(search->chips(), {"label"}), QString("Anna"), kWorkerMs);
        search->catalogChanged(); // the names are old: the search reads them again, and they come with the next events
        search->run("\"sunset\"");
        library.worker->holdIndex(false);
        QVERIFY(searchEnds(search));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"kind", "label"}), QString("person Anna, words sunset"));
    }

    // A count that failed is tried again when the shelf opens again, rather than its empty lists kept (#710).
    void aFailedCountIsTriedAgain() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const QString db = QDir(library.opts.dataDir).filePath("catalog.db");
        for (const char *suffix : {"", "-wal", "-shm"})
            QVERIFY(!QFile::exists(db + suffix) || QFile::rename(db + suffix, db + suffix + ".away"));
        chitra::SearchSuggestions shelf({library.opts.dataDir, library.opts.cacheDir, false});
        shelf.setNames(std::make_shared<const chitra::SearchNames>());
        QSignalSpy logged(&shelf, &chitra::SearchSuggestions::logged);
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(!logged.isEmpty(), kWorkerMs);
        QVERIFY(shelf.isReady() && !shelf.isCounting());
        QCOMPARE(shelf.years(), QVariantList());
        shelf.setActive(false);
        for (const char *suffix : {"", "-wal", "-shm"})
            QVERIFY(!QFile::exists(db + suffix + ".away") || QFile::rename(db + suffix + ".away", db + suffix));
        shelf.setActive(true);
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf.years(), {"year", "photos"}), QString("2026 3, 2025 37"), kWorkerMs);
    }

    // The lists are ready once the places have their names too: not first without places, and then places that move
    // the other tiles under the pointer (#710).
    void listsWaitForTheNamesOfPlaces() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::SearchSuggestions shelf({library.opts.dataDir, library.opts.cacheDir, false});
        QSignalSpy readiness(&shelf, &chitra::SearchSuggestions::readyChanged);
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(!shelf.years().isEmpty() && !shelf.isCounting(), kWorkerMs); // counted
        QVERIFY(!shelf.isReady());
        QCOMPARE(readiness.size(), 0);
        shelf.setNames(placeNames(library.opts));
        QVERIFY(shelf.isReady());
        QCOMPARE(ShelfLibrary::listed(shelf.places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));
    }

    // The shelf opened again after a change to the catalog shows its old lists until both the count and the names of
    // the places are there: a new place doesn't come after the others under the pointer (#710, #738).
    void aRecountWaitsForTheNewNamesOfPlaces() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::SearchSuggestions shelf({library.opts.dataDir, library.opts.cacheDir, false});
        shelf.setNames(placeNames(library.opts));
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
        const QString before = ShelfLibrary::listed(shelf.places(), {"label", "photos"});
        QCOMPARE(before, QString("Canada 5, Japan 5, Chile 2"));
        // Photos in Lima, which the names read before don't know.
        QByteArray sql;
        for (int row = 20; row < 26; ++row)
            sql += "UPDATE assets SET latitude = -12.05, longitude = -77.04 WHERE asset_id = '" + library.rows[row].id.toUtf8() + "';";
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"), sql));
        QSignalSpy changed(&shelf, &chitra::SearchSuggestions::changed), readiness(&shelf, &chitra::SearchSuggestions::readyChanged);
        const int begun = shelf.countsBegun();
        shelf.catalogChanged();
        QCOMPARE(shelf.countsBegun(), begun); // open: nothing until it opens again
        shelf.setActive(false);
        shelf.setActive(true);
        QCOMPARE(shelf.countsBegun(), begun + 1);
        QTRY_VERIFY_WITH_TIMEOUT(!shelf.isCounting(), kWorkerMs); // counted, and the names not read yet
        QVERIFY(shelf.isReady());
        QCOMPARE(ShelfLibrary::listed(shelf.places(), {"label", "photos"}), before);
        QCOMPARE(changed.size() + readiness.size(), 0);
        shelf.setNames(placeNames(library.opts));
        QVERIFY(shelf.isReady());
        QCOMPARE(ShelfLibrary::listed(shelf.places(), {"label", "photos"}), QString("Peru 6, Canada 5, Japan 5, Chile 2"));
        QCOMPARE(changed.size(), 1); // all at once
    }

    // The names of places that come before the count of the shelf opened again leave the old lists as they were:
    // a place whose photos were all hidden goes with the count, not before the rest has changed too (#738).
    void namesBeforeTheCountKeepTheListsWhole() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::SearchSuggestions shelf({library.opts.dataDir, library.opts.cacheDir, false});
        shelf.setNames(placeNames(library.opts));
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf.places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));
        // Both photos in Chile are hidden.
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE assets SET is_hidden = 1 WHERE asset_id IN ('" + library.rows[10].id.toUtf8() + "', '"
                            + library.rows[11].id.toUtf8() + "');"));
        shelf.catalogChanged();
        shelf.setActive(false);
        library.worker->holdIndex(true); // the count waits for the index
        shelf.setActive(true);
        QVERIFY(shelf.isCounting());
        QSignalSpy changed(&shelf, &chitra::SearchSuggestions::changed);
        shelf.setNames(placeNames(library.opts)); // without Chile
        QCOMPARE(ShelfLibrary::listed(shelf.places(), {"label", "photos"}), QString("Canada 5, Japan 5, Chile 2"));
        QCOMPARE(changed.size(), 0);
        QVERIFY(shelf.isReady());
        library.worker->holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf.places(), {"label", "photos"}), QString("Canada 5, Japan 5"), kWorkerMs);
        QCOMPARE(changed.size(), 1); // all at once
        QVERIFY(shelf.isReady());
    }

    // A recent search's picture in the other library than the one chosen isn't shown, nor forgotten: it shows again
    // when both are (#710).
    void recentPicturesFollowTheLibrary() {
        ShelfLibrary library;
        QVERIFY(library.make());
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id = '" + library.rows[0].id.toUtf8() + "';"));
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchSuggestions *shelf = backend.search()->suggestions();
        QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        using Chip = chitra::SearchChip;
        const Chip anna{Chip::Person, "Anna", "anna", {"Anna"}}, ben{Chip::Person, "Ben", "ben", {"Ben"}};
        shelf->remember({{anna, ben}, {}}, "icloud|" + library.rows[0].id); // in the Shared Library
        shelf->endSearch();
        shelf->remember({{anna, chitra::dateChip(20260101, 20261231, QLocale())}, {}}, "icloud|" + library.rows[1].id);
        shelf->endSearch();
        const auto covers = [&] { return ShelfLibrary::listed(shelf->recents(), {"cover"}); };
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(covers(), thumb(library.rows[1].id) + ", " + thumb(library.rows[0].id));

        backend.setLibrary("personal");
        QCOMPARE(covers(), QString(", ")); // until they are checked
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(covers(), thumb(library.rows[1].id) + ", ");
        backend.setLibrary("shared");
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(covers(), ", " + thumb(library.rows[0].id));
        backend.setLibrary("both");
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(covers(), thumb(library.rows[1].id) + ", " + thumb(library.rows[0].id));
        QVERIFY(QSettings(QDir(library.opts.dataDir).filePath("settings.ini"), QSettings::IniFormat)
                    .value("search/recents").toString().contains(library.rows[0].id)); // kept all along
    }

    // A recent search's picture that was hidden or deleted since is not shown, here or after a restart: checked on
    // each count, which the shelf makes when it opens again (#710, #738).
    void recentPicturesHiddenSinceGo() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const QString dbPath = QDir(library.opts.dataDir).filePath("catalog.db");
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        using Chip = chitra::SearchChip;
        const Chip anna{Chip::Person, "Anna", "anna", {"Anna"}}, ben{Chip::Person, "Ben", "ben", {"Ben"}};
        shelf->remember({{anna, ben}, {}}, "icloud|" + library.rows[1].id);
        shelf->endSearch();
        shelf->remember({{anna, chitra::dateChip(20260101, 20261231, QLocale())}, {}}, "icloud|" + library.rows[0].id);
        shelf->endSearch();
        const auto covers = [&] { return ShelfLibrary::listed(shelf->recents(), {"cover"}); };
        QCOMPARE(covers(), thumb(library.rows[0].id) + ", " + thumb(library.rows[1].id));
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        QCOMPARE(covers(), thumb(library.rows[0].id) + ", " + thumb(library.rows[1].id));

        // Hidden while it is open: still offered until it opens again.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + library.rows[0].id.toUtf8() + "';"));
        search->catalogChanged();
        QCOMPARE(covers(), thumb(library.rows[0].id) + ", " + thumb(library.rows[1].id));
        shelf->setActive(false);
        shelf->setActive(true);
        QTRY_COMPARE_WITH_TIMEOUT(covers(), ", " + thumb(library.rows[1].id), kWorkerMs);
        // Closed while the other is deleted: gone when it opens again.
        shelf->setActive(false);
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + library.rows[1].id.toUtf8() + "';"));
        search->catalogChanged();
        shelf->setActive(true);
        QTRY_COMPARE_WITH_TIMEOUT(covers(), QString(", "), kWorkerMs);
        QCOMPARE(shelf->recents().size(), 2); // the searches stay
        QTRY_VERIFY_WITH_TIMEOUT(!QSettings(QDir(library.opts.dataDir).filePath("settings.ini"), QSettings::IniFormat)
                                      .value("search/recents").toString().contains(library.rows[1].id), kWorkerMs);
    }

    // The count when the shelf opens again checks every list's pictures: a photo hidden since is the cover of none,
    // and the next newest takes its place (#738).
    void coversAreCheckedWhenTheShelfOpensAgain() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const QString dbPath = QDir(library.opts.dataDir).filePath("catalog.db");
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        QSignalSpy loaded(shelf, &chitra::SearchSuggestions::recentsChanged);
        QVERIFY(loaded.wait(kWorkerMs));
        using Chip = chitra::SearchChip;
        shelf->remember({{Chip{Chip::Person, "Anna", "anna", {"Anna"}}, Chip{Chip::Person, "Ben", "ben", {"Ben"}}}, {}}, "icloud|" + library.rows[0].id);
        shelf->endSearch();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting() && !shelf->places().isEmpty(), kWorkerMs);
        shelf->loadDays(20251201, 20260131);
        const auto covers = [&] {
            QStringList out;
            for (const QVariantList &list : {shelf->recents(), shelf->places(), shelf->years(), shelf->months(), shelf->days()}) {
                for (const QVariant &entry : list)
                    out << entry.toMap().value("cover").toString();
            }
            return out;
        };
        // The newest photo is the cover of the recent search, Japan, 2026, January and its 3rd.
        QCOMPARE(covers().count(thumb(library.rows[0].id)), 5);
        const QString places = ShelfLibrary::listed(shelf->places(), {"label"});

        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + library.rows[0].id.toUtf8() + "';"));
        search->catalogChanged();
        QCOMPARE(covers().count(thumb(library.rows[0].id)), 5); // open: as it was
        shelf->setActive(false);
        shelf->setActive(true);
        QCOMPARE(covers().count(thumb(library.rows[0].id)), 5); // the old tiles until the count is there
        QTRY_VERIFY_WITH_TIMEOUT(!covers().contains(thumb(library.rows[0].id)), kWorkerMs); // and the names of places
        QVERIFY(shelf->isReady());
        QCOMPARE(covers().count(thumb(library.rows[1].id)), 4); // the next newest, but for the recent search: none
        QCOMPARE(shelf->recents().value(0).toMap().value("cover").toString(), QString());
        QCOMPARE(ShelfLibrary::listed(shelf->places(), {"label"}), places);
    }
    // A recent search keeps its place by name, not by its position in the regions file, which another build of it may
    // change: it searches that place again, and one whose place is no longer known, or kept without its name, goes (#710).
    void recentPlacesKeepTheirPlace() {
        ShelfLibrary library;
        QVERIFY(library.make());
        const auto place = [](const QString &label, const QStringList &key, int id) {
            return QJsonObject{{"kind", int(chitra::SearchChip::Place)}, {"label", label}, {"typed", label}, {"names", QJsonArray::fromStringList(key)},
                               {"firstDay", 0}, {"lastDay", 0}, {"id", id}};
        };
        const QJsonObject anna{{"kind", int(chitra::SearchChip::Person)}, {"label", "Anna"}, {"typed", "anna"}, {"names", QJsonArray{"Anna"}},
                               {"firstDay", 0}, {"lastDay", 0}, {"id", 0}};
        QJsonArray recents;
        for (const QJsonObject &where : {place("Japan", {"Japan"}, 99999), place("Atlantis", {"Atlantis"}, 5), place("Peru", {}, 7),
                                         place("Ontario", {"Ontario\nCanada"}, 99998), place("Asia", {"Asia"}, 3)})
            recents << QJsonObject{{"chips", QJsonArray{anna, where}}, {"text", ""}, {"cover", ""}};
        {
            QSettings settings(QDir(library.opts.dataDir).filePath("settings.ini"), QSettings::IniFormat);
            settings.setValue("search/recents", QString::fromUtf8(QJsonDocument(recents).toJson(QJsonDocument::Compact)));
        }
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->places().isEmpty(), kWorkerMs);
        QCOMPARE(ShelfLibrary::listed(shelf->recents(), {"label"}), QString("Anna and Japan, Anna and Ontario, Anna and Asia"));
        QVERIFY(search->pickRecent(0));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("0 1 2"));
        QVERIFY(!search->pickPlace(placeId(shelf, "Japan"))); // the same chip as the shelf's
        backend.leaveSearch();
        QVERIFY(search->pickRecent(1));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("5 6"));
        backend.leaveSearch();
        QTRY_COMPARE(shelf->recents().size(), 3);
        for (int i = 0; i < 3; ++i) {
            if (shelf->recents()[i].toMap().value("label") == "Anna and Asia") {
                QVERIFY(search->pickRecent(i));
                break;
            }
        }
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("0 1 2"));
        QCOMPARE(ShelfLibrary::listed(search->chips(), {"label"}), QString("Anna, Asia"));
    }

    // A photo dated 1970 and one dated 9999 (a camera's clock) make a few bars of the timeline, not one for each of the
    // months between; and however many months have photos, the bars are no more than the timeline can show (#710).
    void farApartDatesMakeFewBars() {
        const auto shelfOf = [](const QVector<SyncRow> &rows, const std::function<void(chitra::SearchSuggestions &)> &check) {
            QTemporaryDir dir;
            chitra::Backend::Options opts = backendOptions(dir);
            QVERIFY(QDir().mkpath(opts.dataDir) && seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"), rows));
            chitra::SearchSuggestions shelf({opts.dataDir, opts.cacheDir, false});
            shelf.setNames(std::make_shared<const chitra::SearchNames>());
            shelf.setActive(true);
            QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
            check(shelf);
        };
        const auto row = [](const QString &id, const QDate &day) {
            return SyncRow{id, dayNumber(day), QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch()};
        };
        shelfOf({row("a", QDate(9999, 12, 31)), row("b", QDate(2026, 2, 3)), row("c", QDate(2026, 1, 3)), row("d", QDate(1970, 1, 1))},
                [](chitra::SearchSuggestions &shelf) {
            QCOMPARE(ShelfLibrary::listed(shelf.bars(), {"firstDay", "lastDay", "photos"}),
                     QString("19700101 19700131 1, 19700201 20251231 0, 20260101 20260131 1, 20260201 20260228 1, "
                             "20260301 99991130 0, 99991201 99991231 1"));
            // The pictures are the months with photos, the newest last.
            QCOMPARE(ShelfLibrary::listed(shelf.months(), {"firstDay"}), QString("19700101, 20260101, 20260201, 99991201"));
        });
        // A photo every other month for a hundred years: 1,200 months.
        QVector<SyncRow> rows;
        for (int i = 0; i < 600; ++i)
            rows << row(QString::number(i), QDate(1926, 1, 15).addMonths(2 * i));
        shelfOf(rows, [](chitra::SearchSuggestions &shelf) {
            const QVariantList bars = shelf.bars();
            QVERIFY2(bars.size() <= chitra::SearchSuggestions::kMaxBars && bars.size() > chitra::SearchSuggestions::kMaxBars / 2,
                     qPrintable(QString::number(bars.size())));
            QCOMPARE(bars.first().toMap().value("firstDay").toInt(), 19260101);
            QCOMPARE(bars.last().toMap().value("lastDay").toInt(), 20251130);
            qint64 photos = 0;
            for (int i = 0; i < bars.size(); ++i) {
                photos += bars[i].toMap().value("photos").toLongLong();
                if (i > 0) // one after the other, nothing left out
                    QCOMPARE(QDate::fromString(QString::number(bars[i].toMap().value("firstDay").toInt()), "yyyyMMdd"),
                             QDate::fromString(QString::number(bars[i - 1].toMap().value("lastDay").toInt()), "yyyyMMdd").addDays(1));
            }
            QCOMPARE(photos, 600);
        });
    }

    // Every place with photos is offered, however many there are: one with few photos can be typed and found (#710).
    // #910: a continent or a nation of a country is offered once it is typed, before the towns, and not at rest; its
    // photos are those of its members, also of a state that has all of its country's.
    void groupsAreOfferedAsTheyAreTyped() {
        QTemporaryDir dir;
        chitra::Backend::Options opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("s", QDate(2026, 1, 3), 7, 1);
        QVERIFY(QDir().mkpath(opts.dataDir) && seedICloudCatalog(dbPath, rows));
        QByteArray sql;
        const auto at = [&](int row, const char *lat, const char *lon) {
            sql += QByteArray("UPDATE assets SET latitude = ") + lat + ", longitude = " + lon + " WHERE asset_id = '" + rows[row].id.toUtf8() + "';";
        };
        at(0, "35.68", "139.69"); at(1, "51.89", "0.90"); at(2, "51.89", "0.90"); // Tokyo; Colchester, Essex, twice
        at(3, "48.857", "2.352"); at(4, "45.42", "-75.7");
        QVERIFY(execSql(dbPath, sql));
        chitra::SearchSuggestions shelf({opts.dataDir, opts.cacheDir, false});
        shelf.setNames(placeNames(opts));
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
        QVERIFY2(!ShelfLibrary::listed(shelf.places(), {"label"}).contains("Europe"), qPrintable(ShelfLibrary::listed(shelf.places(), {"label"})));
        QCOMPARE(shelf.towns(), QVariantList());
        const auto typed = [&](const QString &word) {
            shelf.setTyped(word);
            return ShelfLibrary::listed(shelf.towns(), {"label", "photos"});
        };
        QCOMPARE(typed("eur"), QString("Europe 3, Northern Europe 2, Western Europe 1"));
        QCOMPARE(shelf.towns()[0].toMap().value("cover").toString(), thumb(rows[1].id));
        QCOMPARE(typed("ENG"), QString("England 2"));
        QCOMPARE(typed("scot"), QString());
        QCOMPARE(typed("americas"), QString("Americas 1"));
        QCOMPARE(typed("east"), QString("East Asia 1"));
        QCOMPARE(typed("eastern"), QString("East Asia 1")); // as it is also called
        QCOMPARE(typed("eastrn"), QString());
        // Once the towns are counted.
        QTRY_COMPARE_WITH_TIMEOUT(ShelfLibrary::listed(shelf.guesses(), {"label", "guess"}), QString("East Asia eastern"), kWorkerMs);
        // Not one that every photo of the chips is in.
        using Chip = chitra::SearchChip;
        QTRY_VERIFY_WITH_TIMEOUT(!shelf.isCounting(), kWorkerMs);
        shelf.setChips({Chip{Chip::Date, "", "", {}, rows[1].localDay, rows[1].localDay}});
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
        QCOMPARE(typed("eng"), QString());
        // Nor with a place chosen.
        shelf.setChips({Chip{Chip::Place, "Japan", "", {"Japan"}, 0, 0, chitra::Regions().find("Japan").value(0)}});
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
        QCOMPARE(typed("eur"), QString());
    }

    // #910: a word that begins no name offers the closest ones, and never beside one that it begins.
    void misspelledNamesAreGuessed() {
        ShelfLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 40, kWorkerMs);
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("catalog.db"),
                        "UPDATE people SET full_name = 'Marianne Tokarev' WHERE person_id = 'p1';"));
        chitra::TownNames *towns = backend.townNames();
        QSignalSpy wereNamed(towns, &chitra::TownNames::changed);
        towns->setDelay(0);
        towns->consider();
        QTRY_VERIFY_WITH_TIMEOUT(wereNamed.count() == 1 && towns->isIdle(), kWorkerMs);
        backend.search()->catalogChanged();
        chitra::SearchSuggestions *shelf = backend.search()->suggestions();
        chitra::NamedPerson marianne;
        marianne.id = "p1";
        marianne.name = "Marianne Tokarev";
        shelf->setNamed({marianne});
        shelf->setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting() && !shelf->places().isEmpty(), kWorkerMs);
        const auto guesses = [&](const QString &word) {
            shelf->setTyped(word);
            // The towns, then the photos near others, each counted once the last count's answer is taken.
            for (int i = 0; i < 3; ++i) {
                if (!QTest::qWaitFor([&] { return !shelf->isCounting(); }, kWorkerMs))
                    return QString("still counting");
                QCoreApplication::processEvents();
            }
            return ShelfLibrary::listed(shelf->guesses(), {"kind", "label", "guess"});
        };
        QVERIFY2(guesses("ottwa").startsWith("place Ottawa ottawa"), qPrintable(guesses("ottwa")));
        QCOMPARE(guesses("canda"), QString("place Canada canada"));
        QVERIFY(guesses("mariane").startsWith("person")); // "marianne", unfinished: a letter is missing
        QCOMPARE(guesses("marian"), QString()); // the beginning of one
        QCOMPARE(guesses("ott"), QString());
        QCOMPARE(guesses("ottawa"), QString());
        QCOMPARE(guesses("otx"), QString()); // too short
        for (const char *no : {"ottwa1", "ottwa,", "ott,"})
            QCOMPARE(guesses(no), QString());
        QCOMPARE(guesses("qwertz"), QString());
        QVERIFY(shelf->guesses().size() <= chitra::SearchSuggestions::kMaxGuesses);
        shelf->setTyped("canda");
        QVERIFY(shelf->towns().isEmpty()); // no match: nothing is searched for by itself
        const int canada = shelf->guesses().value(0).toMap().value("id").toInt();
        QVERIFY(backend.search()->pickPlace(canada, ""));
        QVERIFY(searchEnds(backend.search()));
        QCOMPARE(library.shown(backend), QString("5 6 7 8 9"));
    }

    void everyPlaceIsOffered() {
        QTemporaryDir dir;
        chitra::Backend::Options opts = backendOptions(dir);
        // The capitals of 48 states of the United States, a photo in each, and two photos without a place.
        static const double kCapitals[][2] = {
            {32.38, -86.30}, {33.45, -112.07}, {34.75, -92.29}, {38.58, -121.49}, {39.74, -104.99}, {41.76, -72.68},
            {39.16, -75.52}, {30.44, -84.28}, {33.75, -84.39}, {43.62, -116.20}, {39.80, -89.64}, {39.77, -86.16},
            {41.59, -93.62}, {39.05, -95.68}, {38.20, -84.87}, {30.45, -91.15}, {44.31, -69.78}, {38.98, -76.50},
            {42.36, -71.06}, {42.73, -84.56}, {44.95, -93.09}, {32.30, -90.18}, {38.58, -92.17}, {46.59, -112.04},
            {40.81, -96.70}, {39.16, -119.77}, {43.21, -71.54}, {40.22, -74.76}, {35.69, -105.94}, {42.65, -73.76},
            {35.78, -78.64}, {46.81, -100.78}, {39.96, -83.00}, {35.47, -97.52}, {44.94, -123.04}, {40.27, -76.88},
            {41.82, -71.41}, {34.00, -81.03}, {44.37, -100.35}, {36.16, -86.78}, {30.27, -97.74}, {40.76, -111.89},
            {44.26, -72.58}, {37.54, -77.43}, {47.04, -122.90}, {38.35, -81.63}, {43.07, -89.40}, {41.14, -104.82}};
        const QVector<SyncRow> rows = syncRows("s", QDate(2026, 1, 3), 50, 1);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir) && seedICloudCatalog(dbPath, rows));
        QByteArray sql;
        for (int i = 0; i < 48; ++i)
            sql += "UPDATE assets SET latitude = " + QByteArray::number(kCapitals[i][0]) + ", longitude = " + QByteArray::number(kCapitals[i][1])
                + " WHERE asset_id = '" + rows[i].id.toUtf8() + "';";
        QVERIFY(execSql(dbPath, sql));
        chitra::SearchSuggestions shelf({opts.dataDir, opts.cacheDir, false});
        shelf.setNames(placeNames(opts));
        shelf.setActive(true);
        QTRY_VERIFY_WITH_TIMEOUT(shelf.isReady() && !shelf.isCounting(), kWorkerMs);
        QVERIFY2(shelf.places().size() > 40, qPrintable(ShelfLibrary::listed(shelf.places(), {"label"})));
        QVERIFY(ShelfLibrary::listed(shelf.places(), {"label"}).contains("Wyoming"));
    }
};

CHITRA_TEST_CLASS(SearchShelfTests)

#include "chitra_tests_searchshelf.moc"
