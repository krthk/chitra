// Core tests: the photos taken around a town, below those named after it (#894): which and in what order, the grid's
// section for them, and the towns that only have photos near them. Run with `chitra_tests NearbyTests [testFunction...]`.
#include "chitra_test_support.h"
#include "searchcontroller.h"
#include "searchsuggestions.h"
#include "townnames.h"

#include <QAbstractItemModelTester>
#include <QSettings>
#include <QSignalSpy>

#include <random>

namespace {

// A library of 11 photos, one a day, from 3 January 2025 back: row i is i days before. Around Solvang, California,
// where no photo is named after Buellton, which is 5 km away.
struct TownLibrary {
    struct Spot {
        double lat, lon;
        const char *town; // as the info panel names it
    };
    QVector<Spot> spots{
        {34.5960, -120.1380, "Solvang"},
        {34.6680, -120.1150, "Los Olivos"}, // 8 km from Solvang
        {34.6150, -120.0800, "Santa Ynez"}, // 6 km
        {34.5955, -120.1370, "Solvang"},
        {34.6140, -120.0790, "Santa Ynez"},
        {34.7440, -120.2780, "Los Alamos"}, // 21 km
        {34.5958, -120.4170, "Lompoc"},     // 25.6 km west of Solvang's point: 24.9 of its edge
        {34.5958, -120.4205, "Lompoc"},     // and 25.9: 25.2
        {34.6000, -120.1000, nullptr},      // not named yet
        {37.3350, -121.8900, "San Jose"},
        {0, 0, nullptr},                    // without a location
    };
    QTemporaryDir dir;
    chitra::Backend::Options opts = backendOptions(dir);
    QVector<SyncRow> rows;

    QString dbPath() const { return QDir(opts.dataDir).filePath("catalog.db"); }
    QByteArray at(int row, double lat, double lon) const {
        return QStringLiteral("UPDATE assets SET latitude = %1, longitude = %2 WHERE asset_id = '%3';")
            .arg(lat, 0, 'f', 4).arg(lon, 0, 'f', 4).arg(rows[row].id).toUtf8();
    }
    bool make() {
        rows = syncRows("s", QDate(2025, 1, 3), int(spots.size()), 1);
        if (!QDir().mkpath(opts.dataDir) || !seedICloudCatalog(dbPath(), rows))
            return false;
        QByteArray sql;
        for (int i = 0; i < spots.size(); ++i) {
            if (spots[i].lat != 0)
                sql += at(i, spots[i].lat, spots[i].lon);
        }
        if (!execSql(dbPath(), sql) || !name())
            return false;
        chitra::Basemap map;
        for (int i = 0; i < spots.size(); ++i) {
            if (spots[i].town && map.nearestTownName(spots[i].lat, spots[i].lon) != spots[i].town) {
                qWarning("row %d is in %s", i, qPrintable(map.nearestTownName(spots[i].lat, spots[i].lon)));
                return false;
            }
            if (!spots[i].town
                && !execSql(dbPath(), "DELETE FROM asset_towns WHERE asset_row = (SELECT rowid FROM assets WHERE asset_id = '" + rows[i].id.toUtf8() + "');"))
                return false;
        }
        return true;
    }
    bool name() {
        chitra::Basemap map;
        return chitra::townnames::fill(dbPath(), map, [] { return false; }).error.isEmpty();
    }
    QString numbers(const QStringList &ids) const {
        QStringList out;
        for (const QString &id : ids)
            out << QString::number(std::find_if(rows.cbegin(), rows.cend(), [&](const SyncRow &row) { return row.id == id; }) - rows.cbegin());
        return out.join(' ');
    }
    // "own | nearby", by row.
    QString found(const chitra::query::Filters &filters) const {
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        QString error;
        if (!catalog.open(&error))
            return error;
        const chitra::query::Found all = catalog.find(filters, nullptr, {}, std::numeric_limits<int>::max(), [] { return false; }, &error);
        const auto list = [&](const chitra::query::Matches &matches) {
            QStringList ids;
            for (const auto &photo : matches.photos)
                ids << photo.id;
            return matches.total == ids.size() ? numbers(ids) : QString("total %1").arg(matches.total);
        };
        return error.isEmpty() ? list(all.photos) + " | " + list(all.nearby) : error;
    }
    // The rows the grid shows, by number, with "|" where the section begins.
    QString shown(chitra::Backend &backend) const {
        const chitra::SnapshotPtr snap = backend.rowModel()->snapshot();
        QStringList own, nearby;
        for (int i = 0; snap && i < snap->size(); ++i)
            (i < snap->ownCount() ? own : nearby) << snap->photo(i).assetId();
        return numbers(own) + " | " + numbers(nearby);
    }
};

chitra::MapTown townNear(const QString &name, double lat, double lon) {
    chitra::Basemap map;
    for (const chitra::MapTown &town : map.townsNamed(name)) {
        if (chitra::haversineKm(town.lat, town.lon, lat, lon) < 30)
            return town;
    }
    return {};
}

bool searchEnds(chitra::SearchController *search) {
    return QTest::qWaitFor([&] { return !search->isRunning(); }, kWorkerMs);
}

// A search's snapshot: photos of these days, newest first, and nearby ones of theirs, in that order.
struct Shot {
    int id;
    int day;
};
chitra::SnapshotPtr snapshotOf(QVector<Shot> own, const QVector<Shot> &nearby, bool ranked, const QString &town = "Solvang") {
    if (!ranked)
        std::sort(own.begin(), own.end(), [](const Shot &a, const Shot &b) { return a.day != b.day ? a.day > b.day : a.id > b.id; });
    chitra::SnapshotPtr snap = chitra::makeSnapshot();
    const auto add = [&](const Shot &shot) {
        chitra::LightAsset a;
        a.sourceId = "icloud";
        a.assetId = QStringLiteral("p%1").arg(shot.id, 5, 10, QLatin1Char('0'));
        a.localDay = shot.day;
        a.captureEpochMs = qint64(shot.day) * 100000 + shot.id;
        snap->add(a);
    };
    for (const Shot &shot : own)
        add(shot);
    snap->ranked = ranked;
    snap->nearbyFrom = snap->size();
    snap->nearbyTown = town;
    for (const Shot &shot : nearby)
        add(shot);
    snap->rebuildDays();
    snap->loaded = snap->size();
    return snap;
}

QString rowText(const chitra::PhotoRowModel &model, int row) {
    const QModelIndex at = model.index(row);
    using Model = chitra::PhotoRowModel;
    QStringList photos;
    for (const QVariant &tile : at.data(Model::RowTilesRole).toList())
        photos << tile.value<chitra::GridTile>().compositeKey.section('|', 1) + '@' + QString::number(tile.value<chitra::GridTile>().flatIndex);
    return at.data(Model::IsHeaderRole).toBool()
        ? QStringLiteral("[%1 %2 %3]").arg(at.data(Model::HeaderLabelRole).toString()).arg(at.data(Model::HeaderCountRole).toInt()).arg(photos.size())
        : at.data(Model::HeaderLabelRole).toString() + photos.join(' ');
}

QStringList rowTexts(const chitra::PhotoRowModel &model) {
    QStringList out;
    for (int row = 0; row < model.rowCount(); ++row)
        out << rowText(model, row);
    return out;
}

} // namespace

class NearbyTests : public ChitraTestBase {
    Q_OBJECT
private slots:
    void init() { QLocale::setDefault(QLocale("en_US")); } // for the "and" of a recent search
    void cleanup() { QLocale::setDefault(QLocale::system()); }

    // The towns of the map by name and by distance are those a look at every one gives.
    void theMapFindsTownsByNameAndDistance() {
        chitra::Basemap map;
        QVector<chitra::MapTown> all;
        map.eachTown([&](QByteArrayView name, double lat, double lon, double reachKm) { all.append({QString::fromUtf8(name), lat, lon, reachKm}); });
        QVERIFY(all.size() > 100000);
        const auto listed = [](const QVector<chitra::MapTown> &towns) {
            QStringList out;
            for (const chitra::MapTown &town : towns)
                out << QStringLiteral("%1 %2 %3 %4").arg(town.name).arg(town.lat, 0, 'f', 6).arg(town.lon, 0, 'f', 6).arg(town.reachKm);
            out.sort();
            return out;
        };
        for (const char *name : {"Solvang", "Springfield", "São Paulo", "Nowhere at all"}) {
            QVector<chitra::MapTown> named;
            std::copy_if(all.cbegin(), all.cend(), std::back_inserter(named), [&](const chitra::MapTown &town) { return town.name == QString::fromUtf8(name); });
            QCOMPARE(listed(map.townsNamed(QString::fromUtf8(name))), listed(named));
        }
        QVERIFY(map.townsNamed("Springfield").size() > 5);
        QCOMPARE(map.townsNamed("solvang").size(), 0); // as asset_towns has it
        // Also across the 180th meridian (Fiji) and close to a pole (Svalbard).
        for (const auto &[lat, lon, km] : {std::tuple{34.5958, -120.1377, 45.0}, std::tuple{-16.8, 179.95, 120.0}, std::tuple{78.2, 15.6, 300.0}}) {
            QVector<chitra::MapTown> within;
            for (const chitra::MapTown &town : std::as_const(all)) {
                if (chitra::haversineKm(lat, lon, town.lat, town.lon) <= km)
                    within << town;
            }
            QVERIFY(!within.isEmpty());
            QCOMPARE(listed(map.townsWithin(lat, lon, km)), listed(within));
        }
    }

    void photosAroundATownFollowItsOwn() {
        TownLibrary library;
        QVERIFY(library.make());
        using Filters = chitra::query::Filters;
        Filters solvang;
        solvang.towns << "Solvang";
        // Its own by date; around it by the distance of the towns they are named after, newest first in each, and last
        // what has no name. Within 25 km of its edge, not of its point.
        QCOMPARE(library.found(solvang), QString("0 3 | 2 4 1 5 6 8"));

        // The other chips narrow both.
        Filters some = solvang;
        some.from = QDate(2024, 12, 30);
        some.to = QDate(2025, 1, 2);
        QCOMPARE(library.found(some), QString("3 | 2 4 1"));
        QVERIFY(execSql(library.dbPath(), "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('" + library.rows[0].id.toUtf8() + "', '"
                                              + library.rows[5].id.toUtf8() + "', '" + library.rows[9].id.toUtf8() + "');"));
        some = solvang;
        some.favorite = true;
        QCOMPARE(library.found(some), QString("0 | 5"));
        QVERIFY(execSql(library.dbPath(), "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id IN ('" + library.rows[3].id.toUtf8() + "', '"
                                              + library.rows[4].id.toUtf8() + "');"));
        some = solvang;
        some.library = chitra::Library::Shared;
        QCOMPARE(library.found(some), QString("3 | 4"));

        // None of its own among them: those around it all the same.
        some = solvang;
        some.from = some.to = QDate(2024, 12, 29);
        QCOMPARE(library.found(some), QString(" | 5"));

        // Hidden and deleted photos are in neither.
        QVERIFY(execSql(library.dbPath(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + library.rows[2].id.toUtf8() + "';"
                                          "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + library.rows[3].id.toUtf8() + "';"));
        QCOMPARE(library.found(solvang), QString("0 | 4 1 5 6 8"));
        // A photo that moved is named after nothing until it is named again.
        QVERIFY(execSql(library.dbPath(), library.at(0, 34.5970, -120.1390)));
        QCOMPARE(library.found(solvang), QString(" | 4 1 5 0 6 8").replace(" 0 6 8", " 6 0 8"));
    }

    void severalTownsAndOtherPlaces() {
        TownLibrary library;
        QVERIFY(library.make());
        using Filters = chitra::query::Filters;
        // Near either, by the distance to the closer: Los Alamos is 17 km from Los Olivos.
        Filters two;
        two.towns << "Solvang" << "Los Olivos";
        QCOMPARE(library.found(two), QString("0 1 3 | 2 4 5 6 8"));
        two.towns = QStringList{"Lompoc", "Los Alamos"};
        QCOMPARE(library.found(two), QString("5 6 7 | 1 0 3 2 4 8"));
        // A town that no photo is named after, alone: every photo near it, the closest town first.
        Filters buellton;
        buellton.around << townNear("Buellton", 34.6, -120.2);
        QCOMPARE(buellton.around.first().name, QString("Buellton"));
        QCOMPARE(library.found(buellton), QString(" | 0 3 1 2 4 5 6 7 8"));
        // And with another town.
        buellton.towns << "San Jose";
        QCOMPARE(library.found(buellton), QString("9 | 0 3 1 2 4 5 6 7 8"));
        buellton.towns = QStringList{"Solvang"};
        QCOMPARE(library.found(buellton), QString("0 3 | 2 4 1 5 6 7 8"));
        // A country or state is enough by itself, and what has no location is near nothing.
        chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
        QString error;
        QVERIFY(catalog.open(&error));
        const auto places = catalog.names(&error).places;
        const auto california = std::find_if(places.cbegin(), places.cend(), [](const auto &place) { return place.label == "California"; });
        QVERIFY(california != places.cend());
        Filters state;
        state.regions << california->region;
        QCOMPARE(library.found(state), QString("0 1 2 3 4 5 6 7 8 9 | "));
        state.towns << "Solvang";
        QCOMPARE(library.found(state), QString("0 1 2 3 4 5 6 7 8 9 | "));
        Filters nowhere;
        nowhere.noLocation = true;
        QCOMPARE(library.found(nowhere), QString("10 | "));
        QCOMPARE(library.found({}), QString("0 1 2 3 4 5 6 7 8 9 10 | "));
    }

    // A town chip is a name, which several towns can have: those around the town that the photos found are of.
    void townsOfOneNameAreTheOnesOfThePhotos() {
        TownLibrary library;
        library.spots = {
            {39.8010, -89.6440, "Springfield"}, // Illinois
            {39.6760, -89.7040, "Chatham"},     // 15 km from it
            {37.1200, -93.4800, "Republic"},    // 16 km from the one in Missouri
        };
        QVERIFY(library.make());
        chitra::query::Filters springfield;
        springfield.towns << "Springfield";
        QCOMPARE(library.found(springfield), QString("0 | 1"));

        // With a photo in the other one too, both; by the distance to the closer one.
        library.spots << TownLibrary::Spot{37.2090, -93.2920, "Springfield"};
        library.dir.remove();
        QVERIFY(library.make());
        QCOMPARE(library.found(springfield), QString("0 3 | 2 1"));
        // But not of one that none of the photos found are of.
        springfield.from = QDate(2025, 1, 1);
        QCOMPARE(library.found(springfield), QString("0 | 1"));
        // None is found: around both.
        springfield.from = QDate(2025, 1, 1);
        springfield.to = QDate(2025, 1, 2);
        QCOMPARE(library.found(springfield), QString(" | 2 1"));
    }

    // The towns offered for the photos around them: exactly those near a photo of the library that none is named after.
    void townsNearPhotosAreAllFound() {
        TownLibrary library;
        library.spots << TownLibrary::Spot{39.8010, -89.6440, "Springfield"} << TownLibrary::Spot{39.9290, -75.3280, "Springfield"}
                      << TownLibrary::Spot{-16.4300, -179.9800, nullptr} << TownLibrary::Spot{48.8570, 2.3520, "Paris"}
                      << TownLibrary::Spot{45.4200, -75.7000, "Ottawa"} << TownLibrary::Spot{35.6800, 139.6900, nullptr};
        QVERIFY(library.make());
        // Hidden, and in a Shared Album: neither is of the library.
        QVERIFY(execSql(library.dbPath(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + library.rows[14].id.toUtf8() + "';"
                                          "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared');"
                                          "UPDATE assets SET source_id = 'icloud_shared' WHERE asset_id = '" + library.rows[15].id.toUtf8() + "';"));
        chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
        QString error;
        QVERIFY(catalog.open(&error));
        const chitra::query::Names names = catalog.names(&error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        const auto entry = [](const chitra::MapTown &town) { return QStringLiteral("%1 %2 %3").arg(town.name).arg(town.lat).arg(town.lon); };
        QStringList found, wanted;
        for (const auto &near : names.near)
            found << entry(near.town);
        chitra::Basemap map;
        QHash<QString, QVector<chitra::MapTown>> named; // by name, all of the map
        QSet<QString> photosOf; // the towns of the library's photos
        map.eachTown([&](QByteArrayView name, double lat, double lon, double reachKm) {
            const QString town = QString::fromUtf8(name);
            named[town].append({town, lat, lon, reachKm});
        });
        const auto inLibrary = [&](int i) { return library.spots[i].lat != 0 && i != 14 && i != 15; };
        for (int i = 0; i < library.spots.size(); ++i) {
            const auto &spot = library.spots[i];
            if (!inLibrary(i) || !spot.town)
                continue;
            const auto &of = named[spot.town];
            photosOf << entry(*std::min_element(of.cbegin(), of.cend(), [&](const auto &a, const auto &b) { return a.kmTo(spot.lat, spot.lon) < b.kmTo(spot.lat, spot.lon); }));
        }
        for (const auto &towns : std::as_const(named)) {
            for (const chitra::MapTown &town : towns) {
                bool near = false;
                for (int i = 0; i < library.spots.size(); ++i)
                    near = near || (inLibrary(i) && town.kmTo(library.spots[i].lat, library.spots[i].lon) <= chitra::query::kNearbyKm);
                if (near && !photosOf.contains(entry(town)))
                    wanted << entry(town);
            }
        }
        found.sort();
        wanted.sort();
        QCOMPARE(found, wanted);
        QVERIFY(wanted.size() > 50);
        // Those of one name are told apart, also from a town of the library: the other Springfield of Pennsylvania.
        QStringList where;
        for (const auto &near : names.near) {
            if (near.town.name == "Buellton" || near.town.name == "Springfield")
                where << near.town.name + '=' + near.where;
        }
        where.sort();
        QCOMPARE(where, (QStringList{"Buellton=", "Springfield=Pennsylvania"}));

        // Until the photos are named, every town would seem to be nobody's: none is offered.
        QVERIFY(execSql(library.dbPath(), "DELETE FROM asset_towns;"));
        QVERIFY(catalog.names(&error).near.isEmpty());
    }

    // The grid's rows with the section, by days and dense, at every width: they are what the photos say, and the
    // model's signals tell a view of each change, whatever comes and goes on either side of the heading.
    void theSectionsRowsFollowEveryChange() {
        std::mt19937 random(894);
        const auto below = [&](int n) { return int(random() % quint32(n)); };
        const QVector<int> days{20250103, 20250102, 20241231, 20230615, 0};
        for (const bool ranked : {false, true}) {
            chitra::PhotoRowModel model;
            QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
            QVector<Shot> own, nearby;
            int next = 0;
            const auto change = [&] {
                for (QVector<Shot> *part : {&own, &nearby}) {
                    for (int i = below(4); i > 0 && !part->isEmpty(); --i)
                        part->removeAt(below(int(part->size())));
                    if (below(12) == 0)
                        part->clear();
                    for (int i = below(5); i > 0; --i)
                        part->insert(below(int(part->size()) + 1), Shot{next++, days[below(int(days.size()))]});
                }
                if (!own.isEmpty() && below(4) == 0) // it is named after another town now
                    nearby.insert(below(int(nearby.size()) + 1), own.takeAt(below(int(own.size()))));
            };
            change();
            model.resetSnapshot(snapshotOf(own, nearby, ranked));
            // What a view that only follows the signals has.
            QStringList view = rowTexts(model);
            connect(&model, &QAbstractItemModel::modelReset, this, [&] { view = rowTexts(model); });
            connect(&model, &QAbstractItemModel::rowsInserted, this, [&](const QModelIndex &, int first, int last) {
                for (int row = first; row <= last; ++row)
                    view.insert(row, rowText(model, row));
            });
            connect(&model, &QAbstractItemModel::rowsRemoved, this, [&](const QModelIndex &, int first, int last) { view.remove(first, last - first + 1); });
            connect(&model, &QAbstractItemModel::dataChanged, this, [&](const QModelIndex &first, const QModelIndex &last, const QList<int> &roles) {
                // The roles left out are as they were.
                const bool all = roles.isEmpty();
                for (int row = first.row(); row <= last.row(); ++row) {
                    const bool heading = model.index(row).data(chitra::PhotoRowModel::IsHeaderRole).toBool();
                    if (all || heading == view[row].startsWith('['))
                        view[row] = rowText(model, row);
                }
            });
            for (int step = 0; step < 400; ++step) {
                switch (below(5)) {
                case 0:
                    model.setColumns(1 + below(6));
                    break;
                case 1:
                    model.setDenseMode(below(2) == 0);
                    break;
                default: {
                    change();
                    const chitra::SnapshotPtr after = snapshotOf(own, nearby, ranked);
                    const auto runs = chitra::dayRuns(model.snapshot()->days, after->days, chitra::changedDays(*model.snapshot(), *after));
                    if (runs.isEmpty())
                        model.adoptEquivalentSnapshot(after);
                    else
                        model.applyUpdate(after, runs);
                }
                }
                QStringList expected;
                const chitra::CatalogSnapshot &snap = *model.snapshot();
                const auto tiles = [&](int first, int last) {
                    for (int from = first; from < last; from += model.columns()) {
                        QStringList row;
                        for (int i = from; i < std::min(last, from + model.columns()); ++i)
                            row << snap.photo(i).assetId() + '@' + QString::number(i);
                        expected << row.join(' ');
                    }
                };
                const int count = int(own.size()), total = count + int(nearby.size());
                if (ranked || model.denseMode()) {
                    tiles(0, count);
                } else {
                    for (int i = 0; i < count;) {
                        int end = i;
                        while (end < count && snap.items[end].localDay == snap.items[i].localDay)
                            ++end;
                        expected << QStringLiteral("[%1 %2 0]").arg(model.dayLabel(snap.items[i].localDay)).arg(end - i);
                        tiles(i, end);
                        i = end;
                    }
                }
                if (total > count) {
                    expected << QStringLiteral("[Near Solvang %1 0]").arg(total - count);
                    tiles(count, total);
                }
                QCOMPARE(rowTexts(model), expected);
                QCOMPARE(view, expected);
                for (int i = 0; i < total; ++i) {
                    const chitra::PhotoRowModel::GridRow row = model.rowAt(model.rowForAssetIndex(i));
                    QVERIFY(!row.isHeader && i >= row.startIndex && i < row.startIndex + row.count);
                    QCOMPARE(model.findAsset(model.locatorAt(i), false), i); // found by its date, without a look at all
                    QCOMPARE(model.localDayAt(i) == chitra::kNearbyDay, i >= count);
                }
                QCOMPARE(model.findAsset({"icloud|gone", 20250102, 1}), -1);
            }
        }
    }

    // The photos around a town have no date: not for the timeline, Go to Date, [ and ], or a heading's day.
    void theSectionHasNoDate() {
        chitra::PhotoRowModel model;
        model.setColumns(2);
        model.resetSnapshot(snapshotOf({{1, 20250103}, {2, 20250103}, {3, 20250103}, {4, 20241105}}, {{5, 20250610}, {6, 20190101}, {7, 20241105}}, false));
        for (const bool dense : {false, true}) {
            model.setDenseMode(dense);
            QCOMPARE(model.dateBuckets().size(), 2);
            QCOMPARE(model.monthBucketCount(), 2);
            QCOMPARE(model.yearBucketCount(), 2);
            QCOMPARE(model.dateBuckets().last().toMap().value("count").toInt(), 1);
            // The first photo of the closest day before or after, of the town's own.
            bool earlier = false;
            QCOMPARE(model.indexOnOrAfterDay(20250610, &earlier), 0);
            QVERIFY(earlier);
            QCOMPARE(model.indexOnOrAfterDay(20190101), 3);
            QCOMPARE(model.firstIndexForYear(2019), 3);
            QCOMPARE(model.firstIndexForYearMonth(2025, 6), 0);
            // ] ends at the last month; [ comes back to it.
            QCOMPARE(model.adjacentYearMonth(0, 1), 202411);
            QCOMPARE(model.adjacentYearMonth(3, 1), -1);
            QCOMPARE(model.adjacentYearMonth(4, 1), -1);
            QCOMPARE(model.adjacentYearMonth(6, -1), 202411);
            const int row = model.rowForAssetIndex(5);
            QCOMPARE(model.monthLabelForRow(row), QString("Near Solvang"));
            QCOMPARE(model.yearForRow(row), 0);
            QCOMPARE(model.monthForRow(row), 0);
            // Up and down keep the column over the heading.
            QCOMPARE(model.moveRowPreservingColumn(5, -1), 3); // its row has one photo
            QCOMPARE(model.moveRowPreservingColumn(3, 1), dense ? 5 : 4);
            QCOMPARE(model.moveRowPreservingColumn(4, 1), 6);
            // One that is gone: what has its place, not another photo of its day.
            const chitra::AssetLocator gone{"icloud|gone", 20250103, 0, 1};
            QCOMPARE(model.indexNear(gone), 5);
            QCOMPARE(model.indexNear({"icloud|gone", 20250103, 0, 50}), 6);
        }
        // Alone, there is no day at all.
        model.setDenseMode(false);
        model.resetSnapshot(snapshotOf({}, {{5, 20250610}, {6, 20190101}}, true, {}));
        QCOMPARE(rowTexts(model), (QStringList{"[Nearby 2 0]", "p00005@0 p00006@1"}));
        QCOMPARE(model.monthBucketCount(), 0);
        QCOMPARE(model.indexOnOrAfterDay(20250101), -1);
        QCOMPARE(model.firstIndexForYear(2025), -1);
        QCOMPARE(model.adjacentYearMonth(1, -1), -1);
    }

    // Typed in the field: the town's photos with their days, and the section. The viewer steps from one to the other,
    // and a sync meanwhile neither moves a photo nor shows it twice.
    void theFieldShowsBothParts() {
        TownLibrary library;
        QVERIFY(library.make());
        library.opts.syncExecutable = writeBatchSidecar(library.dir, library.dbPath());
        library.opts.autoStartICloud = true;
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.authState(), QString("authenticated"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        chitra::SearchController *search = backend.search();
        search->run("solvang");
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString("0 3 | 2 4 1 5 6 8"));
        QVERIFY(!search->isRanked() && !search->isCapped());
        const auto headings = [&] {
            QStringList out;
            for (int row = 0; row < backend.rowModel()->rowCount(); ++row) {
                const QModelIndex at = backend.rowModel()->index(row);
                if (at.data(chitra::PhotoRowModel::IsHeaderRole).toBool())
                    out << at.data(chitra::PhotoRowModel::HeaderLabelRole).toString() + ' ' + at.data(chitra::PhotoRowModel::HeaderCountRole).toString();
            }
            return out;
        };
        QCOMPARE(headings().last(), QString("Near Solvang 6"));
        QCOMPARE(headings().size(), 3);
        backend.setGridGranularity("all");
        QCOMPARE(headings(), QStringList{"Near Solvang 6"});
        backend.setGridGranularity("days");
        QVERIFY(!backend.isDaySelected(chitra::kNearbyDay));
        backend.toggleDaySelected(chitra::kNearbyDay); // no day to select
        QCOMPARE(backend.selectedCount(), 0);

        // Across the heading in the viewer, both ways.
        const auto open = [&] { return library.numbers({backend.viewerAssetAt(backend.viewerIndex()).value("assetId").toString()}); };
        backend.openViewer(1);
        QCOMPARE(open(), QString("3"));
        backend.stepViewer(1);
        QCOMPARE(open(), QString("2"));
        backend.stepViewer(1);
        QCOMPARE(open(), QString("4"));

        // A sync writes a photo of each part, one goes, and one moved: the rest stay, and so does the open one.
        backend.toggleSelected(2); // row 2, around it
        QVERIFY(write(library.dir.filePath("batch-1.sql"),
                      "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('" + library.rows[0].id.toUtf8() + "', '" + library.rows[5].id.toUtf8() + "');"
                      "UPDATE assets SET is_deleted = 1 WHERE asset_id IN ('" + library.rows[3].id.toUtf8() + "', '" + library.rows[1].id.toUtf8() + "');"));
        backend.refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(library.shown(backend), QString("0 | 2 4 5 6 8"), kWorkerMs);
        QCOMPARE(open(), QString("4"));
        QVERIFY(backend.isSelected(1));
        QCOMPARE(backend.selectedCount(), 1);
        backend.stepViewer(-1);
        backend.stepViewer(-1);
        QCOMPARE(open(), QString("0"));
        backend.closeViewer();
        backend.clearSelection();

        // Go to Date finds the town's own only.
        QVERIFY(backend.goToDate("2024-12-29"));
        QCOMPARE(backend.focusedIndex(), 0);

        // Back out of a photo's view and in again: where it was.
        backend.leaveSearch();
        QTRY_COMPARE_WITH_TIMEOUT(library.shown(backend), QString("0 2 4 5 6 7 8 9 10 | "), kWorkerMs);
    }

    // With a description, both parts by it, and the section first of all when the town has none.
    void aDescriptionRanksBothParts() {
        TownLibrary library;
        QVERIFY(library.make());
        SearchWorker worker(library.opts.dataDir);
        const auto find = [&](std::initializer_list<int> best) {
            QStringList ids;
            QList<double> scores;
            for (const int row : best) {
                ids << library.rows[row].id;
                scores << 0.9 - 0.05 * double(ids.size());
            }
            worker.find(ids, scores);
        };
        find({9, 6, 3, 2, 0, 5});
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        chitra::SearchController *search = backend.search();
        search->run("wine glass in solvang");
        QVERIFY(searchEnds(search));
        QCOMPARE(search->problem(), QString());
        QCOMPARE(search->text(), QString("wine glass in"));
        QCOMPARE(library.shown(backend), QString("3 0 | 6 2 5"));
        QVERIFY(search->isRanked());
        find({6, 2, 9});
        search->run("wine glasses in solvang");
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString(" | 6 2"));
        QCOMPARE(backend.rowModel()->index(0).data(chitra::PhotoRowModel::HeaderLabelRole).toString(), QString("Near Solvang"));
    }

    // A town that no photo is named after is never the first meaning of a word: it is one turn away, before the plain
    // words. Choosing it shows the photos around it, and it stays in the recent searches.
    void aTownOnlyNearPhotosIsAnotherMeaning() {
        using Chip = chitra::SearchChip;
        using Near = chitra::NearTowns;
        const auto read = [](const QString &text, const chitra::SearchNames &names, const QVector<chitra::SearchTurn> &turns = {}, const QVector<Chip> &chips = {}) {
            return chitra::readSearch(text, chips, names, QLocale("en"), 2025, turns);
        };
        const auto meanings = [](const chitra::SearchReading &reading, qsizetype part = 0) {
            QStringList out;
            for (const Chip &chip : reading.parts.value(part).meanings)
                out << chip.label;
            return out;
        };
        chitra::SearchNames names;
        names.add({"Solvang"}, {Chip::Place, "Solvang", {}, {"Solvang"}, 0, 0, Chip::kTown});
        names.add({"Springfield"}, {Chip::Place, "Springfield", {}, {"Springfield"}, 0, 0, Chip::kTown});
        names.setNear(Near({{{"Sunset", 25.7, -80.35, 1.1}, {}}, {{"Buellton", 34.61, -120.19, 0.6}, {}}, {{"Mountain View", 37.4, -122.08, 3}, {}},
                            {{"Springfield", 39.8, -89.6, 3}, "Illinois"}, {{"Springfield", 37.2, -93.3, 3.7}, "Missouri"}, {{"Of", 40.9, 40.3, 1}, {}}}));

        auto reading = read("sunset", names);
        QCOMPARE(reading.query.text, QString("sunset")); // a description first
        QVERIFY(reading.query.chips.isEmpty());
        QCOMPARE(meanings(reading), QStringList{"Near Sunset"});
        QCOMPARE(reading.parts.first().now, reading.parts.first().meanings.size());
        auto turns = reading.turned(0, {});
        reading = read("sunset", names, turns);
        QCOMPARE(reading.query.text, QString());
        QCOMPARE(reading.query.chips.size(), 1);
        QVERIFY(reading.query.chips.first().isNearTown());
        QCOMPARE(reading.query.chips.first().near.lat, 25.7);
        QCOMPARE(reading.query.chips.first().typed, QString("sunset"));
        QCOMPARE(read("sunset", names, reading.turned(0, turns)).query.text, QString("sunset")); // and round again

        // Whatever is around it, also what makes a town photos are named after a place at once.
        for (const char *text : {"sunset in solvang", "solvang sunset", "a sunset at the beach", "photos of sunset", "near sunset"}) {
            const auto one = read(text, names);
            QVERIFY2(one.query.text.contains("sunset"), text);
            QVERIFY2(std::none_of(one.query.chips.cbegin(), one.query.chips.cend(), [](const Chip &chip) { return chip.isNearTown(); }), text);
        }
        QCOMPARE(read("sunset in solvang", names).query.chips.value(0).label, QString("Solvang"));
        QCOMPARE(read("buellton", names).query.text, QString("buellton"));
        QCOMPARE(meanings(read("mountain view", names)), QStringList{"Near Mountain View"}); // two words, one town
        QVERIFY(read("photos of", names).parts.isEmpty()); // a word that only joins
        // After the town photos are named after; two of one name are two.
        QCOMPARE(meanings(read("springfield", names)), (QStringList{"Springfield", "Near Springfield, Missouri", "Near Springfield, Illinois"}));

        const auto listed = [](const QVector<Chip> &chips) {
            QStringList out;
            for (const Chip &chip : chips)
                out << chip.label;
            return out;
        };
        // For the shelf: any word of the name, the farthest reaching first, each once.
        QCOMPARE(listed(names.near().starting("s", 8)), (QStringList{"Near Springfield, Missouri", "Near Springfield, Illinois", "Near Sunset"}));
        QCOMPARE(listed(names.near().starting("s", 1)), QStringList{"Near Springfield, Missouri"});
        QCOMPARE(listed(names.near().starting("vie", 8)), QStringList{"Near Mountain View"});
        QCOMPARE(listed(names.near().starting("iew", 8)), QStringList());
        QCOMPARE(listed(names.near().starting("", 8)), QStringList());
        QVERIFY(!Near().at(0, 0) && Near().starting("s", 8).isEmpty() && Near().called("s").isEmpty());
    }

    void aTownOnlyNearPhotosIsOnTheShelf() {
        TownLibrary library;
        QVERIFY(library.make());
        QVERIFY(execSql(library.dbPath(), "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Anna', 1);"));
        SearchWorker worker(library.opts.dataDir);
        worker.faces("p1", {library.rows[4].id, library.rows[7].id, library.rows[9].id});
        const auto listed = [](chitra::SearchSuggestions *shelf) {
            QStringList out;
            for (const QVariant &tile : shelf->towns())
                out << tile.toMap().value("label").toString() + ' ' + tile.toMap().value("photos").toString();
            return out.join(", ");
        };
        {
            chitra::Backend backend(library.opts, nullptr);
            QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
            chitra::SearchController *search = backend.search();
            chitra::SearchSuggestions *shelf = search->suggestions();
            shelf->setActive(true);
            shelf->setTyped("bue");
            QTRY_COMPARE_WITH_TIMEOUT(listed(shelf), QString("Near Buellton 9"), kWorkerMs);
            shelf->setTyped("lo"); // after those photos are named after
            QTRY_VERIFY_WITH_TIMEOUT(listed(shelf).contains("Near Los Gatos 1"), kWorkerMs);
            QVERIFY2(listed(shelf).startsWith("Lompoc 2, Los Alamos 1, Los Olivos 1, Near "), qPrintable(listed(shelf)));
            shelf->setTyped("bue");
            QTRY_COMPARE_WITH_TIMEOUT(listed(shelf), QString("Near Buellton 9"), kWorkerMs);
            const QVariantMap tile = shelf->towns().value(0).toMap();
            QVERIFY(!tile.contains("town") && !tile.value("cover").toString().isEmpty());

            // With someone: of her photos, those near it.
            QVERIFY(search->pickPerson("Anna", QString()));
            QVERIFY(searchEnds(search));
            QCOMPARE(library.shown(backend), QString("4 7 9 | "));
            QTRY_COMPARE_WITH_TIMEOUT(listed(shelf), QString("Near Buellton 2"), kWorkerMs);

            QVERIFY(search->pickNearTown(tile.value("lat").toDouble(), tile.value("lon").toDouble(), QString()));
            QVERIFY(searchEnds(search));
            QCOMPARE(library.shown(backend), QString(" | 4 7"));
            QCOMPARE(backend.rowModel()->index(0).data(chitra::PhotoRowModel::HeaderLabelRole).toString(), QString("Near Buellton"));
            QVERIFY(search->isRanked()); // no days: laid out dense
            QCOMPARE(shelf->towns().size(), 0);
            QVERIFY(!search->pickNearTown(tile.value("lat").toDouble(), tile.value("lon").toDouble())); // there already
            QVERIFY(!search->pickNearTown(1, 2));
            QTRY_COMPARE_WITH_TIMEOUT(shelf->recents().value(0).toMap().value("label").toString(), QString("Anna and Near Buellton"), kWorkerMs);
            QVERIFY(!shelf->recents().value(0).toMap().value("cover").toString().isEmpty());
            // Backspace gives its name back as words.
            QCOMPARE(search->takeLastChipAsText(), QString("Buellton"));
        }
        // After a restart the recent search finds the same.
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        chitra::SearchController *search = backend.search();
        QTRY_VERIFY_WITH_TIMEOUT(search->suggestions()->recent(0), kWorkerMs);
        QCOMPARE(search->suggestions()->recents().value(0).toMap().value("label").toString(), QString("Anna and Near Buellton"));
        QVERIFY(search->pickRecent(0));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString(" | 4 7"));
        QCOMPARE(backend.rowModel()->index(0).data(chitra::PhotoRowModel::HeaderLabelRole).toString(), QString("Near Buellton"));
    }
};

CHITRA_TEST_CLASS(NearbyTests)

#include "chitra_tests_nearby.moc"
