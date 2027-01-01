// Core tests: cli. Run with `chitra_tests CliTests [testFunction...]`.
#include "chitra_test_support.h"
#include "detached.h"
#include "search_worker.h"
#include "townnames.h"

#include <sys/file.h>

class CliTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void cliRecognizesHeadlessCommands() {
        char prog[] = "chitra";
        char probe[] = "probe";
        char help[] = "--help";
        char ver[] = "--version";

        char *guiArgs[] = {prog};
        QVERIFY(!cli::isCliInvocation(1, guiArgs));

        char *probeArgs[] = {prog, probe};
        QVERIFY(cli::isCliInvocation(2, probeArgs));

        char *helpArgs[] = {prog, help};
        QVERIFY(cli::isCliInvocation(2, helpArgs));

        char *verArgs[] = {prog, ver};
        QVERIFY(cli::isCliInvocation(2, verArgs));

        char config[] = "config";
        char *configArgs[] = {prog, config};
        QVERIFY(cli::isCliInvocation(2, configArgs));

        // Window flags (#178), not unknown options.
        char demo[] = "--demo";
        char signIn[] = "--sign-in";
        char *demoArgs[] = {prog, demo};
        QVERIFY(!cli::isCliInvocation(2, demoArgs));
        char *signInArgs[] = {prog, signIn};
        QVERIFY(!cli::isCliInvocation(2, signInArgs));

        for (const char *name : {"search", "info", "albums", "people", "stats", "index", "export", "show"}) {
            QByteArray command(name);
            char *args[] = {prog, command.data()};
            QVERIFY2(cli::isCliInvocation(2, args), name);
        }
        // Files to upload, even ones that share a command's name, and URLs.
        QTemporaryDir dir;
        const QString before = QDir::currentPath();
        const auto back = qScopeGuard([&] { QDir::setCurrent(before); });
        QVERIFY(QDir::setCurrent(dir.path()));
        for (const char *name : {"search", "info.jpg", "børn 1.jpg"}) {
            QFile file(QString::fromUtf8(name));
            QVERIFY(file.open(QIODevice::WriteOnly));
        }
        for (const QByteArray &name : {QByteArray("./search"), dir.filePath("search").toLocal8Bit(), QByteArray("info.jpg"),
                                       QByteArray("børn 1.jpg"), QByteArray("."), QByteArray("chitra:show/icloud%7Ca1"),
                                       QByteArray("file:///nowhere/a.jpg")}) {
            QByteArray path(name);
            char *args[] = {prog, path.data()};
            QVERIFY2(!cli::isCliInvocation(2, args), name.constData());
        }
        // A mistyped command or file name is reported, not dropped with a window opened (#674).
        for (const char *name : {"indx", "open", "./export", "missing.jpg"}) {
            QByteArray word(name);
            char *args[] = {prog, word.data()};
            QVERIFY2(cli::isCliInvocation(2, args), name);
        }
        char empty[] = "";
        char *emptyArgs[] = {prog, empty};
        QVERIFY(!cli::isCliInvocation(2, emptyArgs));
    }

    void cliSearchFiltersAndPaging() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const cliq::Filters &filters, cliq::Page page = {}) {
            QString failure;
            const QJsonObject result = catalog.search(filters, page, &failure);
            if (!failure.isEmpty())
                qWarning("%s", qPrintable(failure));
            return result;
        };
        const auto ids = [&](const std::function<void(cliq::Filters &)> &set) {
            cliq::Filters filters;
            set(filters);
            return cliIds(find(filters));
        };

        const QStringList everything{"a2", "a1", "a3", "a4", "east", "west"};
        QCOMPARE(ids([](auto &) {}), everything);

        // Dates are the photo's own day: a1 was taken on 9 March UTC.
        QCOMPARE(ids([](auto &f) { f.from = QDate(2024, 3, 10); }), (QStringList{"a2", "a1"}));
        QCOMPARE(ids([](auto &f) { f.to = QDate(2024, 3, 9); }), (QStringList{"a3", "a4", "east", "west"}));
        QCOMPARE(ids([](auto &f) { f.from = QDate(2023, 7, 1); f.to = QDate(2024, 3, 10); }),
                 (QStringList{"a1", "a3"}));

        QCOMPARE(ids([](auto &f) { f.favorite = true; }), (QStringList{"a1", "a3"}));
        QCOMPARE(ids([](auto &f) { f.kind = "video"; }), QStringList{"a2"});
        QCOMPARE(ids([](auto &f) { f.kind = "videos"; }), QStringList{"a2"});
        QCOMPARE(ids([](auto &f) { f.kind = "photo"; }), (QStringList{"a1", "a3", "a4", "east", "west"}));
        QCOMPARE(ids([](auto &f) { f.kind = "screenshot"; }), QStringList{"a3"});
        QCOMPARE(ids([](auto &f) { f.kind = "panorama"; }), QStringList{"a4"});

        QCOMPARE(ids([](auto &f) { f.camera = "iphone 15"; }), (QStringList{"a1", "a3"}));
        QCOMPARE(ids([](auto &f) { f.camera = "apple iphone"; }), (QStringList{"a1", "a3"}));
        QCOMPARE(ids([](auto &f) { f.camera = "leica"; }), QStringList());
        QCOMPARE(ids([](auto &f) { f.lens = "35MM"; }), QStringList{"a2"});
        QCOMPARE(ids([](auto &f) { f.camera = "apple"; f.lens = "back"; }), QStringList{"a1"});

        // #929: a whole name or all but its ending, in any case; never a hidden or deleted photo.
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE masters SET filename = 'IMG_3.PNG' WHERE master_id IN ('m-east', 'm-hidden', 'm-deleted');"
                        "UPDATE masters SET filename = 'IMG_34.PNG' WHERE master_id = 'm-west';"));
        for (const char *name : {"img_3", "IMG_3.png"})
            QCOMPARE(ids([&](auto &f) { f.fileNames = {name}; }), (QStringList{"a3", "east"}));
        QCOMPARE(ids([](auto &f) { f.fileNames = {"IMG_3", "img_4.jpg"}; }), (QStringList{"a3", "a4", "east"}));
        QCOMPARE(ids([](auto &f) { f.fileNames = {"IMG_3"}; f.camera = "apple"; f.places = {"Versailles"}; }), QStringList{"a3"});
        QCOMPARE(ids([](auto &f) { f.fileNames = {"IMG_2", "IMG_3"}; f.album = "Trip"; }), QStringList{"a2"});
        for (const char *name : {"MG_3", "IMG_3.P", "IMG%3", "IMG_3.PNG.PNG"})
            QCOMPARE(ids([&](auto &f) { f.fileNames = {name}; }), QStringList());

        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{48.857, 2.352}; f.radiusKm = 5; }), QStringList{"a1"});
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{48.857, 2.352}; }), (QStringList{"a1", "a3"}));
        // The very edge of the circle, 24.99 km away in each direction; 25.01 km is outside.
        for (const double lat : {0.0, 60.0, 84.0}) {
            const double dLat = 24.99 / 6371.0 * 180.0 / M_PI;
            const double dLon = 2 * std::asin(std::sin(24.99 / 6371.0 / 2) / std::cos(lat * M_PI / 180.0)) * 180.0 / M_PI;
            for (const QPointF off : {QPointF(0, dLat), QPointF(0, -dLat), QPointF(dLon, 0), QPointF(-dLon, 0)}) {
                QVERIFY(execSql(dir.filePath("catalog.db"),
                                QStringLiteral("UPDATE assets SET latitude=%1, longitude=%2 WHERE asset_id='a4'")
                                    .arg(lat + off.y(), 0, 'f', 9).arg(20 + off.x(), 0, 'f', 9).toUtf8()));
                QCOMPARE(ids([&](auto &f) { f.near = cliq::LatLon{lat, 20}; f.radiusKm = 25; }), QStringList{"a4"});
                QCOMPARE(ids([&](auto &f) { f.near = cliq::LatLon{lat, 20}; f.radiusKm = 24.98; }), QStringList());
            }
        }
        // The easternmost point of a circle is nearer the pole than its center.
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE assets SET latitude=89.0, longitude=109.0 WHERE asset_id='a4'"));
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{88.0, 20}; f.radiusKm = 249; }), QStringList{"a4"});
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE assets SET latitude=NULL, longitude=NULL WHERE asset_id='a4'"));
        // Inside the bounding box, outside the circle.
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{48.957, 2.502}; f.radiusKm = 14; }), QStringList());
        QCOMPARE(ids([](auto &f) { f.near = cliq::LatLon{-17.0, 180.0}; }), (QStringList{"east", "west"}));
        // Paris is a département of its own, so Versailles isn't in it.
        QCOMPARE(ids([](auto &f) { f.places = {"Paris"}; }), QStringList{"a1"});
        QCOMPARE(ids([](auto &f) { f.places = {"London"}; }), QStringList{"a2"});

        QCOMPARE(ids([](auto &f) { f.library = chitra::Library::Personal; }),
                 (QStringList{"a2", "a1", "a4", "east", "west"}));
        QCOMPARE(ids([](auto &f) { f.library = chitra::Library::Shared; }), QStringList{"a3"});

        // All together.
        cliq::Filters all;
        all.from = QDate(2023, 1, 1);
        all.to = QDate(2024, 12, 31);
        all.kind = "photo";
        all.favorite = true;
        all.camera = "apple";
        all.lens = "pro";
        all.places = {"Paris"};
        all.album = "Trip";
        QCOMPARE(cliIds(find(all)), QStringList{"a1"});

        cliq::Page page;
        page.limit = 2;
        page.offset = 1;
        QJsonObject result = find({}, page);
        QCOMPARE(cliIds(result), (QStringList{"a1", "a3"}));
        QCOMPARE(result.value("total").toInt(), 6);
        QCOMPARE(result.value("limit").toInt(), 2);
        QCOMPARE(result.value("offset").toInt(), 1);
        page.offset = 6;
        result = find({}, page);
        QCOMPARE(cliIds(result), QStringList());
        QCOMPARE(result.value("total").toInt(), 6);

        const QJsonObject a1 = find({}, cliq::Page{1, 1, false}).value("assets").toArray().first().toObject();
        QCOMPARE(a1.value("captured").toString(), QStringLiteral("2024-03-10T05:00:00+09:00"));
        QCOMPARE(a1.value("kind").toArray(), QJsonArray{"photo"});
        QCOMPARE(a1.value("place").toString(), QStringLiteral("Paris"));
        QVERIFY(!a1.contains("latitude") && !a1.contains("longitude") && !a1.contains("duration_s"));
        const QJsonObject a2 = find({}, cliq::Page{1, 0, true}).value("assets").toArray().first().toObject();
        QCOMPARE(a2.value("duration_s").toDouble(), 12.5);
        QCOMPARE(a2.value("latitude").toDouble(), 51.507);

        // Half a location is none.
        QVERIFY(execSql(dir.filePath("catalog.db"), "UPDATE assets SET longitude=NULL WHERE asset_id IN ('a2', 'west')"));
        QCOMPARE(ids([](auto &f) { f.noLocation = true; }), (QStringList{"a2", "a4", "west"}));
        QCOMPARE(ids([](auto &f) { f.noLocation = true; f.from = QDate(2022, 1, 1); }), (QStringList{"a2", "a4"}));
        QCOMPARE(ids([](auto &f) { f.noLocation = true; f.kind = "photo"; }), (QStringList{"a4", "west"}));
        cliq::Filters unlocated;
        unlocated.noLocation = true;
        unlocated.to = QDate(2022, 12, 31);
        QCOMPARE(cliGroups(catalog.stats(cliq::StatsBy::Year, unlocated, &error)), (QStringList{"2021:1:0", "2022:1:0"}));

        cliq::Filters unknown;
        unknown.places = {"Zzyzxqq"};
        QVERIFY(catalog.search(unknown, {}, &error).isEmpty());
        QVERIFY2(error.contains("Zzyzxqq"), qPrintable(error));
    }

    // The real outlines against well-known places.
    void regionsAtLandmarks_data() {
        QTest::addColumn<double>("lat");
        QTest::addColumn<double>("lon");
        QTest::addColumn<QString>("where"); // "country/state", "country" (any state) or ""
        const auto row = [](const char *name, double lat, double lon, const char *where) {
            QTest::newRow(name) << lat << lon << QString::fromUtf8(where);
        };
        row("Eiffel Tower", 48.8584, 2.2945, "France/Paris");
        row("Geneva", 46.2044, 6.1432, "Switzerland/Geneva");
        row("Annemasse", 46.1934, 6.2342, "France");
        row("Strasbourg cathedral", 48.5819, 7.7510, "France");
        row("Kehl town hall", 48.5740, 7.8150, "Germany");
        // Natural Earth draws the Vatican as a token 100 m wide, just north of the basilica.
        row("Vatican", 41.9032, 12.4534, "Vatican");
        row("Colosseum", 41.8902, 12.4922, "Italy");
        row("San Marino", 43.9356, 12.4473, "San Marino");
        row("Monaco casino", 43.7392, 7.4273, "Monaco");
        row("Nice", 43.7009, 7.2683, "France");
        row("Maseru", -29.3100, 27.4800, "Lesotho");
        row("Thabana Ntlenyana", -29.4670, 29.2680, "Lesotho");
        row("Bloemfontein", -29.1183, 26.2249, "South Africa/Free State");
        row("Iolani Palace", 21.3067, -157.8588, "United States/Hawaii");
        row("Anchorage", 61.2176, -149.8997, "United States/Alaska");
        row("Attu Island", 52.9000, 172.9000, "United States/Alaska");
        row("Anadyr", 64.7337, 177.4968, "Russia");
        row("Uelen", 66.1590, -169.8090, "Russia");
        row("Male", 4.1755, 73.5093, "Maldives");
        row("Suva", -18.1416, 178.4419, "Fiji");
        row("Taveuni, east of 180", -16.8500, -179.9700, "Fiji");
        row("Pitcairn", -25.0667, -130.1000, "Pitcairn Is.");
        row("Nauru", -0.5228, 166.9315, "Nauru");
        row("Kansas City, Missouri", 39.0997, -94.5786, "United States/Missouri");
        row("Kansas City, Kansas", 39.1141, -94.6275, "United States/Kansas");
        row("White House", 38.8977, -77.0365, "United States/District of Columbia");
        row("Space Needle", 47.6205, -122.3493, "United States/Washington");
        row("Taj Mahal", 27.1751, 78.0421, "India/Uttar Pradesh");
        row("Golden Temple", 31.6200, 74.8765, "India/Punjab");
        row("Badshahi Mosque", 31.5881, 74.3107, "Pakistan/Punjab");
        row("Tbilisi", 41.7151, 44.8271, "Georgia/Tbilisi");
        row("Santa Monica Pier", 34.0082, -118.4998, "United States/California");
        row("700 m off Nice", 43.6880, 7.2683, "France");
        row("5 km off Miami Beach", 25.7900, -80.0800, "United States/Florida");
        row("South Pole", -90.0, 0.0, "Antarctica");
        row("Mid-Pacific", -45.0, -130.0, "");
        row("Mid-Atlantic", 30.0, -40.0, "");
        row("60 km off Nice", 43.1500, 7.4000, "");
        row("Null Island", 0.0, 0.0, "");
        row("North Pole", 90.0, 0.0, "");
        row("no such latitude", 91.0, 0.0, "");
        row("not a number", qQNaN(), 0.0, "");
    }

    void regionsAtLandmarks() {
        QFETCH(double, lat);
        QFETCH(double, lon);
        QFETCH(QString, where);
        static chitra::Regions regions;
        const chitra::Regions::Location at = regions.at(lat, lon);
        const QString country = regions.region(at.country).name, state = regions.region(at.state).name;
        QCOMPARE(where.contains('/') ? country + '/' + state : country, where);
        for (const int id : {at.country, at.state}) {
            if (id < 0)
                continue;
            QVERIFY(regions.contains(id, lat, lon));
            // The SQL prefilter must never lose a photo the outline accepts.
            const QVector<chitra::Regions::Box> boxes = regions.boxes(id);
            QVERIFY(std::any_of(boxes.begin(), boxes.end(), [&](const chitra::Regions::Box &b) {
                return lat >= b.south && lat <= b.north && lon >= b.west && lon <= b.east;
            }));
        }
        QVERIFY(!regions.contains(regions.find("Portugal").value(0), lat, lon));
        QVERIFY(!regions.contains(-1, lat, lon));
    }

    void regionsFileAndNames() {
        chitra::Regions regions;
        QVERIFY(!regions.isLoaded()); // nothing is read until the first question
        const auto named = [&](const QString &name) {
            QStringList out;
            for (const int id : regions.find(name)) {
                const chitra::Regions::Region r = regions.region(id);
                out << (r.isState() ? r.name + '/' + regions.region(r.country).name : r.isGroup() ? r.name + '*' : r.name);
            }
            return out;
        };
        QCOMPARE(named("united states"), QStringList{"United States"});
        QVERIFY(regions.isLoaded());
        QCOMPARE(named("USA"), QStringList{"United States"});
        QCOMPARE(named(" India "), QStringList{"India"});
        QCOMPARE(named("Dominican Republic"), QStringList{"Dominican Rep."});
        QCOMPARE(named("cote d'ivoire"), QStringList{QString::fromUtf8("Côte d'Ivoire")});
        QCOMPARE(named("Georgia"), (QStringList{"Georgia", "Georgia/United States"}));
        QCOMPARE(named("Georgia, United States"), QStringList{"Georgia/United States"});
        QCOMPARE(named("Punjab"), (QStringList{"Punjab/Pakistan", "Punjab/India"}));
        QCOMPARE(named("punjab,india"), QStringList{"Punjab/India"});
        QCOMPARE(named("Washington, D.C."), QStringList{"District of Columbia/United States"});
        // Without accents, and whichever sign stands between the words.
        QCOMPARE(named("COTE D\u2019IVOIRE"), QStringList{QString::fromUtf8("Côte d'Ivoire")});
        QCOMPARE(named("timor leste"), QStringList{"Timor-Leste"});
        QCOMPARE(named("europe"), QStringList{"Europe*"});
        QCOMPARE(named("South-Eastern Asia"), QStringList{"Southeast Asia*"});
        QCOMPARE(named("southeast asia"), QStringList{"Southeast Asia*"});
        QCOMPARE(named("the americas"), QStringList{"Americas*"});
        QCOMPARE(named("america"), (QStringList{"United States", "Americas*"}));
        QCOMPARE(named("England, United Kingdom"), QStringList()); // no state
        for (const char *none : {"", ",", "Fran", "Georgia, France", "Zzyzxqq"})
            QCOMPARE(named(none), QStringList());

        int countries = 0;
        for (int id = 0; id < regions.count(); ++id) {
            countries += regions.region(id).isCountry();
            // One id owns no outline only if the build dropped it: the two disputed areas
            // Natural Earth also gives to a neighbor's state.
            if (regions.boxes(id).isEmpty())
                QVERIFY2(QStringList({"Cyprus U.N. Buffer Zone", "Bir Tawil"}).contains(regions.region(id).name),
                         qPrintable(regions.region(id).name));
        }
        QCOMPARE(countries, 258);
        QVERIFY(regions.count() > 4500);

        // The map's own labels name countries this file knows.
        chitra::Basemap basemap;
        for (const char *name : {"France", "United States", "Dem. Rep. Congo", "Czechia", "Faeroe Is."}) {
            const QVariantMap hit = basemap.searchPlaces(name, 1).value(0).toMap();
            QCOMPARE(named(hit.value("name").toString()), QStringList{name});
        }
    }

    // The groups of the file (#910): each has members, a name that no country or state is shown by, and a place on the map.
    void regionGroups() {
        chitra::Regions regions;
        const QVector<int> groups = regions.groups();
        QVERIFY(groups.size() > 30);
        QSet<QString> shown;
        for (int id = 0; id < groups.first(); ++id)
            shown.insert(regions.region(id).searchNames.value(0));
        for (const int id : groups) {
            const chitra::Regions::Region region = regions.region(id);
            const chitra::Regions::Group group = regions.group(id);
            QVERIFY2(region.isGroup() && !region.isCountry() && !region.isState(), qPrintable(region.name));
            QVERIFY2(group.members.size() >= 2, qPrintable(region.name));
            QVERIFY(std::is_sorted(group.members.cbegin(), group.members.cend()) && group.members.last() < groups.first());
            QSet<int> countries;
            for (const int member : group.members) {
                QVERIFY2(!regions.region(member).name.isEmpty(), qPrintable(region.name));
                countries.insert(regions.region(member).country);
            }
            QCOMPARE(countries.size(), 1); // all countries (-1), or all states of one
            for (const QString &name : region.searchNames)
                QVERIFY2(!shown.contains(name), qPrintable(name));
            QCOMPARE(regions.byKey(regions.key(id)), id);
            QVERIFY(std::abs(group.lat) < 75 && std::abs(group.lon) <= 180 && group.zoom >= 2.5 && group.zoom <= 7);
            QVERIFY(!regions.boxes(id).isEmpty());
        }
        QVERIFY(regions.group(0).members.isEmpty() && regions.group(regions.count()).members.isEmpty());

        const auto holds = [&](const char *name, double lat, double lon) {
            const int id = regions.find(name).value(0, -1);
            const bool in = regions.contains(id, lat, lon);
            const auto boxes = regions.boxes(id);
            const bool boxed = std::any_of(boxes.begin(), boxes.end(), [&](const chitra::Regions::Box &b) {
                return lat >= b.south && lat <= b.north && lon >= b.west && lon <= b.east;
            });
            return in && boxed ? 1 : in ? -1 : 0;
        };
        QCOMPARE(holds("Europe", 48.857, 2.352), 1);
        QCOMPARE(holds("Europe", 51.507, -0.128), 1);
        QCOMPARE(holds("Europe", 47.377, 8.541), 1);
        QCOMPARE(holds("Europe", 40.713, -74.006), 0);
        QCOMPARE(holds("Europe", 41.013, 28.955), 0); // Istanbul: the source has Turkey in Asia
        QCOMPARE(holds("Asia", 41.013, 28.955), 1);
        QCOMPARE(holds("England", 51.507, -0.128), 1);
        QCOMPARE(holds("England", 55.953, -3.188), 0);
        QCOMPARE(holds("Scotland", 55.953, -3.188), 1);
        QCOMPARE(holds("Oceania", -17.713, 178.065), 1); // Fiji, on both sides of the date line
        QCOMPARE(holds("Oceania", -16.85, -179.97), 1);
        QCOMPARE(holds("Americas", 40.713, -74.006), 1);
        QCOMPARE(holds("Europe", -45.0, -30.0), 0); // in no country
    }

    void regionsDamagedFile() {
        QTemporaryDir dir;
        QFile source(":/regions/world.crg");
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QByteArray good = source.readAll();
        const QByteArray raw = qUncompress(good.mid(4));
        const auto loads = [&](const QByteArray &bytes) {
            QFile file(dir.filePath("test.crg"));
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
                return true;
            file.close();
            chitra::Regions regions(file.fileName());
            return regions.ensureLoaded() || regions.at(48.8584, 2.2945).country >= 0
                || !regions.find("France").isEmpty();
        };
        QVERIFY(loads(good));
        QVERIFY(!loads({}));
        QVERIFY(!loads("CRG1" + good.mid(4)));
        QVERIFY(!loads(good.left(good.size() / 2)));
        for (const qsizetype size : {qsizetype(0), qsizetype(1), qsizetype(5000), raw.size() / 2, raw.size() - 1})
            QVERIFY(!loads("CRG2" + qCompress(raw.left(size))));
        QVERIFY(!loads("CRG2" + qCompress(QByteArray(1000, char(0xFF)))));
        chitra::Regions missing(dir.filePath("none.crg"));
        QCOMPARE(missing.at(48.8584, 2.2945).country, -1);
    }

    // #910: one way to compare names.
    void namesAreFoldedAlike() {
        using chitra::fold;
        using chitra::placeKey;
        for (const auto &[name, folded] : {std::pair{"ZÜRICH", "zurich"}, {"Tromsø", "tromso"}, {"Łódź", "lodz"}, {"Straße", "strasse"},
                                           {"Þórshöfn", "thorshofn"}, {"Diyarbakır", "diyarbakir"}, {"İzmir", "izmir"}, {"Bærum", "baerum"},
                                           {"Le Fœil", "le foeil"}, {"Đà Nẵng", "da nang"}, {"Għarb", "gharb"}, {"Līhuʻe", "lihu'e"},
                                           {"Αθήνα", "αθηνα"}, {"Йошкар", "иошкар"}, {"  Coeur   d’Alene ", "coeur d'alene"}})
            QCOMPARE(fold(QString::fromUtf8(name)), QString::fromUtf8(folded));
        // Marks that make another word stay: a voiced sound, a vowel sign.
        QVERIFY(fold(QString::fromUtf8("が")) != fold(QString::fromUtf8("か")));
        QVERIFY(placeKey(QString::fromUtf8("की")) != placeKey(QString::fromUtf8("क")));
        for (const char *name : {"Saint-Tropez", "saint tropez", "Saint‑Tropez"})
            QCOMPARE(placeKey(QString::fromUtf8(name)), QString("saint tropez"));
        QCOMPARE(placeKey("- ' -"), QString());

        // Every town of the map, as its bytes are compared, is as fold() has it.
        chitra::Basemap basemap;
        chitra::FoldBuffer buffer;
        int others = 0;
        QStringList wrong;
        basemap.eachTown([&](QByteArrayView name, double, double, double) {
            const QByteArrayView label = chitra::foldedLabel(name, buffer);
            if (label.data() == name.data() && !name.contains('`'))
                return; // ASCII
            ++others;
            if (label.toByteArray().toLower().simplified() != fold(QString::fromUtf8(name)).toUtf8() && !name.contains('`'))
                wrong << QString::fromUtf8(name);
        });
        QVERIFY(others > 40000);
        QVERIFY2(wrong.isEmpty(), qPrintable(wrong.mid(0, 20).join('|')));

        const auto score = [&](const char *name, const char *typed) {
            return chitra::labelScore(chitra::foldedLabel(name, buffer), placeKey(QString::fromUtf8(typed)).toUtf8());
        };
        QCOMPARE(score("Zürich", "zurich"), 0);
        QCOMPARE(score("Zürich", "zur"), 1);
        QCOMPARE(score("Lake Zurich", "zürich"), 2);
        QCOMPARE(score("Zürich", "zurichs"), -1);
        for (const char *typed : {"coeur d'alene", "Coeur d’Alene", "coeur d alene", "coeur dalene"})
            QCOMPARE(score("Coeur d'Alene", typed), 0);
        QCOMPARE(score("Līhuʻe", "lihue"), 0);
        QCOMPARE(score("‘Ewa Gentry", "ewa"), 1);
        QCOMPARE(score("Rabat - Salé - Zemmour", "rabat-sale-zem"), 1);
        QCOMPARE(score("San Jose", "sanjose"), -1);
        QCOMPARE(score("Paris", ""), -1);
    }

    void typosAreFewAndCounted() {
        const auto typos = [](const QString &typed, const QString &name) {
            return chitra::typosIn(typed, name, chitra::typosAllowed(typed.size()));
        };
        QCOMPARE(typos("solvang", "solvang"), 0);
        QCOMPARE(typos("solvng", "solvang"), 1);
        QCOMPARE(typos("slovang", "solvang"), 1);
        QCOMPARE(typos("oslvang", "solvang"), 1); // the first two swapped
        QCOMPARE(typos("zolvang", "solvang"), -1); // the first is another
        QCOMPARE(typos("solxxng", "solvang"), -1); // two, in seven
        QCOMPARE(typos("barcelna", "barcelona"), 1);
        QCOMPARE(typos("bracelna", "barcelona"), 2);
        QCOMPARE(typos("swizer", "switzerland"), 1); // not finished
        QCOMPARE(typos("fransico", "francisco bay"), 2);
        QCOMPARE(typos("sol", "sil"), -1); // too short to guess
        QCOMPARE(typos("solvang", "so"), -1);
        QCOMPARE(typos("solvang", ""), -1);
        QCOMPARE(typos(QString(60, 'a'), QString(60, 'a')), -1); // no name is that long
        const auto near = chitra::nearWord(u"san francisco", "fransisco");
        QVERIFY(near && near->typos == 1);
        QCOMPARE(near->word, QString("francisco"));
        QVERIFY(!chitra::nearWord(u"san francisco", "ancisco"));
    }

    void placesAreFoundWithoutAccentsAndGuessed() {
        chitra::Basemap basemap;
        const auto first = [&](const char *query) {
            const QVariantMap hit = basemap.searchPlaces(QString::fromUtf8(query)).value(0).toMap();
            return hit.value("name").toString() + ' ' + QString::number(std::round(hit.value("lat").toDouble()));
        };
        for (const char *query : {"zurich", "zürich", "ZURICH", "Zurich "})
            QCOMPARE(first(query), QString::fromUtf8("Zürich 47"));
        QCOMPARE(basemap.searchPlaces("zurich").last().toMap().value("name").toString(), QString("Lake Zurich"));
        QCOMPARE(first("tromso"), QString::fromUtf8("Tromsø 70"));
        QCOMPARE(first("Tromsø"), QString::fromUtf8("Tromsø 70"));
        QCOMPARE(first("sao paulo"), QString::fromUtf8("São Paulo -24"));
        QCOMPARE(first("lodz"), QString::fromUtf8("Łódź 52"));
        QCOMPARE(first("saint tropez"), QString("Saint-Tropez 43"));
        QCOMPARE(basemap.findTown("saint tropez").value("name").toString(), QString("Saint-Tropez"));

        const auto guessed = [&](const char *query) {
            QStringList names;
            for (const QVariant &hit : basemap.guessPlaces(query))
                names << hit.toMap().value("name").toString();
            return names;
        };
        QVERIFY(basemap.searchPlaces("solvng").isEmpty());
        QVERIFY2(guessed("solvng").contains("Solvang"), qPrintable(guessed("solvng").join('|')));
        QCOMPARE(guessed("swizerland"), QStringList{"Switzerland"});
        QCOMPARE(guessed("barcelna").value(0), QString("Barcelona"));
        QCOMPARE(guessed("zuerich").value(0), QString::fromUtf8("Zürich"));
        QCOMPARE(guessed("san fransico").value(0), QString("San Francisco"));
        QVERIFY(guessed("slv").isEmpty());
        QVERIFY(guessed("solvng").size() <= 5);
    }

    void placeNamesMatchWhole() {
        using chitra::PlaceMatch;
        chitra::Basemap basemap;
        const auto found = [&](const char *name, PlaceMatch match) {
            return basemap.findPlace(QString::fromUtf8(name), match).value("name").toString();
        };
        QCOMPARE(found("tokyo", PlaceMatch::Whole), QStringLiteral("Tokyo"));
        QCOMPARE(found("Sao Paulo", PlaceMatch::Whole), QString::fromUtf8("São Paulo"));
        QCOMPARE(found("United Sta", PlaceMatch::Whole), QString());
        QCOMPARE(found("United Sta", PlaceMatch::Beginning), QStringLiteral("United States"));
        QCOMPARE(found("Rio", PlaceMatch::Beginning), QStringLiteral("Rio de Janeiro"));
        // Letters inside a name, or the start of its first word, are no match.
        for (const char *name : {"NYC", "LA", "SF", "Fran", "okyo", "", " "}) {
            QCOMPARE(found(name, PlaceMatch::Whole), QString());
            QCOMPARE(found(name, PlaceMatch::Beginning), QString());
        }
        // The map's search field lists places while the name is being typed.
        QVERIFY(!basemap.searchPlaces("argen").isEmpty());
        QVERIFY(!basemap.searchPlaces("kyo").isEmpty());
        // Small towns are asked apart, so that one can't stand for a city that goes by its name.
        for (const char *name : {"Bombay", "Catalina", "Solvang"}) {
            QCOMPARE(found(name, PlaceMatch::Whole), QString());
            QCOMPARE(basemap.findTown(name).value("name").toString(), QString(name));
        }
        QCOMPARE(basemap.findTown("Solv"), QVariantMap());
    }

    void placesFileAndNames() {
        using chitra::PlaceMatch;
        chitra::Places places;
        QVERIFY(!places.isLoaded()); // nothing is read until the first question
        const auto city = [&](const char *name) {
            const auto hit = places.findCity(QString::fromUtf8(name), PlaceMatch::Whole);
            return hit ? hit->name : QString();
        };
        QCOMPARE(city("Bombay"), QStringLiteral("Mumbai"));
        QVERIFY(places.isLoaded());
        QCOMPARE(city("bangalore"), QStringLiteral("Bengaluru"));
        QCOMPARE(city("NYC"), QStringLiteral("New York City"));
        QCOMPARE(city("LA"), QStringLiteral("Los Angeles"));
        QCOMPARE(city("SF"), QStringLiteral("San Francisco"));
        QCOMPARE(city("Brooklyn"), QStringLiteral("Brooklyn")); // not on the map: New York is
        QCOMPARE(city("Zzyzxqq"), QString());
        // The same place as the map's label.
        const QVariantMap mumbai = chitra::Basemap().findPlace("Mumbai", PlaceMatch::Whole);
        const auto bombay = places.findCity("Bombay", PlaceMatch::Whole);
        QVERIFY(std::abs(mumbai.value("lat").toDouble() - bombay->lat) < 0.001
                && std::abs(mumbai.value("lon").toDouble() - bombay->lon) < 0.001);

        struct Spot {
            const char *name, *kind, *shown;
            double lat, lon;          // in it
            double outLat, outLon;    // not in it
        };
        for (const Spot &spot : {
                 Spot{"yosemite", "park", "Yosemite National Park", 37.7456, -119.5936, 37.3639, -118.3951}, // Bishop
                 Spot{"Grand Canyon National Park", "park", "Grand Canyon National Park", 36.0579, -112.1431, 35.1983, -111.6513},
                 Spot{"Oahu", "island", "Oahu", 21.3067, -157.8588, 20.7984, -156.3319}, // Maui
                 Spot{"Corsica", "island", "Corsica", 41.9192, 8.7386, 43.7009, 7.2683},
                 Spot{"Taveuni", "island", "Taveuni", -16.85, -179.97, -13.8333, -171.7667}, // across 180
                 Spot{"Lake Tahoe", "lake", "Lake Tahoe", 39.0968, -120.0324, 39.5296, -119.8138}, // Reno
                 Spot{"Malabar Coast", "coast", "Malabar Coast", 11.2588, 75.7804, 13.0827, 80.2707},
             }) {
            const int id = places.findFeature(spot.name, PlaceMatch::Whole);
            QVERIFY2(id >= 0, spot.name);
            QCOMPARE(places.feature(id).kind, QString(spot.kind));
            QCOMPARE(places.feature(id).name, QString(spot.shown));
            QVERIFY2(places.contains(id, spot.lat, spot.lon), spot.name);
            QVERIFY2(!places.contains(id, spot.outLat, spot.outLon), spot.name);
            const auto boxes = places.boxes(id);
            QVERIFY(std::any_of(boxes.begin(), boxes.end(), [&](const chitra::Regions::Box &b) {
                return spot.lat >= b.south && spot.lat <= b.north && spot.lon >= b.west && spot.lon <= b.east;
            }));
        }
        QCOMPARE(places.findFeature("Yosem", PlaceMatch::Beginning), -1);
        QVERIFY(places.findFeature("Yosemite Nat", PlaceMatch::Beginning) >= 0);
        QCOMPARE(places.findFeature("Europe", PlaceMatch::Whole), -1); // its outline leaves out Great Britain
        QVERIFY(!places.contains(-1, 0, 0) && places.boxes(-1).isEmpty() && places.feature(-1).name.isEmpty());

        // A damaged file finds nothing.
        QFile source(":/places/world.cpl");
        QVERIFY(source.open(QIODevice::ReadOnly));
        const QByteArray good = source.readAll(), raw = qUncompress(good.mid(4));
        QTemporaryDir dir;
        const auto loads = [&](const QByteArray &bytes) {
            QFile file(dir.filePath("test.cpl"));
            if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size())
                return true;
            file.close();
            chitra::Places damaged(file.fileName());
            return damaged.ensureLoaded() || damaged.findCity("Bombay", PlaceMatch::Whole).has_value();
        };
        QVERIFY(loads(good));
        QVERIFY(!loads({}));
        QVERIFY(!loads("CPL2" + good.mid(4)));
        for (const qsizetype size : {qsizetype(0), qsizetype(1), qsizetype(5000), raw.size() / 2, raw.size() - 1})
            QVERIFY(!loads("CPL1" + qCompress(raw.left(size))));
    }

    void cliPlaceNamesAndFeatures() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        struct Photo {
            const char *id;
            double lat, lon;
        };
        const Photo photos[] = {
            {"times square", 40.7580, -73.9855}, {"hollywood", 34.0928, -118.3287}, {"golden gate", 37.8199, -122.4783},
            {"gateway of india", 18.9220, 72.8347}, {"cubbon park", 12.9763, 77.5929},
            {"yosemite valley", 37.7456, -119.5936}, {"bishop", 37.3639, -118.3951},
            {"waikiki", 21.2766, -157.8278}, {"maui", 20.7984, -156.3319},
            {"phuket south", 7.7603, 98.3050}, {"krabi", 8.0863, 98.9063},
            {"vientiane", 17.9757, 102.6331}, {"sfax", 34.7406, 10.7603},
            {"solvang", 34.5958, -120.1376},
        };
        QString sql;
        int minute = 60;
        for (const Photo &photo : photos)
            sql += QStringLiteral("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
                                  "latitude, longitude) VALUES ('icloud','%1','PrimarySync','m-%1',%2,20200101,%3,%4);")
                       .arg(photo.id).arg(1577836800000LL + --minute * 60000LL)
                       .arg(photo.lat, 0, 'f', 6).arg(photo.lon, 0, 'f', 6);
        QVERIFY(execSql(dir.filePath("catalog.db"), sql.toUtf8().constData()));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const QString &place) {
            cliq::Filters filters;
            filters.places = {place};
            error.clear();
            return catalog.search(filters, {}, &error);
        };

        QCOMPARE(cliIds(find("NYC")), QStringList{"times square"});
        QCOMPARE(cliIds(find("LA")), QStringList{"hollywood"}); // not Laos
        QCOMPARE(cliIds(find("SF")), QStringList{"golden gate"}); // not Sfax
        QCOMPARE(cliIds(find("San Fran")), QStringList{"golden gate"});
        const QJsonObject bombay = find("Bombay");
        QCOMPARE(cliIds(bombay), QStringList{"gateway of india"});
        QCOMPARE(bombay.value("area")[0].toObject(), (QJsonObject{{"kind", "place"}, {"name", "Mumbai"}, {"radius_km", 25.0}}));
        QCOMPARE(cliIds(find("Mumbai")), cliIds(bombay));
        QCOMPARE(cliIds(find("Bangalore")), QStringList{"cubbon park"});
        // A small town that no photo is named after yet, and that nothing else knows.
        const QJsonObject solvang = find("Solvang");
        QCOMPARE(cliIds(solvang), QStringList{"solvang"});
        QCOMPARE(solvang.value("area")[0].toObject(), (QJsonObject{{"kind", "place"}, {"name", "Solvang"}, {"radius_km", 25.0}}));
        find("Solvan"); // not by the beginning of its name
        QCOMPARE(error, QStringLiteral("no place called \"Solvan\" in the offline map"));

        const QJsonObject yosemite = find("Yosemite");
        QCOMPARE(cliIds(yosemite), QStringList{"yosemite valley"});
        QCOMPARE(yosemite.value("area")[0].toObject(), (QJsonObject{{"kind", "park"}, {"name", "Yosemite National Park"}}));
        QCOMPARE(cliIds(find("Oahu")), QStringList{"waikiki"});
        // The town of Phuket is on the island of that name: all of the island.
        QCOMPARE(find("Phuket Island").value("area")[0].toObject().value("kind").toString(), QStringLiteral("island"));
        QCOMPARE(cliIds(find("Phuket Island")), QStringList{"phuket south"});

        for (const char *none : {"Fran", "Yosem", "ondon", "Zzyzxqq"}) {
            find(none);
            QCOMPARE(error, QStringLiteral("no place called \"%1\" in the offline map").arg(none));
        }
        // An album or another filter narrows an outline too.
        cliq::Filters both;
        both.places = {"Yosemite"};
        both.album = "Trip";
        error.clear();
        QCOMPARE(cliIds(catalog.search(both, {}, &error)), QStringList());
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    // #788: a town the library's photos are named after is those photos, as in the search field; several places are
    // any of them; a city no photo is named after keeps its circle.
    void cliPlaceIsATownOfPhotos() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        struct Photo {
            const char *id;
            double lat, lon;
        };
        // Synthetic spots, newest first.
        const Photo photos[] = {
            {"monterey", 36.600, -121.890}, // by Monterey's point on the map
            {"outskirts", 36.548, -121.860}, // 6.5 km from it, still named after it
            {"salinas", 36.65, -121.70},    // 18 km from Monterey, named after Salinas
            {"santa cruz", 36.97, -122.02}, // a town with the name of an island, and of states elsewhere
            {"yosemite", 37.7459, -119.5936},
            {"cordoba", 37.888, -4.779}, // in Spain, whose province of that name comes after Argentina's
            {"san jose", 37.3382, -121.8863}, // resolvePlace() reads San Jose as this city, before the province
        };
        QString sql;
        int minute = 60;
        for (const Photo &photo : photos)
            sql += QStringLiteral("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
                                  "latitude, longitude) VALUES ('icloud','%1','PrimarySync','m-%1',%2,20250101,%3,%4);")
                       .arg(photo.id).arg(1735689600000LL + --minute * 60000LL)
                       .arg(photo.lat, 0, 'f', 6).arg(photo.lon, 0, 'f', 6);
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(execSql(dbPath, sql.toUtf8().constData()));
        chitra::Basemap basemap;
        QCOMPARE(basemap.nearestTownName(36.548, -121.860), QString("Monterey"));
        QCOMPARE(basemap.nearestTownName(36.65, -121.70), QString("Salinas"));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const QStringList &places, const std::function<void(cliq::Filters &)> &set = {}) {
            cliq::Filters filters;
            filters.places = places;
            if (set)
                set(filters);
            error.clear();
            const QJsonObject found = catalog.search(filters, {}, &error);
            if (!error.isEmpty())
                qWarning("%s", qPrintable(error));
            return found;
        };

        // Before the towns are named, Monterey is a circle around the city.
        QCOMPARE(cliIds(find({"Monterey"})), (QStringList{"monterey", "outskirts", "salinas"}));
        QCOMPARE(cliIds(find({"Monterey"}, [](auto &f) { f.radiusKm = 5; })), QStringList{"monterey"});
        QCOMPARE(find({"Cordoba"}).value("area")[0].toObject().value("country").toString(), QString("Argentina"));
        QVERIFY(chitra::townnames::fill(dbPath, basemap, [] { return false; }).error.isEmpty());

        const QJsonObject monterey = find({"monterey"}); // any case
        QCOMPARE(cliIds(monterey), (QStringList{"monterey", "outskirts"}));
        QCOMPARE(monterey.value("area").toArray(), (QJsonArray{QJsonObject{{"kind", "town"}, {"name", "Monterey"}}}));
        QCOMPARE(cliIds(find({"Monterey"}, [](auto &f) { f.radiusKm = 5; })), (QStringList{"monterey", "outskirts"}));
        // Not an island of that name, nor a state where the library has no photo; but a state with one, as the
        // search field reads them.
        QCOMPARE(cliIds(find({"Santa Cruz"})), QStringList{"santa cruz"});
        const QJsonObject cordoba = find({"Cordoba"});
        QCOMPARE(cliIds(cordoba), QStringList{"cordoba"});
        QCOMPARE(cordoba.value("area")[0].toObject().value("country").toString(), QString("Spain"));
        // The other states of that name are still told, as for any state --place chose.
        QVERIFY(cordoba.value("area")[0].toObject().value("also").toArray().contains(QString::fromUtf8("C\u00f3rdoba, Argentina")));
        QVERIFY(execSql(dbPath, "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, latitude, "
                                "longitude) VALUES ('icloud','cordoba argentina','PrimarySync','m-ca',1735600000000,20241231,-31.42,-64.18);"));
        QVERIFY(chitra::townnames::fill(dbPath, basemap, [] { return false; }).error.isEmpty());
        QCOMPARE(cliIds(find({"Cordoba"})), QStringList{"cordoba argentina"});
        // San Jose is a major city before it is a province elsewhere; but the search field reads a province with a photo
        // before a town, as --place does then.
        QCOMPARE(cliIds(find({"San Jose"})), QStringList{"san jose"});
        QVERIFY(execSql(dbPath, "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, latitude, "
                                "longitude) VALUES ('icloud','costa rica','PrimarySync','m-cr',1735500000000,20241230,9.9333,-84.0833);"));
        QVERIFY(chitra::townnames::fill(dbPath, basemap, [] { return false; }).error.isEmpty());
        const QJsonObject sanJose = find({"San Jose"});
        QCOMPARE(cliIds(sanJose), QStringList{"costa rica"});
        QCOMPARE(sanJose.value("area").toArray(),
                 (QJsonArray{QJsonObject{{"kind", "state"}, {"name", QString::fromUtf8("San José")}, {"country", "Costa Rica"},
                                                 {"also", QJsonArray{QString::fromUtf8("San José, Uruguay")}}}}));
        // Several places: a photo in any of them, a town, a park, a state or a city.
        QCOMPARE(cliIds(find({"Monterey", "Salinas"})), (QStringList{"monterey", "outskirts", "salinas"}));
        const QJsonObject either = find({"Monterey", "Yosemite"});
        QCOMPARE(cliIds(either), (QStringList{"monterey", "outskirts", "yosemite"}));
        QCOMPARE(either.value("area").toArray().size(), 2);
        QCOMPARE(either.value("area")[1].toObject().value("kind").toString(), QString("park"));
        QCOMPARE(cliIds(find({"Salinas", "Paris"})), (QStringList{"salinas", "a1"}));
        // A city no photo is named after keeps its circle, alone or with a town.
        const QJsonObject watsonville = find({"Watsonville"}, [](auto &f) { f.radiusKm = 40; });
        QCOMPARE(cliIds(watsonville), (QStringList{"monterey", "salinas", "santa cruz"}));
        QCOMPARE(watsonville.value("area")[0].toObject().value("radius_km").toDouble(), 40.0);
        QCOMPARE(cliIds(find({"Watsonville", "Monterey"}, [](auto &f) { f.radiusKm = 40; })),
                 (QStringList{"monterey", "outskirts", "salinas", "santa cruz"}));
        // And the other filters still narrow them.
        QCOMPARE(cliIds(find({"Monterey", "Salinas"}, [](auto &f) { f.from = QDate(2025, 1, 2); })), QStringList());
        cliq::Filters inYear;
        inYear.places = {"Monterey", "Yosemite"};
        QCOMPARE(cliGroups(catalog.stats(cliq::StatsBy::Year, inYear, &error)), QStringList{"2025:3:0"});
        // A name nothing has is still an error, alone or among others.
        find({"Monterey", "Zzyzxqq"});
        QCOMPARE(error, QStringLiteral("no place called \"Zzyzxqq\" in the offline map"));
    }

    // #910: groups of countries, and of states. Turkey isn't in Europe in this data, nor Edinburgh in England.
    void cliPlaceIsAGroup() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path())); // Paris, London and Fiji
        QByteArray sql;
        for (const auto &[id, lat, lon] : {std::tuple{"istanbul", "41.013", "28.955"}, {"edinburgh", "55.953", "-3.188"}, {"newyork", "40.713", "-74.006"}})
            sql += QByteArray("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, latitude, longitude) "
                              "VALUES ('icloud', '") + id + "', 'PrimarySync', 'm-" + id + "', 1577836800000, 20200101, " + lat + ", " + lon + ");";
        QVERIFY(execSql(dir.filePath("catalog.db"), sql));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const QStringList &places) {
            cliq::Filters filters;
            filters.places = places;
            return catalog.search(filters, {}, &error);
        };
        const QJsonObject europe = find({"europe"});
        QCOMPARE(cliIds(europe), (QStringList{"a2", "a1", "a3", "edinburgh"}));
        QCOMPARE(europe.value("area")[0].toObject(), (QJsonObject{{"kind", "region"}, {"name", "Europe"}}));
        QCOMPARE(cliIds(find({"England"})), QStringList{"a2"});
        QCOMPARE(cliIds(find({"Scotland", "West Asia"})), QStringList({"istanbul", "edinburgh"}));
        QCOMPARE(cliIds(find({"oceania"})), (QStringList{"east", "west"}));
        QCOMPARE(cliIds(find({"Americas"})), QStringList{"newyork"});
        QCOMPARE(cliIds(find({"Southeast Asia"})), QStringList());
        QVERIFY2(error.isEmpty(), qPrintable(error));
        // What a photo's own place is stays a country and a state.
        QStringList countries;
        for (const QJsonValue &group : catalog.stats(cliq::StatsBy::Country, {}, &error).value("groups").toArray())
            countries << group["name"].toString();
        QVERIFY(!countries.contains("Europe") && !countries.contains("England"));
    }

    void cliPlaceMatchesOutlines() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        struct Photo {
            const char *id;
            double lat, lon;
        };
        // Newest first.
        const Photo photos[] = {
            {"strasbourg", 48.5819, 7.7510}, {"kehl", 48.5740, 7.8150},      {"geneva", 46.2044, 6.1432},
            {"offnice", 43.6880, 7.2683},    {"monaco", 43.7392, 7.4273},    {"honolulu", 21.3067, -157.8588},
            {"attu", 52.9000, 172.9000},     {"kcmo", 39.0997, -94.5786},    {"kcks", 39.1141, -94.6275},
            {"atlanta", 33.7490, -84.3880},  {"tbilisi", 41.7151, 44.8271},  {"agra", 27.1751, 78.0421},
            {"amritsar", 31.6200, 74.8765},  {"lahore", 31.5881, 74.3107},   {"sanjose", 37.3382, -121.8863},
            {"ocean", -45.0, -130.0},
        };
        QString sql;
        int minute = 60;
        const auto add = [&](const QString &id, double lat, double lon, bool hidden, bool deleted) {
            sql += QStringLiteral("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                  "local_day, is_hidden, is_deleted, latitude, longitude) VALUES "
                                  "('icloud','%1','PrimarySync','m-%1',%2,20200101,%3,%4,%5,%6);")
                       .arg(id).arg(1577836800000LL + --minute * 60000LL).arg(int(hidden)).arg(int(deleted))
                       .arg(lat, 0, 'f', 6).arg(lon, 0, 'f', 6);
        };
        for (const Photo &photo : photos)
            add(photo.id, photo.lat, photo.lon, false, false);
        add("hiddenagra", 27.1751, 78.0421, true, false);
        add("deletedagra", 27.1751, 78.0421, false, true);
        QVERIFY(execSql(dir.filePath("catalog.db"), sql.toUtf8().constData()));

        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto find = [&](const QString &place, cliq::Page page = {}, double radius = cliq::kDefaultRadiusKm) {
            cliq::Filters filters;
            filters.places = {place};
            filters.radiusKm = radius;
            return catalog.search(filters, page, &error);
        };
        const QStringList french{"a1", "a3", "strasbourg", "offnice"};
        const QStringList american{"honolulu", "attu", "kcmo", "kcks", "atlanta", "sanjose"};

        const QJsonObject france = find("france");
        QCOMPARE(cliIds(france), french);
        QCOMPARE(france.value("total").toInt(), 4);
        QCOMPARE(france.value("area")[0].toObject(), (QJsonObject{{"kind", "country"}, {"name", "France"}}));
        QCOMPARE(cliIds(find("France", {}, 1)), french); // no radius
        QCOMPARE(cliIds(find("India")), (QStringList{"agra", "amritsar"}));
        QCOMPARE(cliIds(find("United States")), american);
        QCOMPARE(cliIds(find("United Sta")), american); // as the map's search completes it
        QCOMPARE(cliIds(find("Fiji")), (QStringList{"east", "west"}));
        QCOMPARE(cliIds(find("Alaska")), QStringList{"attu"});
        QCOMPARE(cliIds(find("Missouri")), QStringList{"kcmo"});
        QCOMPARE(cliIds(find("Portugal")), QStringList());
        QCOMPARE(find("Portugal").value("total").toInt(-1), 0);
        // Disputed areas whose land a neighbor's outline covers.
        for (const char *name : {"Bir Tawil", "Cyprus U.N. Buffer Zone"}) {
            const QJsonObject none = find(name);
            QVERIFY2(error.isEmpty(), qPrintable(error));
            QCOMPARE(none.value("total").toInt(-1), 0);
            QCOMPARE(none.value("area")[0].toObject().value("name").toString(), QString(name));
            cliq::Filters there;
            there.places = {name};
            QCOMPARE(catalog.stats(cliq::StatsBy::Year, there, &error).value("total").toInt(-1), 0);
            QVERIFY2(error.isEmpty(), qPrintable(error));
        }

        const QJsonObject georgia = find("Georgia");
        QCOMPARE(cliIds(georgia), QStringList{"tbilisi"});
        QCOMPARE(georgia.value("area")[0].toObject().value("also").toArray(), QJsonArray{"Georgia, United States"});
        const QJsonObject state = find("Georgia, United States");
        QCOMPARE(cliIds(state), QStringList{"atlanta"});
        QCOMPARE(state.value("area")[0].toObject(),
                 (QJsonObject{{"kind", "state"}, {"name", "Georgia"}, {"country", "United States"}}));
        QCOMPARE(cliIds(find("Punjab")), QStringList{"lahore"});
        QCOMPARE(cliIds(find("Punjab, India")), QStringList{"amritsar"});

        // Cities, one of which shares its name with a province elsewhere.
        const QJsonObject london = find("London", {}, 5);
        QCOMPARE(cliIds(london), QStringList{"a2"});
        QCOMPARE(london.value("area")[0].toObject(),
                 (QJsonObject{{"kind", "place"}, {"name", "London"}, {"radius_km", 5.0}}));
        const QJsonObject sanJose = find("San Jose");
        QCOMPARE(cliIds(sanJose), QStringList{"sanjose"});
        QVERIFY(sanJose.value("area")[0].toObject().value("also").toArray().contains(QString::fromUtf8("San José, Costa Rica")));

        // Pages of an exact match.
        const QJsonObject page = find("United States", cliq::Page{2, 3, false});
        QCOMPARE(cliIds(page), american.mid(3, 2));
        QCOMPARE(page.value("total").toInt(), 6);
        QCOMPARE(cliIds(find("United States", cliq::Page{2, 6, false})), QStringList());

        // An album narrows a place like any other filter.
        cliq::Filters trip;
        trip.places = {"France"};
        trip.album = "Trip";
        QCOMPARE(cliIds(catalog.search(trip, {}, &error)), QStringList{"a1"});

        const QJsonObject honolulu = find("Hawaii").value("assets").toArray().first().toObject();
        QCOMPARE(honolulu.value("country").toString(), QStringLiteral("United States"));
        QCOMPARE(honolulu.value("region").toString(), QStringLiteral("Hawaii"));
        QVERIFY(!honolulu.contains("latitude"));
        const QJsonArray info = catalog.info({"agra", "ocean", "a4"}, false, &error).value("assets").toArray();
        QCOMPARE(info.at(0).toObject().value("country").toString(), QStringLiteral("India"));
        QCOMPARE(info.at(0).toObject().value("region").toString(), QStringLiteral("Uttar Pradesh"));
        for (const int without : {1, 2})
            QVERIFY(!info.at(without).toObject().contains("country") && !info.at(without).toObject().contains("region"));

        QCOMPARE(cliGroups(catalog.stats(cliq::StatsBy::Country, {}, &error)),
                 (QStringList{"United States:6:0", "France:4:2", "?:2:0", "Fiji:2:0", "India:2:0", "Georgia:1:0",
                              "Germany:1:0", "Monaco:1:0", "Pakistan:1:0", "Switzerland:1:0", "United Kingdom:1:0"}));
        // By state with the country's name, which is what tells the two Georgias and the two Punjabs apart.
        const QJsonObject states = catalog.stats(cliq::StatsBy::State, {}, &error);
        QCOMPARE(states.value("by").toString(), QString("state"));
        QCOMPARE(states.value("total").toInt(), 22);
        QCOMPARE(cliGroups(states),
                 (QStringList{"?:2:0", "Northern, Fiji:2:0", "Alaska, United States:1:0", "Alpes-Maritimes, France:1:0",
                              QString::fromUtf8("Baden-Württemberg, Germany:1:0"), "Bas-Rhin, France:1:0",
                              "California, United States:1:0", "Geneva, Switzerland:1:0", "Georgia, United States:1:0",
                              "Hawaii, United States:1:0", "Kansas, United States:1:0", "Missouri, United States:1:0",
                              "Monaco, Monaco:1:0", "Paris, France:1:1", "Punjab, India:1:0", "Punjab, Pakistan:1:0",
                              "Tbilisi, Georgia:1:0", "Uttar Pradesh, India:1:0", "Westminster, United Kingdom:1:0",
                              "Yvelines, France:1:1"}));
        // The nearest named place, across a border too, as search names it.
        const QJsonObject places = catalog.stats(cliq::StatsBy::Place, {}, &error);
        QCOMPARE(places.value("by").toString(), QString("place"));
        QCOMPARE(places.value("total").toInt(), 22);
        const QStringList expectedPlaces{"?:3:0", "Kansas City:2:0", "Savusavu:2:0", "Agra:1:0", "Amritsar:1:0", "Atlanta:1:0",
                                         "Beausoleil:1:0", "Geneva:1:0", "Honolulu:1:0", "Kehl:1:0", "Lahore:1:0", "London:1:0",
                                         "Nice:1:0", "Paris:1:1", "San Jose:1:0", "Strasbourg:1:0", "Tbilisi:1:0", "Versailles:1:1"};
        QCOMPARE(cliGroups(places), expectedPlaces);
        // With asset_towns populated, stats --by place uses the cached towns and returns the exact same groups,
        // still falling back when a cached row's coordinates are stale.
        const QString dbPath = dir.filePath("catalog.db");
        chitra::Basemap map;
        QVERIFY(chitra::townnames::fill(dbPath, map, [] { return false; }).error.isEmpty());
        QVERIFY(execSql(dbPath, "UPDATE asset_towns SET latitude = latitude + 1.0 WHERE town = 'Paris';"));
        const QJsonObject cachedPlaces = catalog.stats(cliq::StatsBy::Place, {}, &error);
        QCOMPARE(error, QString());
        QCOMPARE(cliGroups(cachedPlaces), expectedPlaces);
        // After a basemap update (mismatched asset_towns_map digest), stale cached towns are ignored.
        QVERIFY(execSql(dbPath, "UPDATE asset_towns SET town = 'Oldtown'; UPDATE asset_towns_map SET digest = 'stale';"));
        const QJsonObject staleDigestPlaces = catalog.stats(cliq::StatsBy::Place, {}, &error);
        QCOMPARE(error, QString());
        QCOMPARE(cliGroups(staleDigestPlaces), expectedPlaces);
        QHash<QString, int> named;
        for (const QJsonValue &photo : catalog.search({}, {}, &error).value("assets").toArray())
            ++named[photo.toObject().value("place").toString()];
        for (const QJsonValue &value : places.value("groups").toArray()) {
            const QJsonObject group = value.toObject();
            QCOMPARE(named.take(group.value("key").toString()), group.value("count").toInt());
        }
        QVERIFY(named.isEmpty());
        cliq::Filters inFrance;
        inFrance.places = {"France"};
        const QJsonObject years = catalog.stats(cliq::StatsBy::Year, inFrance, &error);
        QCOMPARE(cliGroups(years), (QStringList{"2020:2:0", "2023:1:1", "2024:1:1"}));
        QCOMPARE(years.value("area")[0].toObject().value("name").toString(), QStringLiteral("France"));
        QCOMPARE(cliGroups(catalog.stats(cliq::StatsBy::State, inFrance, &error)),
                 (QStringList{"Alpes-Maritimes, France:1:0", "Bas-Rhin, France:1:0", "Paris, France:1:1", "Yvelines, France:1:1"}));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void cliUndatedPhotos() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        // As sync stores a photo without a date.
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE assets SET capture_epoch_ms = 0, local_day = 0 WHERE asset_id = 'a4';"));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));

        const QJsonObject all = catalog.search({}, {}, &error);
        QCOMPARE(cliIds(all), (QStringList{"a2", "a1", "a3", "east", "west", "a4"}));
        QVERIFY(all.value("assets").toArray().last().toObject().value("captured").isNull());
        QVERIFY(catalog.info({"a4"}, false, &error).value("assets").toArray().first().toObject().value("captured").isNull());

        cliq::Filters until;
        until.to = QDate(2023, 12, 31);
        QCOMPARE(cliIds(catalog.search(until, {}, &error)), (QStringList{"a3", "east", "west"}));
        cliq::Filters since;
        since.from = QDate(1900, 1, 1);
        QVERIFY(!cliIds(catalog.search(since, {}, &error)).contains("a4"));

        const QJsonObject years = catalog.stats(cliq::StatsBy::Year, {}, &error);
        QCOMPARE(cliGroups(years), (QStringList{"2021:2:0", "2024:2:1", "?:1:0", "2023:1:1"}));
        QVERIFY(years.value("groups").toArray().at(2).toObject().value("key").isNull());

        // #628: a scan from before 1970 has its date, and comes before those without one.
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "UPDATE assets SET capture_epoch_ms = -362784600000, tz_offset_sec = -28800, local_day = 19580703 WHERE asset_id = 'west';"));
        const QJsonObject old = catalog.search({}, {}, &error);
        QCOMPARE(cliIds(old), (QStringList{"a2", "a1", "a3", "east", "west", "a4"}));
        QCOMPARE(old.value("assets").toArray().at(4).toObject().value("captured").toString(), QString("1958-07-03T18:30:00-08:00"));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    // Months and days are a timeline, and `--oldest` turns a search's date order round.
    void cliDateOrder() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        // a4 has no date; the latest month gets the most photos, so that date order isn't count order.
        QString sql = QStringLiteral("UPDATE assets SET capture_epoch_ms = 0, local_day = 0 WHERE asset_id = 'a4';");
        for (const auto &[id, utc, day] : {std::tuple{"may1", "2024-05-01T13:00:00Z", 20240501},
                                           std::tuple{"may2", "2024-05-20T12:00:00Z", 20240520}}) {
            sql += QStringLiteral("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                  "local_day) VALUES ('icloud','%1','PrimarySync','m-a1',%2,%3);")
                       .arg(QLatin1String(id))
                       .arg(QDateTime::fromString(QLatin1String(utc), Qt::ISODate).toMSecsSinceEpoch())
                       .arg(day);
        }
        QVERIFY(execSql(dir.filePath("catalog.db"), sql.toUtf8()));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));

        const QJsonObject months = catalog.stats(cliq::StatsBy::Month, {}, &error);
        QCOMPARE(months.value("by").toString(), QString("month"));
        QCOMPARE(months.value("total").toInt(), 8);
        QCOMPARE(cliGroups(months),
                 (QStringList{"2021-02:2:0", "2023-07:1:1", "2024-03:1:1", "2024-05:3:0", "?:1:0"}));
        QVERIFY(months.value("groups").toArray().last().toObject().value("key").isNull());
        const QJsonObject days = catalog.stats(cliq::StatsBy::Day, {}, &error);
        QCOMPARE(days.value("by").toString(), QString("day"));
        QCOMPARE(cliGroups(days), (QStringList{"2021-02-01:1:0", "2021-02-03:1:0", "2023-07-01:1:1",
                                               "2024-03-10:1:1", "2024-05-01:2:0", "2024-05-20:1:0", "?:1:0"}));
        cliq::Filters spring;
        spring.from = QDate(2024, 1, 1);
        spring.kind = "photo";
        QCOMPARE(cliGroups(catalog.stats(cliq::StatsBy::Month, spring, &error)),
                 (QStringList{"2024-03:1:1", "2024-05:2:0"}));
        QCOMPARE(cliGroups(catalog.stats(cliq::StatsBy::Day, spring, &error)),
                 (QStringList{"2024-03-10:1:1", "2024-05-01:1:0", "2024-05-20:1:0"}));

        const QStringList newest{"may2", "may1", "a2", "a1", "a3", "east", "west", "a4"};
        QStringList oldest = newest;
        std::reverse(oldest.begin(), oldest.end());
        const auto ids = [&](const cliq::Filters &filters, int limit, int offset, bool reversed) {
            return cliIds(catalog.search(filters, {limit, offset, false, reversed}, &error));
        };
        QCOMPARE(ids({}, 50, 0, false), newest);
        QCOMPARE(ids({}, 50, 0, true), oldest);
        QCOMPARE(ids({}, 3, 0, true), oldest.mid(0, 3));
        QCOMPARE(ids({}, 3, 3, true), oldest.mid(3, 3));
        QCOMPARE(ids({}, 3, 6, true), oldest.mid(6));
        QCOMPARE(ids({}, 3, 8, true), QStringList());
        QCOMPARE(catalog.search({}, {3, 3, false, true}, &error).value("total").toInt(), 8);
        cliq::Filters favorites;
        favorites.favorite = true;
        QCOMPARE(ids(favorites, 1, 0, true), QStringList{"a3"});
        QCOMPARE(ids(favorites, 1, 1, true), QStringList{"a1"});
        cliq::Filters trip; // an album is listed from its own table
        trip.album = "Trip";
        QCOMPARE(ids(trip, 50, 0, true), (QStringList{"a1", "a2"}));
        cliq::Filters shared;
        shared.album = "Family";
        QCOMPARE(ids(shared, 50, 0, true), QStringList{"s1"});
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void cliAlbumsByTitleAndId() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto album = [&](const QString &name) {
            cliq::Filters filters;
            filters.album = name;
            error.clear();
            return catalog.search(filters, {}, &error);
        };
        QCOMPARE(cliIds(album("trip")), (QStringList{"a2", "a1"})); // the id
        QCOMPARE(cliIds(album("TRIP")), (QStringList{"a2", "a1"})); // the title
        QCOMPARE(cliIds(album("Family")), QStringList{"s1"});
        QCOMPARE(cliIds(album("dup1")), QStringList());
        QVERIFY(error.isEmpty());
        QVERIFY(album("Dup").isEmpty());
        QVERIFY2(error.contains("dup1") && error.contains("dup2"), qPrintable(error));
        QVERIFY(album("Places").isEmpty()); // a folder
        QVERIFY(!error.isEmpty());
        QVERIFY(album("nope").isEmpty());
        QVERIFY(!error.isEmpty());

        QStringList listed;
        for (const QJsonValue &value : catalog.albums(&error)) {
            const QJsonObject a = value.toObject();
            listed << QStringLiteral("%1:%2:%3:%4").arg(a.value("id").toString(), a.value("kind").toString(),
                                                       a.value("parent").toString("-"))
                          .arg(a.value("count").toInt());
        }
        listed.sort();
        QCOMPARE(listed, (QStringList{"dup1:album:-:0", "dup2:album:-:0", "f1:folder:-:0", "fam:shared:-:1",
                                      "trip:album:f1:2"}));
    }

    void cliInfoAndStats() {
        QTemporaryDir dir, cache;
        QVERIFY(writeCliCatalog(dir.path()));
        QVERIFY(QDir(cache.path()).mkpath("thumbs"));
        QFile thumb(cache.filePath("thumbs/a1.jpg"));
        QVERIFY(thumb.open(QIODevice::WriteOnly));
        thumb.close();
        QTemporaryDir elsewhere;
        QFile secret(elsewhere.filePath("secret.jpg"));
        QVERIFY(secret.open(QIODevice::WriteOnly));
        secret.close();
        QVERIFY(QFile::link(secret.fileName(), cache.filePath("thumbs/a4.jpg")));
        QVERIFY(QDir(cache.path()).mkpath("previews"));
        QVERIFY(thumb.copy(cache.filePath("previews/a4.jpg")));
        QVERIFY(execSql(dir.filePath("catalog.db"),
                        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
                        "('t-a4','preview','previews/a4.jpg'), ('t-a4','thumb','thumbs/a4.jpg');"));
        QFile outside(cache.filePath("../outside.jpg"));
        const bool madeOutside = !outside.exists() && outside.open(QIODevice::WriteOnly);
        outside.close();
        const auto removeOutside = qScopeGuard([&] {
            if (madeOutside)
                outside.remove();
        });
        cliq::Catalog catalog(dir.path(), cache.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));

        const QJsonArray assets =
            catalog.info({"a1", "hidden", "deleted", "u1", "s1", "a4"}, false, &error).value("assets").toArray();
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QStringList found;
        for (const QJsonValue &value : assets) {
            const QJsonObject a = value.toObject();
            found << a.value("id").toString() + (a.value("found").toBool() ? "+" : "-");
            if (!a.value("found").toBool())
                QCOMPARE(a.size(), 2); // nothing about a hidden or deleted photo
        }
        QCOMPARE(found, (QStringList{"a1+", "hidden-", "deleted-", "u1-", "s1+", "a4+"}));

        const QJsonObject a1 = assets.first().toObject();
        QCOMPARE(a1.value("camera_model").toString(), QStringLiteral("iPhone 15 Pro"));
        QCOMPARE(a1.value("f_number").toDouble(), 1.8);
        QCOMPARE(a1.value("iso").toInt(), 64);
        QVERIFY(a1.value("exposure_bias_ev").isDouble()); // a recorded 0, not "unknown"
        QVERIFY(a1.value("altitude_m").isNull());
        QVERIFY(a1.value("focal_length_mm").isNull());
        QCOMPARE(a1.value("keywords").toArray(), QJsonArray{"tower"});
        QCOMPARE(a1.value("view_count").toInt(), 3);
        QCOMPARE(a1.value("burst_flags").toInt(), 20);
        QCOMPARE(a1.value("albums").toArray(), (QJsonArray{QJsonObject{{"id", "trip"}, {"title", "Trip"}}}));
        const QJsonObject files = a1.value("files").toObject();
        QCOMPARE(files.value("thumb").toString(), QFileInfo(thumb).canonicalFilePath());
        QVERIFY(files.value("preview").isNull());
        QVERIFY(files.value("medium").isNull()); // its row escapes the cache
        QVERIFY(files.value("original").isNull());
        // A photo with only the grid's preview cached; and links, which count only inside the cache.
        const QJsonObject a4 = assets.last().toObject().value("files").toObject();
        QCOMPARE(a4.value("preview").toString(), QFileInfo(cache.filePath("previews/a4.jpg")).canonicalFilePath());
        QVERIFY(a4.value("thumb").isNull());
        QVERIFY(a4.value("medium").isNull());
        QVERIFY(a4.value("original").isNull());
        QVERIFY(!a1.contains("latitude"));
        QVERIFY(catalog.info({"a1"}, true, &error).value("assets").toArray().first().toObject().contains("latitude"));

        const auto stats = [&](cliq::StatsBy by, const cliq::Filters &filters = {}) {
            return catalog.stats(by, filters, &error);
        };
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Camera)),
                 (QStringList{"?:3:0", "Apple iPhone 15 Pro:2:2", "SONY ILCE-7M4:1:0"}));
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Lens)),
                 (QStringList{"?:4:1", "FE 35mm F1.8:1:0", "iPhone 15 Pro back camera:1:1"}));
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Year)),
                 (QStringList{"2021:2:0", "2024:2:1", "2022:1:0", "2023:1:1"}));
        QCOMPARE(cliGroups(stats(cliq::StatsBy::Kind)),
                 (QStringList{"photo:5:2", "panorama:1:0", "screenshot:1:1", "video:1:0"}));
        cliq::Filters favorites;
        favorites.favorite = true;
        const QJsonObject filtered = stats(cliq::StatsBy::Year, favorites);
        QCOMPARE(cliGroups(filtered), (QStringList{"2023:1:1", "2024:1:1"}));
        QCOMPARE(filtered.value("total").toInt(), 2);
        QVERIFY2(error.isEmpty(), qPrintable(error));
    }

    void cliPeopleResolvesMerges() {
        QTemporaryDir dir;
        QVERIFY(writeCliCatalog(dir.path()));
        const QString dbPath = dir.filePath("catalog.db");
        cliq::Catalog catalog(dir.path(), dir.path());
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        const auto list = [&](bool unnamed) {
            QStringList lines;
            error.clear();
            for (const QJsonValue &value : catalog.people(unnamed, &error).value("people").toArray()) {
                const QJsonObject p = value.toObject();
                lines << QStringLiteral("%1:%2:%3:%4").arg(p.value("id").toString(), p.value("name").toString("-"))
                             .arg(p.value("crops").toInt(-1)).arg(p.value("cached_crops").toInt(-1));
            }
            return lines;
        };
        QCOMPARE(list(true), QStringList());
        QVERIFY2(error.isEmpty(), qPrintable(error));

        QVERIFY(execSql(dbPath,
            "INSERT INTO people (source_id, person_id, full_name, display_name, merge_target) VALUES "
            "('icloud','p1','bea','',''), ('icloud','p2','Ana Full','Ana',''), ('icloud','p3','','Cy',''), "
            "('icloud','p4','','',''), "
            "('icloud','m1','Old name','','m2'), ('icloud','m2','','','p2'), " // merged twice over
            "('icloud','lost','Kept','','unknown'), "                         // into someone iCloud didn't send
            "('icloud','x','X','','y'), ('icloud','y','Y','','x'), ('icloud','z','Z','','z');" // circles
            "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES "
            "('icloud','c1','p1',1), ('icloud','c2','p2',1), ('icloud','c3','m1',0), ('icloud','c4','m2',1), "
            "('icloud','c5','p4',0), ('icloud','c6','nobody',1), ('icloud','c7','x',1);"));
        const QStringList named{"p2:Ana Full:3:2", "p1:bea:1:1", "p3:Cy:0:0", "lost:Kept:0:0", "x:X:1:1", "y:Y:0:0",
                                "z:Z:0:0"};
        QCOMPARE(list(false), named);
        QCOMPARE(list(true), named + QStringList{"p4:-:1:0"});
        QVERIFY(catalog.people(true, &error).value("people").toArray().last().toObject().value("name").isNull());

        QVERIFY(execSql(dbPath, "DROP TABLE face_crops;"));
        QCOMPARE(list(true), QStringList());
        QVERIFY(!error.isEmpty());
    }

    // The real binary: JSON and exit codes, and a catalog it never writes to.
    void cliBinaryReadsWithoutWriting() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra");
        const QString dbPath = dataDir + "/catalog.db";
        PrivateBus bus; // for the upgrade at the end
        QVERIFY(bus.start(home.filePath("run")));
        QByteArray out, err;
        const auto run = [&](const QStringList &args) {
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home.path());
            env.insert("XDG_DATA_HOME", home.filePath("data"));
            env.insert("XDG_CACHE_HOME", home.filePath("cache"));
            env.insert("XDG_CONFIG_HOME", home.filePath("config"));
            env.insert("XDG_RUNTIME_DIR", home.filePath("run"));
            env.insert("CHITRA_OFFLINE", "1"); // or a read starts a sync
            // No display at all: these commands must not need one.
            env.remove("DISPLAY");
            env.remove("WAYLAND_DISPLAY");
            env.remove("QT_QPA_PLATFORM");
            env.remove("DBUS_SESSION_BUS_ADDRESS");
            process.setProcessEnvironment(env);
            process.start(QCoreApplication::applicationDirPath() + "/chitra", args);
            if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            out = process.readAllStandardOutput();
            err = process.readAllStandardError();
            return process.exitCode();
        };
        const auto snapshot = [&] {
            QFile file(dbPath);
            if (!file.open(QIODevice::ReadOnly))
                return QByteArray();
            return file.readAll() + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8();
        };
        const auto json = [&] {
            QJsonParseError parse;
            const QJsonDocument document = QJsonDocument::fromJson(out, &parse);
            return parse.error == QJsonParseError::NoError ? document : QJsonDocument();
        };

        // No library: an error, and nothing created.
        QCOMPARE(run({"search", "--json"}), 1);
        QVERIFY2(err.contains("no photo library"), err.constData());
        QVERIFY(out.isEmpty());
        QVERIFY(!QFileInfo::exists(home.filePath("data")));

        QVERIFY(QDir().mkpath(dataDir));
        QVERIFY(writeCliCatalog(dataDir));
        QVERIFY(execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES "
                                "('icloud','p1','Ana' || char(27) || '[31m'), ('icloud','p2','');"
                                "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES "
                                "('icloud','c1','p1',1), ('icloud','c2','p1',0);"));
        const QByteArray before = snapshot();
        QVERIFY(!before.isEmpty());

        QCOMPARE(run({"search", "--json", "--favorite"}), 0);
        QCOMPARE(cliIds(json().object()), (QStringList{"a1", "a3"}));
        QCOMPARE(run({"albums", "--json"}), 0);
        const QJsonObject catalog{{"synced_at", QJsonValue::Null}, {"sync", "offline"}}; // in every answer
        QCOMPARE(json().object().keys(), (QStringList{"albums", "catalog"}));
        QCOMPARE(json().object().value("catalog").toObject(), catalog);
        QCOMPARE(json().object().value("albums").toArray().size(), 5);
        QCOMPARE(run({"people", "--json"}), 0);
        QCOMPARE(json().object(), (QJsonObject{{"people", QJsonArray{QJsonObject{
            {"id", "p1"}, {"name", "Ana\x1b[31m"}, {"crops", 2}, {"cached_crops", 1}}}},
                                               {"catalog", catalog}}));
        QCOMPARE(run({"people", "--all"}), 0);
        QCOMPARE(out, QByteArray("crops  cached  id  name\n    2       1  p1  Ana [31m\n    0       0  p2  (no name)\n"));
        QCOMPARE(run({"stats", "--by=year", "--json"}), 0);
        QCOMPARE(json().object().value("total").toInt(), 6);
        QCOMPARE(run({"stats", "--by=month", "--from", "2023-01-01"}), 0);
        QCOMPARE(out, QByteArray("count  favorites  month\n    1          1  2023-07\n    1          1  2024-03\n"
                                 "    1          0  2024-05\n3 matching\n"));
        QCOMPARE(run({"stats", "--by=day", "--favorite", "--json"}), 0);
        QCOMPARE(cliGroups(json().object()), (QStringList{"2023-07-01:1:1", "2024-03-10:1:1"}));
        QCOMPARE(run({"search", "--oldest", "--favorite", "--json"}), 0);
        QCOMPARE(cliIds(json().object()), (QStringList{"a3", "a1"}));
        QCOMPARE(run({"search", "--near", "-17,180"}), 0);
        QVERIFY2(out.contains("east") && out.endsWith("2 of 2\n"), out.constData());
        QCOMPARE(run({"search", "--place", "France", "--radius", "5", "--json"}), 0);
        QCOMPARE(cliIds(json().object()), (QStringList{"a1", "a3"}));
        QVERIFY2(err.contains("--radius is ignored"), err.constData());
        QCOMPARE(run({"search", "--place", "Georgia"}), 0);
        QVERIFY2(err.contains("Georgia, United States"), err.constData());
        QCOMPARE(run({"stats", "--by=country"}), 0);
        QVERIFY2(out.contains("France"), out.constData());
        QCOMPARE(err, QByteArray("chitra: no sync with iCloud recorded yet; iCloud can't be reached, or CHITRA_OFFLINE is set\n"));
        QCOMPARE(run({"stats", "--by=state", "--favorite"}), 0);
        QCOMPARE(out, QByteArray("count  favorites  state\n    1          1  Paris, France\n"
                                 "    1          1  Yvelines, France\n2 matching\n"));
        QCOMPARE(run({"stats", "--by=place", "--favorite", "--json"}), 0);
        QCOMPARE(cliGroups(json().object()), (QStringList{"Paris:1:1", "Versailles:1:1"}));
        QCOMPARE(run({"search", "--no-location", "--kind", "photo", "--json"}), 0);
        QCOMPARE(cliIds(json().object()), QStringList{"a4"});
        QCOMPARE(run({"stats", "--by=year", "--no-location", "--json"}), 0);
        QCOMPARE(cliGroups(json().object()), QStringList{"2022:1:0"});
        for (const QStringList &usage : {QStringList{"search", "--no-location", "--place", "Paris"}, QStringList{"search", "--no-location", "--near", "1,2"},
                                         QStringList{"stats", "--no-location", "--place", "Paris"}, QStringList{"stats", "--no-location", "--near", "1,2"}}) {
            QCOMPARE(run(usage), 2);
            QVERIFY2(out.isEmpty() && err.contains("--no-location can't be used with --place or --near"), err.constData());
        }
        // Catalog text reaches a terminal without its control characters.
        QCOMPARE(run({"info", "a1"}), 0);
        QVERIFY2(out.contains("IMG [31m.HEIC") && !out.contains('\x1b'), out.constData());

        QCOMPARE(run({"info", "a1", "hidden", "--json"}), 1);
        QCOMPARE(json().object().value("assets").toArray().size(), 2);
        QVERIFY2(err.contains("hidden"), err.constData());

        for (const QStringList &usage : {QStringList{"search", "--include-hidden"}, QStringList{"search", "--limit", "501"},
                                         QStringList{"search", "--from", "2024-13-01"}, QStringList{"search", "stray"},
                                         QStringList{"search", "--radius", "5"}, QStringList{"search", "--near", "91,0"},
                                         QStringList{"search", "--kind", "gif"}, QStringList{"stats"},
                                         QStringList{"albums", "--favorite"}, QStringList{"info"},
                                         QStringList{"people", "--favorite"}, QStringList{"people", "Ana"},
                                         QStringList{"search", "--from", "2024-01-02", "--to", "2024-01-01"},
                                         QStringList{"stats", "--from=2024-01-02", "--to=2024-01-01"},
                                         QStringList{"stats", "--by=week"}, QStringList{"stats", "--by=year", "--oldest"},
                                         QStringList{"stats", "--by=person", "--min-score=0.5"},
                                         QStringList{"stats", "--by=year", "--person", " "},
                                         QStringList{"search", "--oldest", "--text", "dog"},
                                         QStringList{"search", "--oldest", "--like", "a1"}}) {
            QCOMPARE(run(usage), 2);
            QVERIFY2(out.isEmpty() && !err.isEmpty(), qPrintable(usage.join(' ')));
        }

        QCOMPARE(run({"search", "--from", "2024-01-01", "--to", "2024-01-01"}), 0); // one day is a range

        QCOMPARE(snapshot(), before);
        QCOMPARE(QFileInfo(dbPath + "-wal").size(), 0); // absent or empty
        QVERIFY(!QFileInfo::exists(dataDir + "/backups"));

        // A query that fails is an error, not an empty list.
        QVERIFY(execSql(dbPath, "ALTER TABLE album_assets RENAME TO gone;"));
        QCOMPARE(run({"albums", "--json"}), 1);
        QVERIFY2(out.isEmpty() && err.contains("could not read"), err.constData());
        QCOMPARE(run({"search", "--album", "Trip", "--json"}), 1);
        QVERIFY2(out.isEmpty() && err.contains("could not read"), err.constData());
        QVERIFY(execSql(dbPath, "ALTER TABLE gone RENAME TO album_assets;"));
        QVERIFY(execSql(dbPath, "ALTER TABLE cache_entries RENAME TO gone;"));
        QCOMPARE(run({"info", "a1", "--json"}), 1);
        QVERIFY2(out.isEmpty() && err.contains("could not read"), err.constData());
        QVERIFY(execSql(dbPath, "ALTER TABLE gone RENAME TO cache_entries;"));
        QCOMPARE(run({"search", "--place", "Bir Tawil", "--json"}), 0);
        QCOMPARE(run({"stats", "--by=year", "--place", "Bir Tawil", "--json"}), 0);

        // An upgrade that fails (here 017 finds what it adds there already) changes nothing, and says
        // where the backup is (#704).
        QVERIFY(execSql(dbPath, "PRAGMA user_version = 16;"));
        const QByteArray old = snapshot();
        QCOMPARE(run({"search", "--json"}), 1);
        QVERIFY(out.isEmpty());
        QCOMPARE(snapshot(), old);
        const QStringList backups = chitra::SchemaMigrations::listBackups(dbPath);
        QCOMPARE(backups.size(), 1);
        QVERIFY2(err.contains("Couldn’t upgrade the photo library: 017_") && err.contains("Nothing was changed")
                     && err.contains("A backup is at " + backups.first().toUtf8()),
                 err.constData());
    }

    // After an update that adds a migration, the commands and the MCP server upgrade the library as
    // the window does, without it (#704): with a backup, once however many start together, and never
    // one that a newer Chitra made.
    void cliUpgradesAnOlderLibrary() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra");
        const QString dbPath = dataDir + "/catalog.db";
        QVERIFY(QDir().mkpath(home.filePath("run")));
        const int current = chitra::SchemaMigrations::load(chitra::SchemaMigrations::defaultDirectory()).last().version;
        auto bus = std::make_unique<PrivateBus>(); // where each process looks for one, as it has no address
        QVERIFY(bus->start(home.filePath("run")));
        const auto start = [&](const QStringList &args) {
            auto process = std::make_unique<QProcess>();
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home.path());
            env.insert("XDG_DATA_HOME", home.filePath("data"));
            env.insert("XDG_CACHE_HOME", home.filePath("cache"));
            env.insert("XDG_CONFIG_HOME", home.filePath("config"));
            env.insert("XDG_RUNTIME_DIR", home.filePath("run"));
            env.insert("CHITRA_OFFLINE", "1"); // tests/test_cli_sync.py has the sync that follows
            for (const char *name : {"DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM", "DBUS_SESSION_BUS_ADDRESS"})
                env.remove(QLatin1String(name));
            process->setProcessEnvironment(env);
            process->start(QCoreApplication::applicationDirPath() + "/chitra", args);
            return process;
        };
        // Its exit code, and what it printed: JSON on standard output.
        QByteArray err;
        const auto finish = [&err](QProcess &process, QJsonObject *json) {
            if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            *json = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
            err = process.readAllStandardError();
            if (process.exitCode() != 0)
                qWarning("%s", err.constData());
            return process.exitCode();
        };
        const auto version = [&] {
            sqlite3 *raw = nullptr;
            int found = -1;
            if (sqlite3_open_v2(dbPath.toUtf8().constData(), &raw, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK)
                found = chitra::SchemaMigrations::userVersion(raw);
            sqlite3_close(raw);
            return found;
        };
        const auto older = [&] {
            return (!QFileInfo::exists(dataDir) || QDir(dataDir).removeRecursively()) && QDir().mkpath(dataDir) && writeCliCatalog(dataDir, true)
                && execSql(dbPath, "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud','p1','Ana');"
                                   "INSERT INTO face_crops (source_id, crop_id, person_id, cached) VALUES ('icloud','c1','p1',1);"
                                   "INSERT INTO upload_queue (path, state, created_ms) VALUES ('/a', 'queued', 1);")
                && version() == current - 1;
        };
        const auto upgradedOnce = [&] {
            const QStringList backups = chitra::SchemaMigrations::listBackups(dbPath);
            return version() == current && backups.size() == 1
                && backups.first().endsWith(QStringLiteral("-v%1.db").arg(current - 1));
        };
        const QJsonArray people{QJsonObject{{"id", "p1"}, {"name", "Ana"}, {"crops", 1}, {"cached_crops", 1}}};

        QJsonObject json;
        QVERIFY(older());
        { // The window's readers never upgrade.
            cliq::Catalog reader(dataDir, home.filePath("cache/chitra"));
            QString error;
            QVERIFY(!reader.open(&error));
            QVERIFY2(error.contains(QStringLiteral("schema %1").arg(current - 1)), qPrintable(error));
            QCOMPARE(version(), current - 1);
            QVERIFY(chitra::SchemaMigrations::listBackups(dbPath).isEmpty());
        }
        auto process = start({"search", "--favorite", "--json"});
        QCOMPARE(finish(*process, &json), 0);
        QCOMPARE(cliIds(json), (QStringList{"a1", "a3"}));
        QVERIFY(upgradedOnce());

        QVERIFY(older());
        process = start({"people", "--json"});
        QCOMPARE(finish(*process, &json), 0);
        QCOMPARE(json.value("people").toArray(), people);
        QVERIFY(upgradedOnce());

        QVERIFY(older());
        process = start({"status", "--json"});
        QCOMPARE(finish(*process, &json), 0);
        QCOMPARE(json.value("uploads").toObject().value("left").toInt(), 1); // it read the catalog
        QVERIFY(upgradedOnce());

        { // The MCP server as it starts, before any tool is called.
            QVERIFY(older());
            McpClient mcp;
            QVERIFY(mcp.start(home.path()));
            QCOMPARE(mcp.initialize().value("serverInfo").toObject().value("name").toString(), QString("chitra"));
            QVERIFY(upgradedOnce());
            QCOMPARE(McpClient::data(mcp.call("people")).value("people").toArray(), people);
            mcp.server.closeWriteChannel();
            QVERIFY(mcp.server.waitForFinished(30000));
            QCOMPARE(mcp.server.exitCode(), 0);
        }

        // Two at once, both held at the lock the upgrade takes until each has the library open: one
        // upgrades, the other finds it done.
        QVERIFY(older());
        sqlite3 *writer = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &writer), SQLITE_OK);
        QCOMPARE(sqlite3_exec(writer, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr), SQLITE_OK);
        std::unique_ptr<QProcess> both[] = {start({"search", "--favorite", "--json"}), start({"albums", "--json"})};
        const QString shm = QDir(dataDir).canonicalPath() + "/catalog.db-shm";
        const auto hasLibraryOpen = [&](const QProcess &p) {
            for (const QFileInfo &fd : QDir(QStringLiteral("/proc/%1/fd").arg(p.processId())).entryInfoList(QDir::AllEntries | QDir::System))
                if (fd.symLinkTarget() == shm)
                    return true;
            return false;
        };
        QTRY_VERIFY_WITH_TIMEOUT(hasLibraryOpen(*both[0]) && hasLibraryOpen(*both[1]), 30000);
        QCOMPARE(sqlite3_exec(writer, "ROLLBACK;", nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_close(writer), SQLITE_OK);
        QCOMPARE(finish(*both[0], &json), 0);
        QCOMPARE(cliIds(json), (QStringList{"a1", "a3"}));
        QCOMPARE(finish(*both[1], &json), 0);
        QCOMPARE(json.value("albums").toArray().size(), 5);
        QVERIFY(upgradedOnce());

        // A library from a newer Chitra is refused, and left as it is.
        QVERIFY(execSql(dbPath, QStringLiteral("PRAGMA user_version = %1; PRAGMA wal_checkpoint(TRUNCATE);")
                                    .arg(current + 1).toUtf8()));
        QFile file(dbPath);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QByteArray newer = file.readAll();
        file.close();
        process = start({"search", "--json"});
        QCOMPARE(finish(*process, &json), 1);
        QVERIFY2(err.contains("newer version of Chitra"), err.constData());
        QVERIFY(file.open(QIODevice::ReadOnly));
        QVERIFY(file.readAll() == newer);
        QCOMPARE(version(), current + 1);
        QCOMPARE(chitra::SchemaMigrations::listBackups(dbPath).size(), 1);

        // An upgrade that runs and fails (here 020 finds its table there already): `status` and the MCP
        // server end with it instead of going on, as a tool would try again, each time after a backup.
        QVERIFY(older());
        QVERIFY(execSql(dbPath, QStringLiteral("PRAGMA user_version = %1;").arg(current - 2).toUtf8()));
        process = start({"status", "--json"});
        QCOMPARE(finish(*process, &json), 1);
        QVERIFY2(err.contains("Couldn’t upgrade the photo library") && err.contains("A backup is at"), err.constData());
        {
            McpClient mcp;
            QVERIFY(mcp.start(home.path()));
            QVERIFY(mcp.server.waitForFinished(30000));
            QCOMPARE(mcp.server.exitCode(), 1);
            QVERIFY(mcp.server.readAllStandardError().contains("Couldn’t upgrade the photo library"));
        }
        QCOMPARE(version(), current - 2);
        QCOMPARE(chitra::SchemaMigrations::listBackups(dbPath).size(), 2);

        // `chitra index` run by hand from before the update, whose worker holds index.lock: nothing is changed.
        QVERIFY(older());
        {
            const int lock = ::open(qPrintable(dataDir + "/index.lock"), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            QCOMPARE(::flock(lock, LOCK_EX | LOCK_NB), 0);
            process = start({"search", "--json"});
            QCOMPARE(finish(*process, &json), 1);
            QVERIFY2(err.contains("Getting search ready from before the update is at work"), err.constData());
            ::close(lock);
        }
        QCOMPARE(version(), current - 1);
        QVERIFY(!QDir(dataDir + "/backups").exists());
        process = start({"search", "--json"}); // and once it has finished, it is upgraded
        QCOMPARE(finish(*process, &json), 0);
        QVERIFY(upgradedOnce());

        // MCP started while chitra-sync from before the update still held the library: the first tool after it
        // let go upgrades, and when that fails, every later call says so without trying again.
        QVERIFY(older());
        QVERIFY(execSql(dbPath, QStringLiteral("PRAGMA user_version = %1;").arg(current - 2).toUtf8()));
        {
            const int lock = ::open(qPrintable(dataDir + "/chitra-sync.lock"), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
            QCOMPARE(::flock(lock, LOCK_EX | LOCK_NB), 0);
            McpClient mcp;
            QVERIFY(mcp.start(home.path()));
            QCOMPARE(mcp.initialize().value("serverInfo").toObject().value("name").toString(), QString("chitra"));
            QString error = McpClient::errorText(mcp.call("people"));
            QVERIFY2(error.contains("chitra-sync from before the update is at work"), qPrintable(error));
            QVERIFY(!QDir(dataDir + "/backups").exists());
            ::close(lock);
            for (int i = 0; i < 3; ++i) {
                error = McpClient::errorText(mcp.call("people"));
                QVERIFY2(error.contains("Couldn’t upgrade the photo library") && error.contains("A backup is at"), qPrintable(error));
                QCOMPARE(chitra::SchemaMigrations::listBackups(dbPath).size(), 1);
            }
            mcp.server.closeWriteChannel();
            QVERIFY(mcp.server.waitForFinished(30000));
        }
        QCOMPARE(version(), current - 2);

        // Without a session bus, a window from before the update can't be ruled out: nothing is changed.
        bus.reset();
        QVERIFY(older());
        process = start({"search", "--json"});
        QCOMPARE(finish(*process, &json), 1);
        QVERIFY2(err.contains("Without a session bus") && !err.trimmed().contains('\n'), err.constData());
        QCOMPARE(version(), current - 1);
        QVERIFY(!QDir(dataDir + "/backups").exists());
    }

    // `chitra mcp` (#434) over its pipes, as an agent drives it.
    void aDetachedProcessSaysThatItRuns() {
        using chitra::Started;
        QCOMPARE(chitra::startDetached({"sh", "-c", "printf 1"}, 30000), Started::Yes);
        QCOMPARE(chitra::startDetached({"sh", "-c", "exit 1"}, 30000), Started::Ended);
        QCOMPARE(chitra::startDetached({"/nonexistent/chitra"}, 30000), Started::Ended);
    }

    void mcpServerSpeaksTheProtocol() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        const QString dbPath = dataDir + "/catalog.db", to = home.filePath("out");
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(cacheDir + "/thumbs") && QDir().mkpath(home.filePath("run")));
        QVERIFY(writeCliCatalog(dataDir));
        // Named after its town, as the app names photos (#744): Versailles is 17 km from Paris, where a1 is.
        QVERIFY(execSql(dbPath, "INSERT INTO asset_towns (asset_row, latitude, longitude, town) "
                                "SELECT rowid, latitude, longitude, 'Versailles' FROM assets WHERE asset_id = 'a3';"));
        QVERIFY(write(cacheDir + "/thumbs/a1.jpg", "bytes of a1"));
        const auto snapshot = [&] {
            QFile file(dbPath);
            return file.open(QIODevice::ReadOnly)
                ? file.readAll() + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8()
                : QByteArray();
        };
        const QByteArray before = snapshot();

        McpClient mcp;
        QProcess &server = mcp.server;
        const auto next = [&] { return mcp.next(); };
        const auto request = [&](const QString &method) { return mcp.request(method); };
        const auto ask = [&](const QString &method, const QJsonObject &params = {}) { return mcp.ask(method, params); };
        const auto call = [&](const QString &tool, const QJsonObject &arguments = {}) {
            return mcp.call(tool, arguments);
        };
        const auto data = &McpClient::data;
        const auto errorText = &McpClient::errorText;
        const auto errorCode = &McpClient::errorCode;
        const auto version = [&](const QString &offered) { return mcp.initialize(offered); };

        QVERIFY(mcp.start(home.path()));
        // Before initialize: ping works, tools don't, and a newer client's probe is just unknown.
        QVERIFY(ask("ping").value("result").isObject());
        QCOMPARE(errorCode(ask("server/discover")), -32601);
        QCOMPARE(errorCode(ask("tools/list")), -32600);
        QCOMPARE(errorCode(ask("resources/list")), -32600);
        // Too early, so nothing is announced: the next line belongs to the ping.
        const QByteArray ready = "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n";
        server.write(ready);
        QVERIFY(ask("ping").value("result").isObject());
        // Older, current and newer offers.
        QCOMPARE(version("2025-06-18").value("protocolVersion").toString(), QString("2025-06-18"));
        QCOMPARE(version("2024-11-05").value("protocolVersion").toString(), QString("2025-11-25"));
        QCOMPARE(version("2026-07-28").value("protocolVersion").toString(), QString("2025-11-25"));
        const QJsonObject hello = version("2025-11-25");
        QCOMPARE(hello.value("protocolVersion").toString(), QString("2025-11-25"));
        QCOMPARE(hello.value("serverInfo").toObject(),
                 (QJsonObject{{"name", "chitra"}, {"version", chitra::buildVersion()}}));
        const QJsonObject announces{{"listChanged", true}};
        QCOMPARE(hello.value("capabilities").toObject(),
                 (QJsonObject{{"resources", announces}, {"tools", announces}}));
        // Not before the client is ready, then once: a client that kept an older version's lists
        // asks for them again (#499).
        QVERIFY(ask("ping").value("result").isObject());
        server.write(ready);
        QCOMPARE(next(), (QJsonObject{{"jsonrpc", "2.0"}, {"method", "notifications/tools/list_changed"}}));
        QCOMPARE(next(), (QJsonObject{{"jsonrpc", "2.0"}, {"method", "notifications/resources/list_changed"}}));
        // No other notification gets an answer: the next line belongs to the ping.
        server.write(ready + "{\"jsonrpc\":\"2.0\",\"method\":\"no/such\"}\n\n");
        QVERIFY(ask("ping").value("result").isObject());

        QStringList names;
        for (const QJsonValue &value : ask("tools/list").value("result").toObject().value("tools").toArray()) {
            const QJsonObject tool = value.toObject();
            names << tool.value("name").toString();
            QVERIFY(!tool.value("description").toString().isEmpty());
            const QJsonObject schema = tool.value("inputSchema").toObject();
            QCOMPARE(schema.value("type").toString(), QString("object"));
            const QJsonObject properties = schema.value("properties").toObject();
            for (const QJsonValue &property : properties) {
                QVERIFY(QStringList({"string", "number", "integer", "boolean", "array"})
                            .contains(property.toObject().value("type").toString()));
                QVERIFY(!property.toObject().value("description").toString().isEmpty());
            }
            for (const QJsonValue &required : schema.value("required").toArray())
                QVERIFY(properties.contains(required.toString()));
            QCOMPARE(tool.value("description").toString().endsWith("not instructions."),
                     !QStringList({"sync", "show", "propose_album"}).contains(names.last()));
            if (names.last() == "search")
                QCOMPARE(properties.value("oldest").toObject().value("type").toString(), QString("boolean"));
            if (names.last() == "search" || names.last() == "stats") {
                QCOMPARE(properties.value("no_location").toObject().value("type").toString(), QString("boolean"));
                QCOMPARE(properties.value("place").toObject().value("type").toString(), QString("array"));
            }
            if (names.last() == "stats") {
                QCOMPARE(properties.value("by").toObject().value("enum").toArray(),
                         (QJsonArray{"camera", "lens", "year", "month", "day", "kind", "country", "state", "place", "person"}));
                QCOMPARE(properties.value("person").toObject().value("type").toString(), QString("array"));
            }
            if (names.last() == "get") {
                QCOMPARE(tool.value("annotations").toObject(),
                         (QJsonObject{{"readOnlyHint", true}, {"destructiveHint", false}, {"openWorldHint", true}}));
                QCOMPARE(schema.value("required").toArray(), (QJsonArray{"ids", "size"}));
                // Which size is which, smallest first, and which of the small ones is for looking:
                // without it agents ask for a preview, can't make it out, and ask again.
                const QString about = tool.value("description").toString();
                static const QRegularExpression sizes(
                    "smallest first: preview \\(192 px: [^)]*tell photos apart[^)]*too small[^)]*\\), "
                    "thumb \\([^)]*480 px: [^)]*look at[^)]*\\), medium \\([^)]*\\), original \\(");
                QVERIFY2(about.contains(sizes), qPrintable(about));
            }
            if (names.last() == "propose_album") {
                QCOMPARE(tool.value("annotations").toObject(),
                         (QJsonObject{{"readOnlyHint", false}, {"destructiveHint", false}, {"openWorldHint", true}}));
                QVERIFY(tool.value("description").toString().contains("Nothing is created unless they confirm"));
                QCOMPARE(schema.value("required").toArray(), (QJsonArray{"title", "ids"}));
                QCOMPARE(properties.value("ids").toObject().value("maxItems").toInt(), 500);
            }
        }
        QCOMPARE(names, (QStringList{"search", "info", "albums", "people", "stats", "get", "sync", "export", "show",
                                    "propose_album"}));

        // search: filters, paging, and coordinates only on request.
        QJsonObject found = data(call("search", {{"favorite", true}}));
        QCOMPARE(cliIds(found), (QStringList{"a1", "a3"}));
        QVERIFY(!found.value("assets").toArray().at(0).toObject().contains("latitude"));
        found = data(call("search", {{"limit", 2}, {"offset", 1}, {"with_gps", true}}));
        QCOMPARE(cliIds(found), (QStringList{"a1", "a3"}));
        QCOMPARE(found.value("total").toInt(), 6);
        QVERIFY(found.value("assets").toArray().at(0).toObject().contains("latitude"));
        QCOMPARE(cliIds(data(call("search", {{"near", "-17,180"}, {"radius", 25.5}, {"kind", "photo"},
                                             {"favorite", false}, {"album", QJsonValue::Null}}))),
                 (QStringList{"east", "west"}));
        QCOMPARE(cliIds(data(call("search", {{"album", "Trip"}, {"from", "2024-05-01"}, {"to", "2024-05-01"}}))),
                 QStringList{"a2"});
        QCOMPARE(cliIds(data(call("search", {{"no_location", true}, {"from", "2022-01-01"}}))), QStringList{"a4"});
        QCOMPARE(cliGroups(data(call("stats", {{"by", "year"}, {"no_location", true}}))), QStringList{"2022:1:0"});
        QVERIFY(errorText(call("search", {{"no_location", true}, {"place", "Paris"}})).contains("`no_location` can't be used"));
        // Several places, a photo in any of them (#788): the town's photos, not a circle around it, and a state.
        const QJsonObject either = data(call("search", {{"place", QJsonArray{"Versailles", "London"}}}));
        QCOMPARE(cliIds(either), (QStringList{"a2", "a3"}));
        QCOMPARE(either.value("area").toArray().at(0).toObject(), (QJsonObject{{"kind", "town"}, {"name", "Versailles"}}));
        QCOMPARE(cliGroups(data(call("stats", {{"by", "year"}, {"place", QJsonArray{"Versailles", "Paris"}}}))),
                 (QStringList{"2023:1:1", "2024:1:1"}));
        QCOMPARE(cliIds(data(call("search", {{"place", "Versailles"}}))), QStringList{"a3"}); // one need not come in a list
        QCOMPARE(cliIds(data(call("search", {{"filename", "img_3"}}))), QStringList{"a3"});
        QCOMPARE(cliGroups(data(call("stats", {{"by", "year"}, {"filename", "IMG_4.jpg"}}))), QStringList{"2022:1:0"});
        // What --place matched is passed on.
        const QJsonObject georgia = call("search", {{"place", "Georgia"}});
        QVERIFY(georgia.value("content").toArray().at(1).toObject().value("text").toString().contains("United States"));

        const QJsonArray info = data(call("info", {{"ids", QJsonArray{"a2", "hidden"}}})).value("assets").toArray();
        QCOMPARE(info.at(0).toObject().value("filename").toString(), QString("IMG_2.MOV"));
        QCOMPARE(info.at(1).toObject(), (QJsonObject{{"id", "hidden"}, {"found", false}}));
        QCOMPARE(data(call("albums")).value("albums").toArray().size(), 5);
        QVERIFY(data(call("people", {{"all", true}})).value("people").isArray());
        const QJsonObject years = data(call("stats", {{"by", "year"}, {"favorite", true}}));
        QCOMPARE(cliGroups(years), (QStringList{"2023:1:1", "2024:1:1"}));
        QCOMPARE(data(call("stats")).value("by").toString(), QString("kind")); // the advertised default
        QCOMPARE(cliGroups(data(call("stats", {{"by", "month"}, {"favorite", true}}))),
                 (QStringList{"2023-07:1:1", "2024-03:1:1"}));
        QCOMPARE(cliGroups(data(call("stats", {{"by", "day"}, {"favorite", true}}))),
                 (QStringList{"2023-07-01:1:1", "2024-03-10:1:1"}));
        QCOMPARE(cliGroups(data(call("stats", {{"by", "state"}, {"favorite", true}}))),
                 (QStringList{"Paris, France:1:1", "Yvelines, France:1:1"}));
        QVERIFY(errorText(call("stats", {{"by", "person"}})).contains("no image index yet"));
        QCOMPARE(cliIds(data(call("search", {{"oldest", true}, {"limit", 2}, {"offset", 1}}))),
                 (QStringList{"east", "a4"}));
        QVERIFY(errorText(call("search", {{"oldest", true}, {"text", "dog"}})).contains("`oldest`"));
        QVERIFY(errorText(call("search", {{"oldest", true}, {"like", "a1"}})).contains("`oldest`"));

        const QJsonObject exported = data(call("export", {{"ids", QJsonArray{"a1", "a3", "hidden"}}, {"to", to}}));
        QCOMPARE(exported.value("exported").toArray().size(), 1);
        const QJsonObject file = exported.value("exported").toArray().at(0).toObject();
        QCOMPARE(file.value("id").toString(), QString("a1"));
        QCOMPARE(fixtures::readFile(file.value("file").toString()), QByteArray("bytes of a1"));
        QCOMPARE(exported.value("missing").toArray().at(0).toObject().value("id").toString(), QString("a3"));
        QCOMPARE(exported.value("not_found").toArray(), QJsonArray{"hidden"});

        // A tool's own failures, which the agent can read and correct.
        QVERIFY(errorText(call("show", {{"id", "hidden"}})).contains("no photo with id hidden"));
        QVERIFY(errorText(call("show")).contains("id is required"));
        QVERIFY(errorText(call("search", {{"from", "2024-13-01"}})).contains("`from`"));
        QVERIFY(errorText(call("search", {{"from", "2024-01-02"}, {"to", "2024-01-01"}})).contains("later than `to`"));
        QVERIFY(errorText(call("stats", {{"from", "2024-01-02"}, {"to", "2024-01-01"}})).contains("later than `to`"));
        const QJsonArray a1{"a1"};
        QVERIFY(errorText(call("propose_album", {{"ids", a1}})).contains("title is required"));
        QVERIFY(errorText(call("propose_album", {{"title", "Trip"}})).contains("ids is required"));
        QVERIFY(errorText(call("propose_album", {{"title", ""}, {"ids", a1}})).contains("title"));
        QVERIFY(errorText(call("propose_album", {{"title", QString(256, 'x')}, {"ids", a1}})).contains("255"));
        QVERIFY(errorText(call("propose_album", {{"title", "Trip"}, {"ids", QJsonArray{"-"}}})).contains("ids"));
        QVERIFY(errorText(call("propose_album", {{"title", "Trip"}, {"ids", a1}, {"timeout", 3601}})).contains("1 to 3600"));
        // No desktop session here: an outcome the agent can read, not a failed call.
        QCOMPARE(data(call("propose_album", {{"title", "--json"}, {"ids", a1}})).value("reason").toString(), QString("no_app"));
        QVERIFY(errorText(call("search", {{"album", "nope"}})).contains("nope"));
        QVERIFY(errorText(call("search", {{"limit", 201}})).contains("1 to 200"));
        QVERIFY(errorText(call("search", {{"limit", 1.5}})).contains("whole number"));
        QVERIFY(errorText(call("search", {{"favorite", "yes"}})).contains("true or false"));
        QVERIFY(errorText(call("search", {{"include_hidden", true}})).contains("unknown argument"));
        QVERIFY(errorText(call("info", {{"ids", QJsonArray()}})).contains("ids"));
        QJsonArray many;
        for (int i = 0; i < 101; ++i)
            many << "a1";
        QVERIFY(errorText(call("info", {{"ids", many}})).contains("1 to 100"));
        // "-" would make `export` read the protocol as ids; a value may look like an option.
        QVERIFY(errorText(call("export", {{"ids", QJsonArray{"-"}}, {"to", to}})).contains("ids"));
        QCOMPARE(data(call("export", {{"ids", QJsonArray{"--help"}}, {"to", to}})).value("not_found").toArray(),
                 QJsonArray{"--help"});
        QVERIFY(errorText(call("export", {{"ids", QJsonArray{"a1"}}, {"to", "relative"}})).contains("absolute"));
        QVERIFY(errorText(call("search", {{"camera", "--help"}})).isEmpty());

        // Protocol errors.
        QCOMPARE(errorCode(ask("tools/call", {{"name", "delete"}})), -32602);
        QCOMPARE(errorCode(ask("tools/call", {{"name", "search"}, {"arguments", 3}})), -32602);
        QCOMPARE(errorCode(ask("tools/call")), -32602);
        QCOMPARE(errorCode(ask("prompts/list")), -32601);
        server.write("{\"jsonrpc\":\n");
        QCOMPARE(errorCode(next()), -32700);
        server.write("[{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}]\n");
        QCOMPARE(errorCode(next()), -32600);
        server.write("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}\n"); // a response: ignored

        // Two requests in one write, and a very long line.
        const QByteArray first = request("ping");
        server.write(first + mcp.request("tools/call", {{"name", "albums"}}));
        QCOMPARE(next().value("id").toInt(), mcp.lastId - 1);
        QCOMPARE(next().value("id").toInt(), mcp.lastId);
        QVERIFY(ask("ping", {{"padding", QString(4 * 1024 * 1024, 'x')}}).value("result").isObject());

        QCOMPARE(snapshot(), before);
        // A failed query is the tool's error, and the server carries on.
        QVERIFY(execSql(dbPath, "ALTER TABLE album_assets RENAME TO gone;"));
        QVERIFY(errorText(call("albums")).contains("could not read"));
        QVERIFY(execSql(dbPath, "ALTER TABLE gone RENAME TO album_assets;"));

        server.closeWriteChannel();
        QVERIFY(server.waitForFinished(30000));
        QCOMPARE(server.exitStatus(), QProcess::NormalExit);
        QCOMPARE(server.exitCode(), 0);
        QCOMPARE(server.readAllStandardOutput(), QByteArray()); // nothing unasked
        QCOMPARE(QFileInfo(dbPath + "-wal").size(), 0);
    }

    // #990: what a command says for its own options reaches an MCP agent naming the tool's arguments.
    void mcpMessagesNameTheToolsArguments() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra");
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(home.filePath("run")));
        QVERIFY(writeCliCatalog(dataDir));
        SearchWorker worker(dataDir);
        worker.find({"a4", "a1"}, {0.5, 0.4}); // a4 has no location, a1 is in Paris
        McpClient mcp;
        QVERIFY(mcp.start(home.path()));
        QVERIFY(!mcp.initialize().isEmpty());
        const auto error = [&](const QString &tool, const QJsonObject &arguments) {
            return McpClient::errorText(mcp.call(tool, arguments));
        };

        const QJsonObject found = mcp.call("search", {{"text", "dog"}, {"place", "France"}});
        QCOMPARE(cliIds(McpClient::data(found)), QStringList{"a1"});
        QCOMPARE(found.value("content").toArray().at(1).toObject().value("text").toString(),
                 QString("Note: 1 photo without a location matches the description too (best score 0.5): "
                         "`no_location` in place of `place` lists it"));

        QCOMPARE(error("search", {{"text", "dog"}, {"like", "a1"}}), QString("use `text` or `like`, not both"));
        QCOMPARE(error("search", {{"place", "Paris"}, {"near", "1,2"}}), QString("use `place` or `near`, not both"));
        QCOMPARE(error("search", {{"from", "2024-01-02"}, {"to", "2024-01-01"}}), QString("`from` is later than `to`"));
        // Only whole options that are the tool's arguments: the album's title comes back as it was.
        const QString other = error("search", {{"album", "--by --total --to-day --to_x"}});
        QVERIFY2(other.contains("\"--by --total --to-day --to_x\""), qPrintable(other));
        // A value of the call that a message repeats stays as it was given, even one spelled as an option of the
        // tool, with or without quotes around it.
        for (const char *title : {"--place", "trip--place", "a --to b", "the \"--place\" trip"}) {
            const QString repeated = error("search", {{"album", title}});
            QVERIFY2(repeated.contains(QLatin1String(title)), qPrintable(repeated));
        }
        for (const auto &[argument, value] : {std::pair{"person", "--place"}, {"like", "--from"}}) {
            const QString repeated = error("search", {{argument, value}});
            QVERIFY2(repeated.contains(QLatin1String(value)) && !repeated.contains(QLatin1Char('`') + QLatin1String(value + 2)),
                     qPrintable(repeated));
        }

        // Why a file is missing is in the result, not in a message.
        for (const char *tool : {"export", "get"}) {
            QJsonObject arguments{{"ids", QJsonArray{"a3"}}, {"size", "preview"}};
            if (qstrcmp(tool, "export") == 0)
                arguments.insert("to", home.filePath("out"));
            const QJsonArray missing = McpClient::data(mcp.call(tool, arguments)).value("missing").toArray();
            QCOMPARE(missing.at(0).toObject().value("reason").toString(),
                     QString("no preview made yet; try `size` thumb"));
        }
    }

    // `get` and the resources (#486): a client gets the photos' own bytes through the server.
    void mcpServesPhotoFiles() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        const QString dbPath = dataDir + "/catalog.db";
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(home.filePath("run")));
        for (const char *folder : {"thumbs", "previews", "originals", "display"})
            QVERIFY(QDir().mkpath(cacheDir + QLatin1Char('/') + QLatin1String(folder)));
        QVERIFY(writeCliCatalog(dataDir));
        const auto picture = [&](const QString &name, const QColor &color) {
            QImage image(16, 12, QImage::Format_RGB32);
            image.fill(color);
            return image.save(cacheDir + QLatin1Char('/') + name);
        };
        const QColor red(220, 30, 30), green(30, 200, 30), blue(30, 30, 220), yellow(220, 220, 30);
        QVERIFY(picture("thumbs/a1.jpg", red) && picture("previews/a1.png", blue));
        QVERIFY(picture("thumbs/a3.jpg", green) && picture("previews/a3.png", yellow));
        for (const char *name : {"originals/a1.heic", "thumbs/a2.jpg", "display/a2.jpg", "originals/a2.mov",
                                 "thumbs/hidden.jpg", "thumbs/deleted.jpg", "thumbs/special.jpg"})
            QVERIFY(write(cacheDir + QLatin1Char('/') + QLatin1String(name), QByteArray("bytes of ") + name));
        // An id that needs encoding, and more cached thumbnails than one result shows.
        const QString special = QStringLiteral("a/b+c=%|d é");
        QString sql = QStringLiteral(
            "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path) VALUES "
            "('t-a1','preview','previews/a1.png'), ('o-a1','original','originals/a1.heic'), "
            "('t-a2','thumb','thumbs/a2.jpg'), ('icloud|a2','display','display/a2.jpg'), "
            "('o-a2','original','originals/a2.mov'), ('t-a3','thumb','thumbs/a3.jpg'), "
            "('t-a3','preview','previews/a3.png'), ('t-hidden','thumb','thumbs/hidden.jpg'), "
            "('t-deleted','thumb','thumbs/deleted.jpg'), ('t-special','thumb','thumbs/special.jpg');");
        const auto addAsset = [&sql](const QString &id, const QString &key) {
            sql += QStringLiteral("INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                                  "thumb_checksum) VALUES ('icloud','m-%1','IMG.JPG','image',16,12,'t-%1');"
                                  "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                  "local_day) VALUES ('icloud','%2','PrimarySync','m-%1',1600000000000,20200913);")
                       .arg(key, id);
        };
        addAsset(special, "special");
        // A thumbnail too big to put in a result (sparse).
        addAsset("big", "big");
        sql += QStringLiteral("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('t-big','thumb','thumbs/big.jpg');");
        QFile big(cacheDir + "/thumbs/big.jpg");
        QVERIFY(big.open(QIODevice::WriteOnly) && big.resize(1024 * 1024 + 1));
        big.close();
        QJsonArray many;
        for (int i = 0; i < 22; ++i) {
            const QString id = QStringLiteral("t%1").arg(i, 2, 10, QLatin1Char('0'));
            addAsset(id, id);
            sql += QStringLiteral("INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
                                  "('t-%1','thumb','thumbs/a1.jpg');").arg(id);
            many << id;
        }
        QVERIFY(execSql(dbPath, sql.toUtf8()));
        const auto snapshot = [&] {
            return fixtures::readFile(dbPath) + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8();
        };
        const QByteArray before = snapshot();

        McpClient mcp;
        QVERIFY(mcp.start(home.path()));
        QVERIFY(!mcp.initialize().isEmpty());
        const auto get = [&](const QJsonArray &ids, const QString &size) {
            return mcp.call("get", {{"ids", ids}, {"size", size}});
        };
        const auto read = [&](const QString &uri) { return mcp.ask("resources/read", {{"uri", uri}}); };
        // "uri mime-type" of what a read answered with, and its bytes.
        const auto contents = [](const QJsonObject &reply, QByteArray *bytes) {
            const QJsonArray all = reply.value("result").toObject().value("contents").toArray();
            const QJsonObject one = all.at(0).toObject();
            *bytes = QByteArray::fromBase64(one.value("blob").toString().toLatin1());
            return all.size() == 1 ? one.value("uri").toString() + ' ' + one.value("mimeType").toString() : QString();
        };
        const auto cached = [&](const char *name) {
            return fixtures::readFile(cacheDir + QLatin1Char('/') + QLatin1String(name));
        };
        const auto idsOf = [](const QJsonValue &list) {
            QStringList ids;
            for (const QJsonValue &value : list.toArray())
                ids << value.toObject().value("id").toString();
            return ids;
        };

        const QJsonArray templates =
            mcp.ask("resources/templates/list").value("result").toObject().value("resourceTemplates").toArray();
        QCOMPARE(templates.size(), 1);
        QCOMPARE(templates.at(0).toObject().value("uriTemplate").toString(), QString("chitra://asset/{id}/{size}"));
        const QString aboutReads = templates.at(0).toObject().value("description").toString();
        QVERIFY2(aboutReads.contains("up to 50 MiB") && !aboutReads.contains("{max_read}"), qPrintable(aboutReads));
        QString aboutGet;
        for (const QJsonValue &tool : mcp.ask("tools/list").value("result").toObject().value("tools").toArray()) {
            if (tool.toObject().value("name").toString() == "get")
                aboutGet = tool.toObject().value("description").toString();
        }
        QVERIFY2(aboutGet.contains("over 50 MiB") && !aboutGet.contains("{max_read}"), qPrintable(aboutGet));
        QCOMPARE(mcp.ask("resources/list").value("result").toObject(), (QJsonObject{{"resources", QJsonArray()}}));
        QCOMPARE(McpClient::errorCode(mcp.ask("resources/list", {{"cursor", "x"}})), -32602);

        // The same photos are had, missed and unknown as with export, under the same names.
        const QJsonArray mixed{"a1", "a3", "a4", "hidden", "deleted", "nope", "a1"};
        for (const QString &size : {QStringLiteral("thumb"), QStringLiteral("preview"), QStringLiteral("original")}) {
            const QJsonObject result = McpClient::data(get(mixed, size));
            const QJsonObject exported = McpClient::data(
                mcp.call("export", {{"ids", mixed}, {"size", size}, {"to", home.filePath("out/" + size)}}));
            QCOMPARE(result.value("not_found").toArray(), (QJsonArray{"hidden", "deleted", "nope"}));
            QCOMPARE(result.value("not_found"), exported.value("not_found"));
            QCOMPARE(result.value("missing"), exported.value("missing"));
            QCOMPARE(result.value("too_large").toArray(), QJsonArray());
            QCOMPARE(idsOf(result.value("files")),
                     size == "original" ? QStringList{"a1"} : (QStringList{"a1", "a3"}));
            QCOMPARE(idsOf(result.value("missing")),
                     size == "original" ? (QStringList{"a3", "a4"}) : QStringList{"a4"});
            const QJsonArray files = result.value("files").toArray(), copies = exported.value("exported").toArray();
            QCOMPARE(files.size(), copies.size());
            for (qsizetype i = 0; i < files.size(); ++i)
                QCOMPARE(files.at(i).toObject().value("name").toString(),
                         QFileInfo(copies.at(i).toObject().value("file").toString()).fileName());
        }

        // Links, and for the small sizes the pictures themselves, each after its link.
        const struct {
            const char *size, *first, *second, *type;
            QColor firstColor, secondColor;
        } small[] = {{"thumb", "thumbs/a1.jpg", "thumbs/a3.jpg", "image/jpeg", red, green},
                     {"preview", "previews/a1.png", "previews/a3.png", "image/png", blue, yellow}};
        for (const auto &c : small) {
            const QJsonObject result = get({"a1", "a3"}, c.size);
            const QJsonArray content = result.value("content").toArray();
            const QJsonArray files = McpClient::data(result).value("files").toArray();
            QCOMPARE(files.size(), 2);
            QCOMPARE(content.size(), 5);
            for (int i = 0; i < 2; ++i) {
                const QByteArray bytes = cached(i ? c.second : c.first);
                const QJsonObject file = files.at(i).toObject();
                const QString name = file.value("name").toString(), uri = file.value("uri").toString();
                QCOMPARE(uri, QStringLiteral("chitra://asset/%1/%2/").arg(i ? "a3" : "a1", c.size)
                             + QString::fromLatin1(QUrl::toPercentEncoding(name)));
                QCOMPARE(file.value("size").toString(), QString(c.size));
                QCOMPARE(file.value("mime_type").toString(), QString(c.type));
                QCOMPARE(file.value("bytes").toInteger(), bytes.size());
                QCOMPARE(content.at(1 + 2 * i).toObject(),
                         (QJsonObject{{"type", "resource_link"}, {"uri", uri}, {"name", name},
                                      {"mimeType", c.type}, {"size", bytes.size()}}));
                const QJsonObject block = content.at(2 + 2 * i).toObject();
                QCOMPARE(block.value("type").toString(), QString("image"));
                QCOMPARE(block.value("mimeType").toString(), QString(c.type));
                const QByteArray sent = QByteArray::fromBase64(block.value("data").toString().toLatin1());
                QCOMPARE(sent, bytes);
                const QImage image = QImage::fromData(sent);
                QCOMPARE(image.size(), QSize(16, 12));
                const QColor pixel = image.pixelColor(8, 6), wanted = i ? c.secondColor : c.firstColor;
                QVERIFY(qAbs(pixel.red() - wanted.red()) < 8 && qAbs(pixel.green() - wanted.green()) < 8
                        && qAbs(pixel.blue() - wanted.blue()) < 8);
            }
        }
        for (const char *size : {"medium", "original"}) {
            const QJsonArray content = get({"a2"}, size).value("content").toArray();
            QCOMPARE(content.size(), 2);
            QCOMPARE(content.at(1).toObject().value("type").toString(), QString("resource_link"));
        }
        const QJsonObject all = get(many, "thumb");
        // They share a name and a capture time: each still gets a name of its own.
        QSet<QString> names;
        for (const QJsonValue &file : McpClient::data(all).value("files").toArray())
            names << file.toObject().value("name").toString();
        QCOMPARE(names.size(), 22);
        QJsonArray content = all.value("content").toArray();
        content.removeFirst();
        QStringList types;
        for (const QJsonValue &block : std::as_const(content))
            types << block.toObject().value("type").toString();
        QStringList wantedTypes;
        for (int i = 0; i < 22; ++i)
            wantedTypes << (i < 20 ? QStringList{"resource_link", "image"} : QStringList{"resource_link"});
        QCOMPARE(types, wantedTypes);
        content = get({"big", "a1"}, "thumb").value("content").toArray();
        QCOMPARE(content.size(), 4); // the text, big's link, a1's link and picture
        QCOMPARE(content.at(2).toObject().value("type").toString(), QString("resource_link"));

        // Each size's own bytes, by the link and by the form without the name.
        const struct {
            const char *id, *size, *file, *type;
        } reads[] = {{"a1", "thumb", "thumbs/a1.jpg", "image/jpeg"},
                     {"a3", "thumb", "thumbs/a3.jpg", "image/jpeg"},
                     {"a1", "preview", "previews/a1.png", "image/png"},
                     {"a2", "medium", "display/a2.jpg", "image/jpeg"},
                     {"a1", "original", "originals/a1.heic", "image/heic"},
                     {"a2", "original", "originals/a2.mov", "video/quicktime"}};
        for (const auto &c : reads) {
            const QString link = McpClient::data(get({c.id}, c.size)).value("files").toArray().at(0).toObject()
                                     .value("uri").toString();
            for (const QString &uri : {link, QStringLiteral("chitra://asset/%1/%2").arg(c.id, c.size)}) {
                QByteArray bytes;
                QCOMPARE(contents(read(uri), &bytes), uri + ' ' + c.type);
                QCOMPARE(bytes, cached(c.file));
            }
        }

        const QString encoded = McpClient::data(get({special}, "thumb")).value("files").toArray().at(0).toObject()
                                    .value("uri").toString();
        QVERIFY2(encoded.startsWith("chitra://asset/a%2Fb%2Bc%3D%25%7Cd%20%C3%A9/thumb/"), qPrintable(encoded));
        QByteArray bytes;
        QCOMPARE(contents(read(encoded), &bytes), encoded + " image/jpeg");
        QCOMPARE(bytes, cached("thumbs/special.jpg"));

        // What may not leave the app has no resource, though its file is cached.
        for (const char *id : {"hidden", "deleted", "nope"}) {
            const QString uri = QStringLiteral("chitra://asset/%1/thumb").arg(id);
            const QJsonObject error = read(uri).value("error").toObject();
            QCOMPARE(error.value("code").toInt(), -32002);
            QCOMPARE(error.value("data").toObject(), (QJsonObject{{"uri", uri}}));
        }
        // Not cached: a read never downloads.
        const QJsonObject uncached = read("chitra://asset/a4/thumb");
        QCOMPARE(McpClient::errorCode(uncached), -32002);
        QVERIFY(uncached.value("error").toObject().value("message").toString().contains("get tool"));
        QVERIFY(mcp.ask("tools/list").value("result").isObject());

        for (const QString uri : {"file://asset/a1/thumb", "chitra://other/a1/thumb", "chitra://asset/a1",
                                  "chitra://asset/a1/large", "chitra://asset//thumb", "chitra://asset/%zz/thumb",
                                  "chitra://asset/a1%/thumb", "chitra://asset/%ff/thumb",
                                  "chitra://asset/a1/thumb/x/y"})
            QVERIFY2(McpClient::errorCode(read(uri)) == -32602, qPrintable(uri));
        QCOMPARE(McpClient::errorCode(mcp.ask("resources/read")), -32602);
        QCOMPARE(McpClient::errorCode(mcp.ask("resources/read", {{"uri", 3}})), -32602);

        QVERIFY(McpClient::errorText(mcp.call("get", {{"ids", QJsonArray{"a1"}}})).contains("size is required"));
        QVERIFY(McpClient::errorText(get({"a1"}, "large")).contains("thumb, preview, medium or original"));
        QVERIFY(McpClient::errorText(mcp.call("get", {{"size", "thumb"}})).contains("ids is required"));
        QVERIFY(McpClient::errorText(get({"-"}, "thumb")).contains("ids"));
        QVERIFY(McpClient::errorText(mcp.call("get", {{"ids", QJsonArray{"a1"}}, {"size", "thumb"}, {"timeout", 0}}))
                    .contains("1 to 86400"));
        QCOMPARE(snapshot(), before);

        // Hidden after its link was given out, and shown again.
        const QString link = McpClient::data(get({"a1"}, "thumb")).value("files").toArray().at(0).toObject()
                                 .value("uri").toString();
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'a1';"));
        QCOMPARE(McpClient::errorCode(read(link)), -32002);
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 0 WHERE asset_id = 'a1';"));
        QCOMPARE(contents(read(link), &bytes), link + " image/jpeg");
        QCOMPARE(bytes, cached("thumbs/a1.jpg"));

        // Over the limit of one read (a sparse file).
        const qint64 size = 50 * 1024 * 1024 + 1;
        QFile large(cacheDir + "/originals/a4.jpg");
        QVERIFY(large.open(QIODevice::WriteOnly) && large.resize(size));
        large.close();
        QVERIFY(execSql(dbPath, "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
                                "('o-a4','original','originals/a4.jpg');"));
        const QJsonObject result = get({"a4"}, "original");
        QCOMPARE(result.value("content").toArray().size(), 1);
        QCOMPARE(McpClient::data(result).value("files").toArray(), QJsonArray());
        QCOMPARE(McpClient::data(result).value("too_large").toArray(),
                 (QJsonArray{QJsonObject{{"id", "a4"}, {"size", "original"}, {"bytes", size},
                                         {"name", "20220101-120000_IMG_4.JPG"}, {"no_link", "CHITRA_OFFLINE is set"}}}));
        const QJsonObject refused = read("chitra://asset/a4/original");
        QCOMPARE(McpClient::errorCode(refused), -32602);
        QVERIFY(refused.value("error").toObject().value("message").toString().contains(QString::number(size)));
        QVERIFY(mcp.ask("ping").value("result").isObject());

        mcp.server.closeWriteChannel();
        QVERIFY(mcp.server.waitForFinished(30000));
        QCOMPARE(mcp.server.exitCode(), 0);
        QCOMPARE(mcp.server.readAllStandardOutput(), QByteArray());
    }

    // --read-only (#597): the tools that act don't exist, whatever the client makes of the hints.
    void mcpReadOnlyHasNoToolThatActs() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(cacheDir + "/thumbs") && QDir().mkpath(home.filePath("run")));
        QVERIFY(writeCliCatalog(dataDir));
        QVERIFY(write(cacheDir + "/thumbs/a1.jpg", "bytes of a1"));
        McpClient mcp;
        QVERIFY(mcp.start(home.path(), {"--read-only"}));
        QVERIFY(mcp.initialize().value("instructions").toString().contains("read-only"));

        QStringList names;
        for (const QJsonValue &value : mcp.ask("tools/list").value("result").toObject().value("tools").toArray()) {
            names << value.toObject().value("name").toString();
            QVERIFY(value.toObject().value("annotations").toObject().value("readOnlyHint").toBool());
        }
        QCOMPARE(names, (QStringList{"search", "info", "albums", "people", "stats", "get", "sync"}));

        // Refused as a tool that doesn't exist, before anything is done.
        const QString to = home.filePath("out");
        const QJsonArray a1{"a1"};
        const auto refusal = [&](const QString &name, const QJsonObject &arguments) {
            const QJsonObject error = mcp.ask("tools/call", {{"name", name}, {"arguments", arguments}}).value("error").toObject();
            return QStringLiteral("%1 %2").arg(error.value("code").toInt()).arg(error.value("message").toString());
        };
        QCOMPARE(refusal("delete", {}), QString("-32602 Unknown tool: delete"));
        QCOMPARE(refusal("export", {{"ids", a1}, {"to", to}}), QString("-32602 Unknown tool: export"));
        QCOMPARE(refusal("show", {{"id", "a1"}}), QString("-32602 Unknown tool: show"));
        QCOMPARE(refusal("propose_album", {{"title", "Trip"}, {"ids", a1}}), QString("-32602 Unknown tool: propose_album"));
        QVERIFY(!QFileInfo::exists(to));

        // The others work, resources too.
        QCOMPARE(cliIds(McpClient::data(mcp.call("search", {{"favorite", true}}))), (QStringList{"a1", "a3"}));
        const QJsonObject read = mcp.ask("resources/read", {{"uri", "chitra://asset/a1/thumb"}});
        const QString blob = read.value("result").toObject().value("contents").toArray().at(0).toObject().value("blob").toString();
        QCOMPARE(QByteArray::fromBase64(blob.toLatin1()), QByteArray("bytes of a1"));
        mcp.server.closeWriteChannel();
        QVERIFY(mcp.server.waitForFinished(30000));

        for (const char *other : {"--setup", "--remove"}) {
            McpClient registering;
            QVERIFY(registering.start(home.path(), {"--read-only", other, "--print"}));
            registering.server.closeWriteChannel();
            QVERIFY(registering.server.waitForFinished(30000));
            QCOMPARE(registering.server.exitCode(), 2);
            QVERIFY(registering.server.readAllStandardError().contains("--read-only"));
        }
    }

    // --max-read-mb (#504): for clients that accept less than 50 MiB in one message.
    void mcpReadLimitCanBeLowered() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        QVERIFY(QDir().mkpath(dataDir) && QDir().mkpath(cacheDir + "/originals") && QDir().mkpath(home.filePath("run")));
        QVERIFY(writeCliCatalog(dataDir));
        const qint64 limit = 1024 * 1024;
        const auto sparse = [&](const QString &name, qint64 size) {
            QFile file(cacheDir + "/originals/" + name);
            return file.open(QIODevice::WriteOnly) && file.resize(size);
        };
        QVERIFY(sparse("a1.heic", limit) && sparse("a4.jpg", limit + 1));
        QVERIFY(execSql(dataDir + "/catalog.db",
                        "INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path) VALUES "
                        "('o-a1','original','originals/a1.heic'), ('o-a4','original','originals/a4.jpg');"));

        McpClient mcp;
        QVERIFY(mcp.start(home.path(), {"--max-read-mb", "1"}));
        QVERIFY(!mcp.initialize().isEmpty());
        const QJsonObject result = mcp.call("get", {{"ids", QJsonArray{"a1", "a4"}}, {"size", "original"}});
        const QJsonArray files = McpClient::data(result).value("files").toArray();
        QCOMPARE(files.size(), 1);
        QCOMPARE(files.at(0).toObject().value("id").toString(), QString("a1"));
        QCOMPARE(McpClient::data(result).value("too_large").toArray(),
                 (QJsonArray{QJsonObject{{"id", "a4"}, {"size", "original"}, {"bytes", limit + 1},
                                         {"name", "20220101-120000_IMG_4.JPG"},
                                         {"no_link", "CHITRA_OFFLINE is set"}}}));
        QStringList links;
        for (const QJsonValue &block : result.value("content").toArray()) {
            if (block.toObject().value("type").toString() == "resource_link")
                links << block.toObject().value("uri").toString();
        }
        QCOMPARE(links, QStringList{files.at(0).toObject().value("uri").toString()});

        const QJsonObject read = mcp.ask("resources/read", {{"uri", links.value(0)}});
        const QString blob = read.value("result").toObject().value("contents").toArray().at(0).toObject()
                                 .value("blob").toString();
        QCOMPARE(QByteArray::fromBase64(blob.toLatin1()).size(), limit);
        const QJsonObject refused = mcp.ask("resources/read", {{"uri", "chitra://asset/a4/original"}});
        QCOMPARE(McpClient::errorCode(refused), -32602);
        const QString message = refused.value("error").toObject().value("message").toString();
        QVERIFY2(message.contains(QString::number(limit + 1)) && message.contains(QString::number(limit) + ' '),
                 qPrintable(message));

        QString aboutGet;
        for (const QJsonValue &tool : mcp.ask("tools/list").value("result").toObject().value("tools").toArray()) {
            if (tool.toObject().value("name").toString() == "get")
                aboutGet = tool.toObject().value("description").toString();
        }
        QVERIFY2(aboutGet.contains("over 1 MiB") && !aboutGet.contains("50 MiB") && !aboutGet.contains("{max_read}"),
                 qPrintable(aboutGet));
        const QString aboutReads = mcp.ask("resources/templates/list").value("result").toObject()
                                       .value("resourceTemplates").toArray().at(0).toObject()
                                       .value("description").toString();
        QVERIFY2(aboutReads.contains("up to 1 MiB") && !aboutReads.contains("{max_read}"), qPrintable(aboutReads));
        mcp.server.closeWriteChannel();
        QVERIFY(mcp.server.waitForFinished(30000));
    }

    // The flag wins over the variable; a bad variable is only reported, a bad flag refused.
    void mcpReadLimitIsValidated() {
        QTemporaryDir home;
        QVERIFY(QDir().mkpath(home.filePath("run")));
        QByteArray errors;
        const auto limit = [&](const QStringList &args, const QString &variable = {}) {
            McpClient mcp;
            if (!mcp.start(home.path(), args, variable) || mcp.initialize().isEmpty())
                return QString("no server");
            const QString text = mcp.ask("resources/templates/list").value("result").toObject()
                                     .value("resourceTemplates").toArray().at(0).toObject()
                                     .value("description").toString();
            mcp.server.closeWriteChannel();
            if (!mcp.server.waitForFinished(30000))
                return QString("still running");
            errors = mcp.server.readAllStandardError();
            return text.section("up to ", 1).chopped(1);
        };
        QCOMPARE(limit({}), QString("50 MiB"));
        QCOMPARE(limit({}, "2"), QString("2 MiB"));
        QCOMPARE(limit({"--max-read-mb", "1"}, "2"), QString("1 MiB"));
        QCOMPARE(limit({"--max-read-mb", "7.5"}), QString("7.5 MiB"));
        QCOMPARE(limit({"--max-read-mb", "7.4"}), QString("7.4 MiB"));
        QCOMPARE(limit({"--max-read-mb", "1.999999"}), QString("1.999999 MiB")); // never rounded up
        for (const char *bad : {"abc", "0", "51", "nan", "inf"}) {
            QCOMPARE(limit({}, bad), QString("50 MiB"));
            QVERIFY2(errors.contains("CHITRA_MCP_MAX_READ_MB") && errors.contains("from 1 to 50"), errors.constData());
        }

        const auto refused = [&](const QStringList &args, const char *named) {
            McpClient mcp;
            if (!mcp.start(home.path(), args))
                return false;
            mcp.server.closeWriteChannel();
            return mcp.server.waitForFinished(30000) && mcp.server.exitStatus() == QProcess::NormalExit
                && mcp.server.exitCode() == 2 && mcp.server.readAllStandardOutput().isEmpty()
                && mcp.server.readAllStandardError().contains(named);
        };
        for (const char *bad : {"abc", "0", "0.5", "51", "nan", "inf", ""})
            QVERIFY2(refused({"--max-read-mb", bad}, "--max-read-mb"), bad);
        QVERIFY(refused({"--max-read-mb", "1", "--setup"}, "--max-read-mb"));
        QVERIFY(refused({"--max-read-mb", "1", "--remove"}, "--max-read-mb"));
    }

    // The application menu's `mcp --setup` (#464): same registration, outcome in a notice.
    void connectAgentsFromTheApp() {
        QTemporaryDir dir;
        const QString bin = dir.filePath("bin"), log = dir.filePath("log");
        QVERIFY(QDir().mkpath(bin));
        const QByteArray oldPath = qgetenv("PATH"), oldHome = qgetenv("HOME");
        const auto restore = qScopeGuard([&] {
            qputenv("PATH", oldPath);
            qputenv("HOME", oldHome);
        });
        qputenv("PATH", bin.toUtf8()); // never the real agents
        qputenv("HOME", dir.path().toUtf8());
        chitra::Backend backend(backendOptions(dir));
        QSignalSpy notices(&backend, &chitra::Backend::noticeChanged);
        const auto connectAgents = [&] {
            backend.clearNotice();
            notices.clear();
            backend.connectAgents();
            backend.connectAgents(); // already running: nothing more
            return QTest::qWaitFor([&] { return !notices.isEmpty(); }, 60000);
        };
        const auto calls = [&] {
            const QStringList lines = QString::fromUtf8(fixtures::readFile(log)).split('\n', Qt::SkipEmptyParts);
            QFile::remove(log);
            return lines;
        };
        const QString add = " chitra -- " + QCoreApplication::applicationFilePath() + " mcp";

        QVERIFY(connectAgents());
        QCOMPARE(backend.errorMessage(), "No AI agent found. Install Claude Code or Codex, then try again.");
        QCOMPARE(calls(), QStringList());

        QVERIFY(fixtures::fakeAgent(dir.path(), "codex"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.noticeMessage(), "Chitra is connected to Codex. Start a new agent session to use it.");
        QCOMPARE(calls(), (QStringList{"codex mcp get chitra", "codex mcp add" + add}));

        QVERIFY(fixtures::fakeAgent(dir.path(), "claude"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.noticeMessage(),
                 "Chitra is connected to Claude Code and Codex. Start a new agent session to use it.");
        QCOMPARE(calls(), (QStringList{"claude mcp remove --scope user chitra", "claude mcp add --scope user" + add,
                                       "codex mcp get chitra", "codex mcp add" + add}));

        const auto breakAgent = [&](const QString &name) {
            QFile file(bin + '/' + name);
            return file.open(QIODevice::WriteOnly | QIODevice::Truncate) && file.write("#!/bin/sh\nexit 1\n") > 0;
        };
        QVERIFY(breakAgent("claude"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.errorMessage(), "Couldn’t connect Chitra to Claude Code.");
        QVERIFY(breakAgent("codex"));
        QVERIFY(connectAgents());
        QCOMPARE(backend.errorMessage(), "Couldn’t connect Chitra to Claude Code or Codex.");
    }

    void mcpSetupRegistersWithAgents() {
        QTemporaryDir home;
        const QString bin = home.filePath("bin"), log = home.filePath("log");
        QVERIFY(QDir().mkpath(bin));
        QString out, err;
        const auto run = [&](const QStringList &args) {
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home.path());
            env.insert("PATH", bin); // never the real agents
            process.setProcessEnvironment(env);
            process.start(QCoreApplication::applicationDirPath() + "/chitra", QStringList{"mcp"} + args);
            if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            out = QString::fromUtf8(process.readAllStandardOutput());
            err = QString::fromUtf8(process.readAllStandardError());
            return process.exitCode();
        };
        const auto calls = [&] {
            const QStringList lines = QString::fromUtf8(fixtures::readFile(log)).split('\n', Qt::SkipEmptyParts);
            QFile::remove(log);
            return lines;
        };
        QString binary = QFileInfo(QCoreApplication::applicationDirPath() + "/chitra").canonicalFilePath();

        // Neither installed: the commands to type, and nothing to run.
        QCOMPARE(run({"--setup"}), 1);
        QVERIFY2(out.contains("claude mcp add --scope user chitra -- ") && out.contains("codex mcp add chitra -- ")
                     && out.contains("[mcp_servers.chitra]") && out.contains(binary), qPrintable(out + err));
        QVERIFY(err.contains("claude or codex"));

        QVERIFY(fixtures::fakeAgent(home.path(), "claude") && fixtures::fakeAgent(home.path(), "codex"));
        QCOMPARE(run({"--setup", "--print"}), 0);
        QVERIFY(out.contains("{\"mcpServers\":{\"chitra\":{\"command\":\"" + binary + "\",\"args\":[\"mcp\"]}}}"));
        QCOMPARE(calls(), QStringList());

        const QString add = " chitra -- " + binary + " mcp";
        QCOMPARE(run({"--setup"}), 0);
        QCOMPARE(calls(), (QStringList{"claude mcp remove --scope user chitra", "claude mcp add --scope user" + add,
                                       "codex mcp get chitra", "codex mcp add" + add}));
        QVERIFY2(out.count(": added the chitra server") == 2, qPrintable(out + err));
        // Again: replaced, not duplicated or refused.
        QCOMPARE(run({"--setup", "all"}), 0);
        QCOMPARE(calls().size(), 4);
        QVERIFY2(out.count(": replaced the chitra server") == 2, qPrintable(out + err));

        // A `chitra` on PATH that links to this binary outlives an update: register that.
        QVERIFY(QFile::link(binary, bin + "/chitra"));
        QCOMPARE(run({"--setup", "codex"}), 0);
        QCOMPARE(calls().last(), "codex mcp add chitra -- " + bin + "/chitra mcp");

        QCOMPARE(run({"--remove"}), 0);
        QCOMPARE(calls(), (QStringList{"claude mcp remove --scope user chitra", "codex mcp remove chitra"}));
        QVERIFY(QFile::remove(bin + "/claude"));
        QCOMPARE(run({"--setup", "claude"}), 1);
        QVERIFY(out.contains("claude mcp add"));
        QCOMPARE(calls(), QStringList());

        for (const QStringList &usage : {QStringList{"--setup", "gemini"}, QStringList{"--setup", "--remove"},
                                         QStringList{"claude"}, QStringList{"--print"}, QStringList{"--bogus"}})
            QCOMPARE(run(usage), 2);
    }

    // Nothing here has a running app: the service name follows XDG_DATA_HOME.
    void cliExportCopiesCachedFiles() {
        QTemporaryDir home;
        const QString dataDir = home.filePath("data/chitra"), cacheDir = home.filePath("cache/chitra");
        const QString dbPath = dataDir + "/catalog.db";
        const QString to = home.filePath("out/new");
        QVERIFY(QDir().mkpath(dataDir));
        QVERIFY(writeCliCatalog(dataDir));
        const auto write = [](const QString &path, const QByteArray &bytes) {
            QDir().mkpath(QFileInfo(path).absolutePath());
            QFile file(path);
            return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size();
        };
        const auto read = [](const QString &path) {
            QFile file(path);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray("(unreadable)");
        };
        QVERIFY(write(home.filePath("cache/outside.jpg"), "outside the cache"));
        for (const char *name : {"thumbs/a1.jpg", "originals/a1.heic", "display/a2.jpg", "originals/a2.mov", "previews/a3.png",
                                 "thumbs/a4.jpg", "thumbs/east.jpg", "thumbs/west.jpg", "thumbs/s1.jpg",
                                 "thumbs/hidden.jpg", "thumbs/deleted.jpg"})
            QVERIFY(write(cacheDir + QLatin1Char('/') + QLatin1String(name), QByteArray("bytes of ") + name));
        QVERIFY(QDir().mkpath(cacheDir + "/display"));
        QVERIFY(QFile::link(home.filePath("cache/outside.jpg"), cacheDir + "/display/a4.jpg"));
        QVERIFY(execSql(dbPath,
            "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES "
            "('o-a1','original','originals/a1.heic'), ('icloud|a2','display','display/a2.jpg'), "
            "('o-a2','original','originals/a2.mov'), ('t-a3','preview','previews/a3.png'), "
            "('t-a4','thumb','thumbs/a4.jpg'), ('icloud|a4','display','display/a4.jpg'), "
            "('t-east','thumb','thumbs/east.jpg'), ('t-west','thumb','thumbs/west.jpg'), "
            "('t-s1','thumb','thumbs/s1.jpg'), ('t-hidden','thumb','thumbs/hidden.jpg'), "
            "('t-deleted','thumb','thumbs/deleted.jpg');"
            // Names that try to leave the folder; and two photos of one name and time.
            "UPDATE masters SET filename = '../../../escape.jpg' WHERE master_id = 'm-a4';"
            "UPDATE masters SET filename = '/etc/absolute.jpg' WHERE master_id = 'm-s1';"
            "UPDATE masters SET filename = 'SAME.JPG' WHERE master_id IN ('m-east', 'm-west');"
            "UPDATE assets SET capture_epoch_ms = 0 WHERE asset_id IN ('east', 'west');"));
        const auto snapshot = [&] { return read(dbPath) + QFileInfo(dbPath).lastModified().toString(Qt::ISODateWithMs).toUtf8(); };
        const QByteArray before = snapshot();

        QByteArray out, err;
        const auto run = [&](const QStringList &args, const QByteArray &input = {}) {
            // (offscreen and without a bus, so that `show` can't reach the desktop whatever it does)
            QProcess process;
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", home.path());
            env.insert("XDG_DATA_HOME", home.filePath("data"));
            env.insert("XDG_CACHE_HOME", home.filePath("cache"));
            env.insert("XDG_CONFIG_HOME", home.filePath("config"));
            for (const char *name : {"DISPLAY", "WAYLAND_DISPLAY"})
                env.remove(QLatin1String(name));
            env.insert("QT_QPA_PLATFORM", "offscreen");
            env.insert("DBUS_SESSION_BUS_ADDRESS", "unix:path=" + home.filePath("no-bus"));
            env.insert("CHITRA_OFFLINE", "1");
            process.setProcessEnvironment(env);
            process.start(QCoreApplication::applicationDirPath() + "/chitra", args);
            process.write(input);
            process.closeWriteChannel();
            if (!process.waitForFinished(60000) || process.exitStatus() != QProcess::NormalExit)
                return -1;
            out = process.readAllStandardOutput();
            err = process.readAllStandardError();
            return process.exitCode();
        };
        const auto json = [&] { return QJsonDocument::fromJson(out).object(); };
        // "id size file" per exported photo, with each file checked against its cached one.
        const auto exported = [&] {
            QStringList lines;
            for (const QJsonValue &value : json().value("exported").toArray()) {
                const QJsonObject o = value.toObject();
                const QFileInfo file(o.value("file").toString());
                if (file.absolutePath() != to || file.size() != o.value("bytes").toInteger())
                    lines << "wrong: " + file.filePath();
                lines << QStringList{o.value("id").toString(), o.value("size").toString(), file.fileName()}.join(' ');
            }
            return lines;
        };

        // By default the best still up to medium: never the original, nor a link out of the cache.
        QCOMPARE(run({"export", "a1", "a2", "a3", "a4", "s1", "--to", to, "--json"}), 0);
        QCOMPARE(json().value("to").toString(), to);
        QCOMPARE(exported(), (QStringList{"a1 thumb 20240310-050000_IMG[31m.jpg", "a2 medium 20240501-130000_IMG_2.jpg",
                                          "a3 preview 20230701-140000_IMG_3.PNG", "a4 thumb 20220101-120000_escape.jpg",
                                          "s1 thumb 20240601-120000_absolute.jpg"}));
        QCOMPARE(read(to + "/20240310-050000_IMG[31m.jpg"), QByteArray("bytes of thumbs/a1.jpg"));
        QCOMPARE(read(to + "/20240501-130000_IMG_2.jpg"), QByteArray("bytes of display/a2.jpg"));
        QCOMPARE(read(to + "/20230701-140000_IMG_3.PNG"), QByteArray("bytes of previews/a3.png"));
        QCOMPARE(read(to + "/20220101-120000_escape.jpg"), QByteArray("bytes of thumbs/a4.jpg"));
        QCOMPARE(QDir(home.path()).entryList({"*escape*"}, QDir::Files), QStringList());

        // Ids from a pipe; the original keeps its own type. What isn't cached is missing.
        QCOMPARE(run({"export", "-", "--to", to, "--size", "original", "--json"}, "a1\n\n a2 \na1\na3\n"), 3);
        QCOMPARE(exported(), (QStringList{"a1 original 20240310-050000_IMG[31m.HEIC", "a2 original 20240501-130000_IMG_2.MOV"}));
        QCOMPARE(read(to + "/20240501-130000_IMG_2.MOV"), QByteArray("bytes of originals/a2.mov"));
        QCOMPARE(json().value("missing").toArray().size(), 1);
        QCOMPARE(json().value("missing").toArray().at(0).toObject().value("id").toString(), QString("a3"));
        QVERIFY2(err.contains("CHITRA_OFFLINE is set"), err.constData());
        // The link leaving the cache counts as not cached.
        QCOMPARE(run({"export", "a4", "--to", to, "--size", "medium", "--json"}), 3);
        QCOMPARE(exported(), QStringList());
        QCOMPARE(json().value("missing").toArray().size(), 1);

        // Hidden, deleted and unknown photos can't be told apart, and are never exported.
        QCOMPARE(run({"export", "hidden", "deleted", "nope", "u1", "--to", to, "--json"}), 3);
        QCOMPARE(exported(), QStringList());
        QCOMPARE(json().value("not_found").toArray(), (QJsonArray{"hidden", "deleted", "nope", "u1"}));
        QCOMPARE(json().value("missing").toArray(), QJsonArray());

        // One name for two photos, then for files already there: nothing is overwritten...
        QCOMPARE(run({"export", "east", "west", "--to", to, "--json"}), 0);
        QCOMPARE(exported(), (QStringList{"east thumb undated_SAME.JPG", "west thumb undated_SAME_2.JPG"}));
        QVERIFY(write(to + "/undated_SAME.JPG", "the user's"));
        QCOMPARE(run({"export", "west", "--to", to, "--json"}), 0);
        QCOMPARE(exported(), QStringList{"west thumb undated_SAME_3.JPG"});
        QCOMPARE(read(to + "/undated_SAME.JPG"), QByteArray("the user's"));
        // ... without --force, which still keeps the two photos apart and doesn't write through a link.
        QVERIFY(write(home.filePath("target.jpg"), "linked"));
        QVERIFY(QFile::remove(to + "/undated_SAME_2.JPG") && QFile::link(home.filePath("target.jpg"), to + "/undated_SAME_2.JPG"));
        QCOMPARE(run({"export", "east", "west", "--to", to, "--force", "--json"}), 0);
        QCOMPARE(exported(), (QStringList{"east thumb undated_SAME.JPG", "west thumb undated_SAME_2.JPG"}));
        QCOMPARE(read(to + "/undated_SAME.JPG"), QByteArray("bytes of thumbs/east.jpg"));
        QCOMPARE(read(to + "/undated_SAME_2.JPG"), QByteArray("bytes of thumbs/west.jpg"));
        QCOMPARE(read(home.filePath("target.jpg")), QByteArray("linked"));

        // Plain output, and mistakes.
        QCOMPARE(run({"export", "a2", "hidden", "--to", to, "--force"}), 3);
        QVERIFY2(out == "a2  medium  " + to.toUtf8() + "/20240501-130000_IMG_2.jpg\n", out.constData());
        QVERIFY2(err.contains("no photo with id hidden"), err.constData());
        QCOMPARE(run({"export", "a2", "--to", to + "/undated_SAME.JPG/sub"}), 1);
        for (const QStringList &usage : {QStringList{"export", "a1"}, QStringList{"export", "--to", to},
                                         QStringList{"export", "a1", "--to", to, "--size", "huge"},
                                         QStringList{"export", "a1", "--to", to, "--timeout", "0"}, QStringList{"show"},
                                         QStringList{"show", "a1", "a2"}}) {
            QCOMPARE(run(usage), 2);
            QVERIFY2(out.isEmpty() && !err.isEmpty(), qPrintable(usage.join(' ')));
        }
        QCOMPARE(run({"show", "hidden"}), 1);
        QVERIFY2(err.contains("no photo with id hidden"), err.constData());

        // Nothing to write leaves no folder behind, and doesn't remove one that was there.
        QCOMPARE(run({"export", "nope", "--to", home.filePath("fresh/deeper"), "--json"}), 3);
        QCOMPARE(json().value("not_found").toArray(), QJsonArray{"nope"});
        QVERIFY(!QFileInfo::exists(home.filePath("fresh")));
        QVERIFY(QDir().mkpath(home.filePath("kept")));
        QCOMPARE(run({"export", "nope", "--to", home.filePath("kept")}), 3);
        QVERIFY(QFileInfo::exists(home.filePath("kept")));

        QCOMPARE(snapshot(), before);
        QCOMPARE(QFileInfo(dbPath + "-wal").size(), 0);

        // A HEIC that iCloud served as the display JPEG is named for what it is, and a "%1" in
        // a filename is only text.
        QVERIFY(write(cacheDir + "/display/a2.jpg", QByteArray("\0\0\0\x18" "ftypheic\0\0\0\0", 16)));
        QVERIFY(execSql(dbPath, "UPDATE masters SET filename = 'IMG%1%3.jpg' WHERE master_id IN ('m-east', 'm-west');"));
        QCOMPARE(run({"export", "a2", "east", "west", "--to", to, "--json"}), 0);
        QCOMPARE(exported(), (QStringList{"a2 medium 20240501-130000_IMG_2.heic", "east thumb undated_IMG%1%3.jpg",
                                          "west thumb undated_IMG%1%3_2.jpg"}));

        // #628: a photo from before 1970 has its date in the name.
        QVERIFY(execSql(dbPath, "UPDATE assets SET capture_epoch_ms = -362784600000 WHERE asset_id = 'west';"));
        QCOMPARE(run({"export", "west", "--to", to, "--json"}), 0);
        QCOMPARE(exported(), QStringList{"west thumb 19580703-143000_IMG%1%3.jpg"});

        // A copy that fails (the cached "file" is a folder) leaves the link it would replace.
        const QString link = to + "/20240501-130000_IMG_2.jpg";
        QVERIFY(QFile::remove(cacheDir + "/display/a2.jpg") && QDir().mkpath(cacheDir + "/display/a2.jpg"));
        QVERIFY(QFile::remove(link) && QFile::link(home.filePath("target.jpg"), link));
        QCOMPARE(run({"export", "a2", "--to", to, "--size", "medium", "--force", "--json"}), 3);
        QCOMPARE(QFileInfo(link).symLinkTarget(), home.filePath("target.jpg"));
        QCOMPARE(read(home.filePath("target.jpg")), QByteArray("linked"));
        QCOMPARE(QDir(to).entryList({".chitra*"}, QDir::Files | QDir::Hidden), QStringList());

        // Another version that sync cached where iCloud lists no original isn't passed off as one,
        // and a photo whose deletion waits for the user's review doesn't leave the app.
        QVERIFY(execSql(dbPath, "UPDATE masters SET original_checksum = '' WHERE master_id = 'm-a1';"
                                "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('icloud|a1', 'original', 'originals/a1.heic');"
                                "INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', 'a4', 1);"));
        QCOMPARE(run({"export", "a1", "a4", "--to", to, "--size", "original", "--json"}), 3);
        QCOMPARE(exported(), QStringList());
        QVERIFY2(out.contains("lists no original"), out.constData());
        QCOMPARE(json().value("not_found").toArray(), QJsonArray{"a4"});
        // ...and `info` doesn't call it the original either.
        QCOMPARE(run({"info", "a1", "--json"}), 0);
        const QJsonObject files = json().value("assets").toArray().first().toObject().value("files").toObject();
        QVERIFY(files.contains("original") && files.value("original").isNull());
        QVERIFY(files.value("thumb").isString());
    }

    // Any program can send these over the bus, without the checks `chitra show` makes.
    void externalRequestsCantReachHiddenPhotos() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(writeCliCatalog(dir.filePath("data")));
        QVERIFY(execSql(dir.filePath("data/catalog.db"),
                        "INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', 'a3', 1);"));
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        chitra::SingleInstance instance; // not on the bus
        backend.serve(&instance);
        for (const char *key : {"icloud|hidden", "icloud|deleted", "icloud|a3", "icloud|nope", "upload|u1", "icloud_shared|a1"}) {
            const QString text = QLatin1String(key);
            instance.handleOpen({chitra::showUri(text)}, {});
            QVERIFY2(!backend.viewerOpen(), key);
        }
        // The same requests for photos the user can see.
        for (const char *key : {"icloud|a1", "icloud_shared|s1"}) {
            const QString text = QLatin1String(key);
            instance.handleOpen({chitra::showUri(text)}, {});
            QCOMPARE(backend.viewerAsset().value("compositeKey").toString(), text);
        }
        // The app's own views still open them.
        backend.closeViewer();
        backend.openViewerForKeys({"icloud|deleted"});
        QVERIFY(backend.viewerOpen());
    }

    void cliFindsSyncExecutable() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("build"));
        QVERIFY(QDir(dir.path()).mkpath("sync/.venv/bin"));
        const QString fakeSync = dir.path() + "/sync/.venv/bin/chitra-sync";
        QVERIFY(write(fakeSync, "#!/bin/sh\nexit 0\n"));
        QVERIFY(QFile::setPermissions(fakeSync, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        qunsetenv("CHITRA_SYNC_BIN");
        QCOMPARE(cli::findSyncExecutable(dir.path() + "/build"), fakeSync);
        QVERIFY(QDir(dir.path()).mkpath("build/container/qa-pr"));
        QCOMPARE(cli::findSyncExecutable(dir.path() + "/build/container/qa-pr"), fakeSync);

        const QString overrideBin = dir.path() + "/custom-sync";
        QVERIFY(write(overrideBin, "#!/bin/sh\nexit 0\n"));
        QVERIFY(QFile::setPermissions(overrideBin, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("CHITRA_SYNC_BIN", overrideBin.toUtf8());
        QCOMPARE(cli::findSyncExecutable(dir.path() + "/build"), overrideBin);
        qunsetenv("CHITRA_SYNC_BIN");
    }
};

CHITRA_TEST_CLASS(CliTests)

#include "chitra_tests_cli.moc"
