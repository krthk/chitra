// Core tests: the groups below a search's own photos. Those taken around a town (#894): which and in what order, and the
// towns that only have photos near them. Partial matches of the searched words (#992). The grid's sections for both. Run with `chitra_tests NearbyTests [testFunction...]`.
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

// A search's snapshot: photos of these days, newest first, and below them those of each group, in that order.
struct Shot {
    int id;
    int day;
};
chitra::SnapshotPtr snapshotOf(QVector<Shot> own, const QVector<Shot> &nearby, bool ranked, const QString &town = "Solvang",
                                const QVector<Shot> &partial = {}, const QVector<Shot> &best = {}, const QVector<Shot> &more = {}) {
    if (!ranked)
        std::sort(own.begin(), own.end(), [](const Shot &a, const Shot &b) { return a.day != b.day ? a.day > b.day : a.id > b.id; });
    chitra::SnapshotPtr snap = chitra::makeSnapshot();
    const auto add = [&](const Shot &shot) {
        auto a = fixtures::asset(QStringLiteral("p%1").arg(shot.id, 5, 10, QLatin1Char('0')), {}, shot.day,
                                 qint64(shot.day) * 100000 + shot.id);
        snap->add(a);
    };
    for (const Shot &shot : own)
        add(shot);
    snap->ranked = ranked;
    for (const auto &[day, group] : {std::pair{chitra::kBestDay, &best}, {chitra::kMoreDay, &more}, {chitra::kPartialDay, &partial},
                                     {chitra::kNearbyDay, &nearby}}) {
        snap->beginBelow(day);
        for (const Shot &shot : *group)
            add(shot);
    }
    snap->nearbyTown = town;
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

// Every role of a row but its heading's place in the layout, as text: what a delegate shows.
using Cells = QHash<int, QString>;
QString cellText(const chitra::PhotoRowModel &model, int row, int role) {
    const QVariant value = model.index(row).data(role);
    if (role != chitra::PhotoRowModel::RowTilesRole)
        return value.toString();
    QStringList photos;
    for (const QVariant &tile : value.toList())
        photos << tile.value<chitra::GridTile>().compositeKey + '@' + QString::number(tile.value<chitra::GridTile>().flatIndex);
    return photos.join(' ');
}
Cells cellsOf(const chitra::PhotoRowModel &model, int row) {
    Cells cells;
    for (const int role : model.roleNames().keys())
        cells.insert(role, cellText(model, row, role));
    return cells;
}
QVector<Cells> allCells(const chitra::PhotoRowModel &model) {
    QVector<Cells> out;
    for (int row = 0; row < model.rowCount(); ++row)
        out << cellsOf(model, row);
    return out;
}

QStringList rowTexts(const chitra::PhotoRowModel &model) {
    QStringList out;
    for (int row = 0; row < model.rowCount(); ++row)
        out << rowText(model, row);
    return out;
}

QString groupsBelow(const chitra::PhotoRowModel &model) {
    QStringList out;
    for (const QVariant &group : model.groupsBelow())
        out << group.toMap().value("title").toString() + ' ' + group.toMap().value("count").toString();
    return out.join(", ");
}

// The library above with text in its photos: all of "blue harbour festival" in rows 0, 3 and 6, two of them in 1, 4, 5
// and 9, and one in 2 and 7. Anna is in some of each.
struct TextLibrary : TownLibrary {
    std::unique_ptr<SearchWorker> worker;
    const QStringList texts{"blue harbour festival of the year", "harbour festival and a long list of other words that say little", "blue",
                            "festival at the blue harbour", "blue harbour", "blue festival", "tonight: BLUE harbour festival",
                            "a harbour", "nothing", "Blue Harbours", "nothing"};

    bool make() {
        if (!TownLibrary::make()
            || !execSql(dbPath(), "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Anna', 1);"))
            return false;
        worker = std::make_unique<SearchWorker>(opts.dataDir);
        const QVector<int> best{9, 6, 4, 2, 1, 0, 5, 3, 7, 8, 10}; // for every description
        QStringList ids;
        QList<double> scores;
        for (const int row : best) {
            ids << rows[row].id;
            scores << 0.95 - 0.05 * double(ids.size());
        }
        worker->find(ids, scores);
        QByteArray sql;
        for (int i = 0; i < best.size(); ++i)
            sql += "UPDATE ocr_text SET text = '" + texts[best[i]].toUtf8() + "' WHERE rowid = " + QByteArray::number(i + 1) + ";";
        worker->faces("p1", {rows[0].id, rows[2].id, rows[4].id, rows[5].id});
        return execSql(QDir(opts.dataDir).filePath("index.db"), sql);
    }
    // "own | partial | nearby", by row, as find() has them.
    QString parts(const chitra::query::IndexSearch &wanted, const chitra::query::Filters &filters = {}) const {
        chitra::query::Catalog catalog(opts.dataDir, opts.cacheDir);
        chitra::IndexReader index(opts.dataDir);
        QString error;
        if (!catalog.open(&error) || !index.open(true))
            return error + index.failure().message;
        const auto found = catalog.find(filters, &index, wanted, std::numeric_limits<int>::max(), [] { return false; }, &error);
        QStringList out;
        for (const chitra::query::Matches *part : {&found.photos, &found.partial, &found.nearby}) {
            QStringList ids;
            for (const auto &photo : part->photos)
                ids << (photo.partial == (part == &found.partial) ? photo.id : QString("wrongly marked"));
            out << (part->total == ids.size() ? numbers(ids) : QString("total %1").arg(part->total));
        }
        return error.isEmpty() ? out.join(" | ") : error;
    }
    // The same of what the grid shows, with the headings below.
    QString shownParts(chitra::Backend &backend) const {
        const chitra::SnapshotPtr snap = backend.rowModel()->snapshot();
        QMap<int, QStringList> ids;
        for (int i = 0; snap && i < snap->size(); ++i)
            ids[std::min(0, backend.rowModel()->localDayAt(i))] << snap->photo(i).assetId();
        return QStringList{numbers(ids[0]), numbers(ids[chitra::kPartialDay]), numbers(ids[chitra::kNearbyDay])}.join(" | ");
    }
};

const QByteArray &anyDescription() { // its vector, which the stand-in has for all
    static const qfloat16 one[4] = {qfloat16(1.f), qfloat16(0.f), qfloat16(0.f), qfloat16(0.f)};
    static const QByteArray bytes(reinterpret_cast<const char *>(one), sizeof(one));
    return bytes;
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
        // Beside another state, near a town is one more place to be in.
        Filters either;
        either.regions << california->region + 1;
        either.around << townNear("Buellton", 34.6, -120.2);
        QCOMPARE(library.found(either), QString("0 1 2 3 4 5 6 7 8 | "));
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

    // The town a photo is named after is at most 90 km away, however far another one of the name reaches.
    void aTownTooFarAwayIsNotTheOneOfAPhoto() {
        TownLibrary library;
        library.spots = {
            {-5.8000, 106.4400, nullptr},   // 87 km from a small Bogor, and 92 km from the large one, whose edge is closer
            {-6.3314, 105.8900, nullptr},   // next to the small one
            {-6.5680, 106.7700, nullptr},   // in the large one
            {5.0000, -30.0000, nullptr},    // far from every town
        };
        QVERIFY(library.make());
        const auto call = [&](int row, const char *town) {
            return execSql(library.dbPath(), QByteArray("INSERT OR REPLACE INTO asset_towns SELECT rowid, latitude, longitude, '") + town
                                                 + "' FROM assets WHERE asset_id = '" + library.rows[row].id.toUtf8() + "';");
        };
        const chitra::MapTown small = townNear("Bogor", -6.33, 105.87), large = townNear("Bogor", -6.57, 106.75);
        QVERIFY(chitra::haversineKm(-5.8, 106.44, small.lat, small.lon) < 90 && chitra::haversineKm(-5.8, 106.44, large.lat, large.lon) > 90
                && large.kmTo(-5.8, 106.44) < small.kmTo(-5.8, 106.44));
        QVERIFY(call(0, "Bogor"));
        chitra::query::Filters bogor;
        bogor.towns << "Bogor";
        QCOMPARE(library.found(bogor), QString("0 | 1"));
        // Named by a map that had another one there: it is of none of those this map has.
        QVERIFY(execSql(library.dbPath(), "DELETE FROM asset_towns;") && call(3, "Bogor"));
        QCOMPARE(library.found(bogor), QString("3 | "));
        // Nor do such photos say that a town has photos of its own.
        chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
        QString error;
        QVERIFY(catalog.open(&error));
        int offered = 0;
        for (const auto &near : catalog.names(&error).near)
            offered += near.town.name == "Bogor";
        QCOMPARE(offered, 2);
    }

    // The best matches of a description can all be of one town, and others of the name have photos too.
    void theBestMatchesDoNotSayWhichTownIsMeant() {
        TownLibrary library;
        library.spots = {
            {39.8010, -89.6440, "Springfield"}, // Illinois
            {39.6760, -89.7040, "Chatham"},     // near it
            {37.2090, -93.2920, "Springfield"}, // Missouri
            {37.1200, -93.4800, "Republic"},    // near that
        };
        QVERIFY(library.make());
        SearchWorker worker(library.opts.dataDir);
        worker.find({library.rows[0].id, library.rows[2].id, library.rows[1].id, library.rows[3].id}, {0.9, 0.8, 0.7, 0.6});
        chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
        chitra::IndexReader index(library.opts.dataDir);
        QString error;
        QVERIFY(catalog.open(&error) && index.open(false));
        chitra::query::IndexSearch wanted;
        wanted.vector = anyDescription();
        chitra::query::Filters springfield;
        springfield.towns << "Springfield";
        const auto found = catalog.find(springfield, &index, wanted, 1, [] { return false; }, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(found.photos.photos.size(), 1);
        QCOMPARE(found.photos.total, 2);
        QCOMPARE(found.nearby.total, 2);
        // The other chips still say which: only photos of Missouri are left.
        springfield.to = QDate(2025, 1, 1);
        const auto fewer = catalog.find(springfield, &index, wanted, 1, [] { return false; }, &error);
        QCOMPARE(fewer.photos.total, 1);
        QCOMPARE(fewer.nearby.photos.value(0).id, library.rows[3].id);
        QCOMPARE(fewer.nearby.total, 1);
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
    // model's signals tell a view of each change, whatever comes and goes on either side of a heading. A checked ranking
    // (#994) has nothing above the first.
    void theSectionsRowsFollowEveryChange() {
        std::mt19937 random(894);
        const auto below = [&](int n) { return int(random() % quint32(n)); };
        const QVector<int> days{20250103, 20250102, 20241231, 20230615, 0};
        for (const auto &[ranked, checked] : {std::pair{false, false}, {true, false}, {true, true}}) {
            chitra::PhotoRowModel model;
            QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
            QVector<Shot> own, best, more, partial, nearby;
            int next = 0;
            const auto change = [&, checked = checked] {
                for (QVector<Shot> *part : checked ? QVector<QVector<Shot> *>{&best, &more, &partial, &nearby} : QVector<QVector<Shot> *>{&own, &partial, &nearby}) {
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
            model.resetSnapshot(snapshotOf(own, nearby, ranked, "Solvang", partial, best, more));
            // What a view that only follows the signals has.
            QVector<Cells> view = allCells(model);
            connect(&model, &QAbstractItemModel::modelReset, this, [&] { view = allCells(model); });
            connect(&model, &QAbstractItemModel::rowsInserted, this, [&](const QModelIndex &, int first, int last) {
                for (int row = first; row <= last; ++row)
                    view.insert(row, cellsOf(model, row));
            });
            connect(&model, &QAbstractItemModel::rowsRemoved, this, [&](const QModelIndex &, int first, int last) { view.remove(first, last - first + 1); });
            connect(&model, &QAbstractItemModel::dataChanged, this, [&](const QModelIndex &first, const QModelIndex &last, const QList<int> &roles) {
                for (int row = first.row(); row <= last.row(); ++row) { // only what it names: a delegate keeps the rest
                    for (const int role : roles.isEmpty() ? model.roleNames().keys() : roles)
                        view[row].insert(role, cellText(model, row, role));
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
                    const chitra::SnapshotPtr after = snapshotOf(own, nearby, ranked, "Solvang", partial, best, more);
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
                const int count = int(own.size());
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
                int total = count;
                QMap<int, int> dayOf; // of each photo in a group
                for (const auto &[day, title, group] : {std::tuple{chitra::kBestDay, "Best matches", &best}, {chitra::kMoreDay, "More matches", &more},
                                                        {chitra::kPartialDay, "Partial matches", &partial}, {chitra::kNearbyDay, "Near Solvang", &nearby}}) {
                    if (group->isEmpty())
                        continue;
                    expected << QStringLiteral("[%1 %2 0]").arg(QLatin1String(title)).arg(group->size());
                    tiles(total, total + int(group->size()));
                    for (qsizetype i = 0; i < group->size(); ++i)
                        dayOf.insert(total++, day);
                }
                QCOMPARE(rowTexts(model), expected);
                QCOMPARE(view, allCells(model));
                for (int i = 0; i < total; ++i) {
                    const chitra::PhotoRowModel::GridRow row = model.rowAt(model.rowForAssetIndex(i));
                    QVERIFY(!row.isHeader && i >= row.startIndex && i < row.startIndex + row.count);
                    QCOMPARE(model.findAsset(model.locatorAt(i), false), i); // found by its date, without a look at all
                    QCOMPARE(std::min(0, model.localDayAt(i)), dayOf.value(i));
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
            // The timeline's last stop.
            QCOMPARE(groupsBelow(model), QString("Near Solvang 3"));
            const int heading = model.headingRowBelow(chitra::kNearbyDay);
            QCOMPARE(rowText(model, heading), QString("[Near Solvang 3 0]"));
            QCOMPARE(model.groupBelowOfRow(heading), chitra::kNearbyDay);
            QCOMPARE(model.groupBelowOfRow(heading + 1), chitra::kNearbyDay);
            QCOMPARE(model.groupBelowOfRow(heading - 1), 0);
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
        // One more of them, and none: the timeline hears of either.
        QSignalSpy counted(&model, &chitra::PhotoRowModel::bucketCountsChanged);
        const QVector<Shot> own{{1, 20250103}, {2, 20250103}, {3, 20250103}, {4, 20241105}};
        model.resetSnapshot(snapshotOf(own, {{5, 20250610}, {6, 20190101}, {7, 20241105}, {8, 20241105}}, false));
        QCOMPARE(counted.count(), 1);
        QCOMPARE(groupsBelow(model), QString("Near Solvang 4"));
        model.resetSnapshot(snapshotOf(own, {}, false));
        QCOMPARE(counted.count(), 2);
        QCOMPARE(groupsBelow(model), QString());
        QCOMPARE(model.headingRowBelow(chitra::kNearbyDay), -1);
        // Alone, there is no day at all.
        model.setDenseMode(false);
        model.resetSnapshot(snapshotOf({}, {{5, 20250610}, {6, 20190101}}, true, {}));
        QCOMPARE(rowTexts(model), (QStringList{"[Nearby 2 0]", "p00005@0 p00006@1"}));
        QCOMPARE(model.monthBucketCount(), 0);
        QCOMPARE(model.indexOnOrAfterDay(20250101), -1);
        QCOMPARE(model.firstIndexForYear(2025), -1);
        QCOMPARE(model.adjacentYearMonth(1, -1), -1);
        QCOMPARE(groupsBelow(model), QString());
        QCOMPARE(model.headingRowBelow(chitra::kNearbyDay), -1);
    }

    // Both groups, in the order of the words first, then the town: [ and ] stop at each, and each is found by its day.
    void twoSectionsFollowOneAnother() {
        chitra::PhotoRowModel model;
        model.setColumns(2);
        model.resetSnapshot(snapshotOf({{1, 20250103}, {2, 20241105}}, {{6, 20190101}}, false, "Solvang", {{3, 20250610}, {4, 20190101}, {5, 20241105}}));
        for (const bool dense : {false, true}) {
            model.setDenseMode(dense);
            QCOMPARE(rowTexts(model).mid(dense ? 1 : 4),
                     (QStringList{"[Partial matches 3 0]", "p00003@2 p00004@3", "p00005@4", "[Near Solvang 1 0]", "p00006@5"}));
            QCOMPARE(groupsBelow(model), QString("Partial matches 3, Near Solvang 1"));
            QCOMPARE(model.dateBuckets().size(), 2);
            QCOMPARE(rowText(model, model.headingRowBelow(chitra::kPartialDay)), QString("[Partial matches 3 0]"));
            QCOMPARE(rowText(model, model.headingRowBelow(chitra::kNearbyDay)), QString("[Near Solvang 1 0]"));
            QCOMPARE(model.adjacentYearMonth(1, 1), -1);
            QCOMPARE(model.adjacentGroupBelow(1, 1), chitra::kPartialDay);
            QCOMPARE(model.adjacentGroupBelow(3, 1), chitra::kNearbyDay);
            QCOMPARE(model.adjacentGroupBelow(5, 1), 0);
            QCOMPARE(model.adjacentYearMonth(5, -1), -1);
            QCOMPARE(model.adjacentGroupBelow(5, -1), chitra::kPartialDay);
            QCOMPARE(model.adjacentYearMonth(3, -1), 202411);
            QCOMPARE(model.indexNear({"icloud|gone", 20250103, 0, 1}), 3);
        }
    }

    // A checked ranking (#994) is two groups with no photo above them, and the others follow. It has no days, but each
    // group has its stop, which a ranking's groups don't have otherwise.
    void aCheckedRankingIsTwoSections() {
        chitra::PhotoRowModel model;
        model.setColumns(2);
        const QVector<Shot> best{{5, 20190101}, {2, 20250103}, {9, 0}}, more{{1, 20250103}}, partial{{3, 20250610}}, nearby{{6, 20190101}};
        model.resetSnapshot(snapshotOf({}, nearby, true, "Solvang", partial, best, more));
        QCOMPARE(rowTexts(model), (QStringList{"[Best matches 3 0]", "p00005@0 p00002@1", "p00009@2", "[More matches 1 0]", "p00001@3", "[Partial matches 1 0]",
                                               "p00003@4", "[Near Solvang 1 0]", "p00006@5"}));
        QCOMPARE(groupsBelow(model), QString("Best matches 3, More matches 1, Partial matches 1, Near Solvang 1"));
        QVERIFY(model.snapshot()->daysMonotonic());
        QCOMPARE(model.yearBucketCount(), 0);
        QCOMPARE(model.indexOnOrAfterDay(20250101), -1);
        QCOMPARE(model.headingRowBelow(chitra::kBestDay), 0);
        QCOMPARE(model.headingRowBelow(chitra::kMoreDay), 3);
        QCOMPARE(model.headingRowBelow(chitra::kNearbyDay), 7);
        QCOMPARE(model.adjacentYearMonth(0, 1), -1);
        QCOMPARE(model.adjacentGroupBelow(0, -1), 0);
        QCOMPARE(model.adjacentGroupBelow(0, 1), chitra::kMoreDay);
        QCOMPARE(model.adjacentGroupBelow(3, 1), chitra::kPartialDay);
        QCOMPARE(model.adjacentGroupBelow(3, -1), chitra::kBestDay);
        // Up and down keep the column over the headings.
        QCOMPARE(model.moveRowPreservingColumn(1, 1), 2);
        QCOMPARE(model.moveRowPreservingColumn(2, 1), 3);
        QCOMPARE(model.moveRowPreservingColumn(3, -1), 2);
        // The last confirmed one goes: the rest is still in groups. Without a check, they have no stops.
        model.resetSnapshot(snapshotOf({}, nearby, true, "Solvang", partial, {}, more));
        QCOMPARE(groupsBelow(model), QString("More matches 1, Partial matches 1, Near Solvang 1"));
        model.resetSnapshot(snapshotOf(more, nearby, true, "Solvang", partial));
        QCOMPARE(groupsBelow(model), QString());
        QCOMPARE(model.headingRowBelow(chitra::kPartialDay), -1);
    }

    // #992: after the exact matches come the photos with a phrase's words apart, then, for three words or more, those
    // with all but one.
    void partialMatchesFollow() {
        TextLibrary library;
        QVERIFY(library.make());
        using Search = chitra::query::IndexSearch;
        const auto words = [](const char *text) {
            Search wanted;
            wanted.words = QString::fromUtf8(text);
            return wanted;
        };
        QCOMPARE(library.parts(words("blue harbour festival")), QString("0 3 6 | 1 4 5 9 | "));
        // Of four, three: two aren't enough.
        QCOMPARE(library.parts(words("blue tonight harbour festival")), QString("6 | 0 3 | "));
        QCOMPARE(library.parts(words("blue nowhere harbour festival")), QString(" | 0 3 6 | "));
        // One or two have no such group, in quotes either, where a word is a whole one. The same one again is none.
        QCOMPARE(library.parts(words("blue")), QString("0 2 3 4 5 6 9 |  | "));
        QCOMPARE(library.parts(words("blue harbour")), QString("0 3 4 6 9 |  | "));
        QCOMPARE(library.parts(words("Blue bluë harbour")), QString("0 3 4 6 9 |  | "));
        QCOMPARE(library.parts(words("blue-harbour")), QString("0 3 4 6 9 |  | "));
        QCOMPARE(library.parts(words("\"harbour\"")), QString("0 1 3 4 6 7 |  | "));
        QCOMPARE(library.parts(words("\"harbour\" \"blue\"")), QString("0 3 4 6 |  | "));
        // A phrase: 0, 3 and 6 have both words apart, 1, 2, 4, 7 and 9 have one.
        QCOMPARE(library.parts(words("\"blue festival\"")), QString("5 | 0 3 6 | "));
        QCOMPARE(library.parts(words("\"Festival Blue\"")), QString(" | 0 3 5 6 | "));
        QCOMPARE(library.parts(words("\"blue harbour\"")), QString("0 3 4 6 | 9 | ")); // the start of a word, without quotes
        // Of three words: 3 has all apart and comes before those with two, older or not.
        QCOMPARE(library.parts(words("\"blue harbour festival\"")), QString("0 6 | 3 1 4 5 9 | "));
        // With others every word counts, each different one once.
        QCOMPARE(library.parts(words("\"blue harbour\" festival")), QString("0 3 6 | 1 4 5 9 | "));
        QCOMPARE(library.parts(words("\"blue harbour\" BLUE")), QString("0 3 4 6 | 9 | "));
        QCOMPARE(library.parts(words("\"blue harbour\" festival tonight")), QString("6 | 0 3 | "));
        QCOMPARE(library.parts(words("\"blue festival\" harbour")), QString(" | 0 3 6 1 4 5 9 | "));
        QCOMPARE(library.parts(words("\"blue\" \"harbour\" \"fest\"")), QString(" | 0 3 6 1 4 5 9 | "));

        // The other filters hold for both.
        chitra::query::Filters late;
        late.from = QDate(2024, 12, 30);
        QCOMPARE(library.parts(words("blue harbour festival"), late), QString("0 3 | 1 4 | "));
        Search anna = words("blue harbour festival");
        anna.people = {{"Anna"}};
        QCOMPARE(library.parts(anna), QString("0 | 4 5 | "));
        // Around a town are only exact ones.
        chitra::query::Filters solvang;
        solvang.towns << "Solvang";
        QCOMPARE(library.parts(words("blue harbour festival"), solvang), QString("0 3 |  | 6"));
        QCOMPARE(library.parts(words("blue harbour tonight"), solvang), QString(" | 0 3 | 6"));
        chitra::query::Filters buellton;
        buellton.around << townNear("Buellton", 34.6, -120.2);
        QCOMPARE(library.parts(words("blue harbour festival"), buellton), QString(" |  | 0 3 6"));
        chitra::query::Filters favorites;
        favorites.favorite = true;
        QVERIFY(execSql(library.dbPath(), "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('" + library.rows[3].id.toUtf8() + "', '"
                                              + library.rows[5].id.toUtf8() + "', '" + library.rows[2].id.toUtf8() + "');"));
        QCOMPARE(library.parts(words("blue harbour festival"), favorites), QString("3 | 5 | "));

        // Each part has the search's order: by the picture, or by the text, where the rarest word counts most and the
        // shorter text comes first.
        Search ranked = words("blue harbour festival");
        ranked.vector = anyDescription();
        QCOMPARE(library.parts(ranked), QString("6 0 3 | 9 4 1 5 | "));
        ranked.words = "\"blue harbour festival\"";
        QCOMPARE(library.parts(ranked), QString("6 0 | 3 9 4 1 5 | "));
        Search byText = words("blue harbour festival");
        byText.bestTextFirst = true;
        QVERIFY(library.parts(byText).contains("| 5 1 4 9 |"));
        byText.words = "\"blue harbour festival\"";
        QVERIFY(library.parts(byText).contains("| 3 5 1 4 9 |"));
        // By the face: 0 is newer than 3, and 4 than 5, but less surely Anna. 5 is more surely so than 0, but lacks a word.
        const QString indexPath = QDir(library.opts.dataDir).filePath("index.db");
        library.worker->faces("p1", {library.rows[0].id, library.rows[4].id}, 0.8);
        QVERIFY(execSql(indexPath, "CREATE TABLE less_sure AS SELECT * FROM faces;"));
        library.worker->faces("p1", {library.rows[3].id, library.rows[5].id});
        QVERIFY(execSql(indexPath, "INSERT INTO faces SELECT * FROM less_sure;"));
        Search surest = anna;
        surest.words = "\"harbour festival blue\"";
        QCOMPARE(library.parts(surest), QString(" | 0 3 4 5 | "));
        surest.surestFirst = true;
        QCOMPARE(library.parts(surest), QString(" | 3 0 5 4 | "));

        // Hidden and deleted photos are in neither.
        QVERIFY(execSql(library.dbPath(), "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + library.rows[4].id.toUtf8() + "';"
                                          "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + library.rows[0].id.toUtf8() + "';"));
        QCOMPARE(library.parts(words("blue harbour festival")), QString("3 6 | 1 5 9 | "));
    }

    // Any number of words, each for itself or all as one phrase: exactly the photos that each part is said to have.
    void eachPartIsWhatItSays() {
        TownLibrary library;
        QVERIFY(library.make());
        SearchWorker worker(library.opts.dataDir);
        std::mt19937 random(992);
        const QStringList vocabulary{"amber", "birch", "cedar", "delta", "ember", "fjord", "grove", "haven"};
        QHash<QString, QStringList> texts;
        for (int i = 0; i < 120; ++i) {
            QStringList text;
            for (const QString &word : vocabulary) {
                if (random() % 5 != 0)
                    text << word;
            }
            if (i % 3 != 0) // else a phrase of any length may be in it
                std::shuffle(text.begin(), text.end(), random);
            const QString id = QStringLiteral("t%1").arg(i);
            worker.writeText(id, text.join(' '));
            texts.insert(id, text);
        }
        chitra::IndexReader index(library.opts.dataDir);
        QVERIFY(index.open(true));
        using Part = chitra::IndexReader::TextPart;
        for (const bool phrase : {false, true}) {
            for (int count = 1; count <= vocabulary.size(); ++count) {
                const QStringList words = vocabulary.mid(0, count);
                const QString wanted = phrase ? '"' + words.join(' ') + '"' : words.join(' ');
                QMap<Part, QStringList> expected;
                for (auto text = texts.cbegin(); text != texts.cend(); ++text) {
                    const auto missing = std::count_if(words.cbegin(), words.cend(), [&](const QString &word) { return !text->contains(word); });
                    if (missing < 2)
                        expected[missing == 1 ? Part::AllButOne : phrase && !text->join(' ').contains(words.join(' ')) ? Part::WordsApart : Part::Exact] << text.key();
                }
                QVector<Part> parts;
                if (phrase && count > 1)
                    parts << Part::WordsApart;
                if (count > 2)
                    parts << Part::AllButOne;
                QCOMPARE(index.partialParts(wanted), parts);
                for (const Part part : QVector<Part>{Part::Exact} + parts) {
                    QVector<chitra::IndexReader::TextMatch> matches;
                    QVERIFY2(index.findText(wanted, &matches, part), qPrintable(index.failure().message));
                    QStringList found;
                    for (const auto &match : std::as_const(matches)) {
                        found << match.id;
                        QString around;
                        QVERIFY(index.textAround(wanted, match.row, &around, part != Part::Exact) && !around.isEmpty());
                    }
                    expected[part].sort();
                    found.sort();
                    QVERIFY(!expected[part].isEmpty());
                    QCOMPARE(found, expected[part]);
                }
            }
        }
    }

    // A short word of a phrase is a whole word in the partial matches too; one outside a phrase is the start of a word, as
    // in the exact ones. So no photo is in two parts.
    void shortWordsOfAPhraseAreWhole() {
        TownLibrary library;
        QVERIFY(library.make());
        SearchWorker worker(library.opts.dataDir);
        worker.writeText("apart", "you know what i love");
        worker.writeText("starts", "ice lovely your");
        worker.writeText("longer", "i said you are lovely");
        worker.writeText("two", "love ice you");
        // Every text of these, the first three as a phrase or not.
        const QVector<QStringList> places{{"i love you", "you love i", "ice love you", "i lovely your", "love"},
                                          {"", "ab", "abbey"}, {"", "harbour", "harbours"}, {"", "if"}};
        int count = 0;
        for (const QString &phrase : places[0]) {
            for (const QString &ab : places[1]) {
                for (const QString &harbour : places[2]) {
                    for (const QString &other : places[3])
                        worker.writeText(QStringLiteral("mix%1").arg(count++), QStringList{ab, phrase, harbour, other}.join(' '));
                }
            }
        }
        chitra::IndexReader index(library.opts.dataDir);
        QVERIFY(index.open(true));
        using Part = chitra::IndexReader::TextPart;
        const auto find = [&](const QString &words, Part part) {
            QStringList ids;
            QVector<chitra::IndexReader::TextMatch> matches;
            if (!index.findText(words, &matches, part))
                return QStringList{index.failure().message};
            for (const auto &match : std::as_const(matches))
                ids << match.id;
            return ids;
        };
        const QStringList apart = find("\"i love you\"", Part::WordsApart), lacking = find("\"i love you\"", Part::AllButOne);
        QVERIFY(apart.contains("apart") && apart.contains("longer"));
        QVERIFY(!apart.contains("starts") && !lacking.contains("starts"));
        QVERIFY(!apart.contains("two") && lacking.contains("two"));
        // Quoted one by one they are whole words too.
        const QString each = QStringLiteral("\"i\" \"love\" \"you\"");
        QVERIFY(find(each, Part::Exact).contains("apart"));
        QVERIFY(find(each, Part::AllButOne).contains("two"));
        for (const Part part : {Part::Exact, Part::WordsApart, Part::AllButOne})
            QVERIFY(!find(each, part).contains("starts"));

        for (const QString words : {"\"i love you\" ab harbour", "ab harbour \"i love you\"", "\"i love you\" i", "i \"i love you\" yo",
                                    "\"love you\" ab", "\"ab\" \"harbour\" \"i love\"", "\"ab\" \"harbour\" \"i\"", "ab i harbour"}) {
            QSet<QString> seen;
            for (const Part part : QVector<Part>{Part::Exact} + index.partialParts(words)) {
                const QStringList ids = find(words, part);
                QVERIFY2(!ids.isEmpty(), qPrintable(QStringLiteral("%1: part %2").arg(words).arg(int(part))));
                for (const QString &id : ids) {
                    QVERIFY2(!seen.contains(id), qPrintable(words + ": " + id));
                    seen.insert(id);
                }
            }
        }
        // Each different word once, short or not: two words, and so none with one of them.
        QCOMPARE(index.partialParts("you \"love you\" love"), QVector<Part>{Part::WordsApart});
    }

    // A word is what stands between spaces, in quotes too: the tokenizer splits a date, a price, an address and a Hindi
    // word (at its vowel signs), but no photo with the pieces here and there is asked for.
    void aWordWithPunctuationStaysWhole() {
        TownLibrary library;
        QVERIFY(library.make());
        SearchWorker worker(library.opts.dataDir);
        using Part = chitra::IndexReader::TextPart;
        // Each alone: in a text as it stands, and its pieces apart.
        const QVector<QPair<QString, QString>> alone{{"12/05/2024", "05 on 12 in 2024"}, {"30.66", "66 then 30"}, {"don't", "t for don"},
                                                     {"jo@example.com", "com of jo in example"}, {"U.S.A.", "a for u and s"},
                                                     {QString::fromUtf8("हिन्दी"), QString::fromUtf8("दी हि न्")}};
        for (int i = 0; i < alone.size(); ++i) {
            worker.writeText(QStringLiteral("whole%1").arg(i), "before " + alone[i].first + " after");
            worker.writeText(QStringLiteral("pieces%1").arg(i), alone[i].second);
        }
        worker.writeText("bill", "eggs 12/05/2024");
        worker.writeText("scattered", "12 eggs 05 2024");
        worker.writeText("book", QString::fromUtf8("किताब की हिन्दी"));
        worker.writeText("letters", QString::fromUtf8("ब क त हिन्दी"));
        chitra::IndexReader index(library.opts.dataDir);
        QVERIFY(index.open(true));
        const auto find = [&](const QString &words, Part part) {
            QStringList ids;
            QVector<chitra::IndexReader::TextMatch> matches;
            if (!index.findText(words, &matches, part))
                return QStringList{index.failure().message};
            for (const auto &match : std::as_const(matches))
                ids << match.id;
            ids.sort();
            return ids;
        };
        for (int i = 0; i < alone.size(); ++i) {
            const QString quoted = '"' + alone[i].first + '"';
            QVERIFY2(index.partialParts(quoted).isEmpty(), qPrintable(quoted));
            QStringList expected{QStringLiteral("whole%1").arg(i)};
            if (i == 0)
                expected.prepend("bill");
            if (i == 5)
                expected = QStringList{"book", "letters"} + expected;
            QCOMPARE(find(quoted, Part::Exact), expected);
        }
        QCOMPARE(index.partialParts("\"12/05/2024 eggs\""), QVector<Part>{Part::WordsApart});
        QCOMPARE(find("\"12/05/2024 eggs\"", Part::WordsApart), QStringList{"bill"});
        const QString hindi = QString::fromUtf8("\"हिन्दी किताब\"");
        QCOMPARE(index.partialParts(hindi), QVector<Part>{Part::WordsApart});
        QCOMPARE(find(hindi, Part::WordsApart), QStringList{"book"});
    }

    // `chitra search` and MCP page through both parts as one list, which says what each photo is.
    void pagesGoOnWithThePartialMatches() {
        TextLibrary library;
        QVERIFY(library.make());
        chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
        chitra::IndexReader index(library.opts.dataDir);
        QString error;
        QVERIFY(catalog.open(&error) && index.open(true));
        chitra::query::IndexSearch wanted;
        for (const auto &[words, ranked, expected] : {std::tuple{"blue harbour festival", false, "0 3 6 1p 4p 5p 9p"},
                                                      {"blue harbour festival", true, "6 0 3 9p 4p 1p 5p"},
                                                      {"\"blue harbour festival\"", false, "0 6 3p 1p 4p 5p 9p"},
                                                      {"\"blue harbour festival\"", true, "6 0 3p 9p 4p 1p 5p"}}) {
            wanted.words = words;
            wanted.vector = ranked ? anyDescription() : QByteArray();
            for (int limit = 1; limit <= 8; ++limit) {
                QStringList all;
                for (int offset = 0; offset < 9; offset += limit) {
                    chitra::query::Page page;
                    page.limit = limit;
                    page.offset = offset;
                    const QJsonObject result = catalog.search({}, page, index, wanted, &error);
                    QVERIFY2(error.isEmpty(), qPrintable(error));
                    QCOMPARE(result["total"].toInt(), 7);
                    QCOMPARE(result["partial_total"].toInt(-1), QString(expected).count('p'));
                    const QJsonArray assets = result["assets"].toArray();
                    QCOMPARE(assets.size(), std::clamp(7 - offset, 0, limit));
                    for (const QJsonValue &asset : assets) {
                        const QString row = library.numbers({asset["id"].toString()});
                        all << row + (asset["partial"].toBool() ? "p" : "");
                        QVERIFY(!asset["ocr"].toString().isEmpty() && library.texts[row.toInt()].contains(asset["ocr"].toString().left(4)));
                    }
                }
                QCOMPARE(all.join(' '), QString(expected));
            }
        }
        // The text around is that of the words it has, wherever they are.
        wanted.vector.clear();
        wanted.words = "\"list harbour nowhere\"";
        QCOMPARE(catalog.search({}, {}, index, wanted, &error)["assets"][0]["ocr"].toString(), library.texts[1]);
        // Nothing of it with two words.
        wanted.words = "blue harbour";
        const QByteArray two = QJsonDocument(catalog.search({}, {}, index, wanted, &error)).toJson();
        QVERIFY2(two.contains("\"total\": 5") && !two.contains("partial"), two);
        // None found is said too.
        wanted.words = "nowhere at all";
        const QJsonObject none = catalog.search({}, {}, index, wanted, &error);
        QCOMPARE(none["total"].toInt(-1), 0);
        QCOMPARE(none["partial_total"].toInt(-1), 0);

        // For a description whose only exact photos are of other days, it says so, whatever partial ones the day has.
        wanted.words = "\"blue harbour festival\"";
        wanted.vector = anyDescription();
        wanted.description = "dogs";
        chitra::query::Filters day;
        day.from = day.to = QDate(2024, 12, 31); // row 3
        const QJsonObject other = catalog.search(day, {}, index, wanted, &error);
        QCOMPARE(other["total"].toInt(), 1);
        QCOMPARE(other["partial_total"].toInt(), 1);
        QCOMPARE(other["without_place_and_dates"]["total"].toInt(), 2); // 0 and 6
        wanted.vector.clear();
        wanted.description.clear();

        // The shelf counts the search's own, but who is in any photo on screen.
        wanted.words = "blue harbour festival";
        const auto shelf = catalog.shelf({}, &index, wanted, chitra::query::ShelfPlaces::None, true, [] { return false; }, &error);
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QCOMPARE(shelf.total, 3);
        QCOMPARE(shelf.people.value("Anna").photos, 3); // 0, 4 and 5
    }

    // The field sends what is in quotes as a phrase, or a whole word: 9 has "Harbours".
    void theFieldShowsPartialMatches() {
        TextLibrary library;
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        chitra::SearchController *search = backend.search();
        const auto run = [&](const QString &text) {
            backend.leaveSearch();
            search->run(text);
            return searchEnds(search) ? library.shownParts(backend) + " [" + groupsBelow(*backend.rowModel()) + "]" : QString("still running");
        };
        QCOMPARE(run("\"blue\" \"harbour\" \"festival\""), QString("0 3 6 | 1 4 5 9 |  [Partial matches 4]"));
        QVERIFY(!search->isRanked());
        QCOMPARE(run("\"blue\" \"harbour\""), QString("0 3 4 6 |  |  []"));
        QCOMPARE(run("\"blue harbour festival\""), QString("0 6 | 3 1 4 5 9 |  [Partial matches 5]"));
        QCOMPARE(run("\"blue festival\""), QString("5 | 0 3 6 |  [Partial matches 3]"));
        QCOMPARE(run("solvang \"blue\" \"harbour\" \"tonight\""), QString(" | 0 3 | 6 []")); // without days, and so no timeline
        QVERIFY(search->isRanked());
        QCOMPARE(rowTexts(*backend.rowModel()).value(0), QString("[Partial matches 2 0]"));
        QVERIFY(execSql(QDir(library.opts.dataDir).filePath("index.db"), "UPDATE ocr_text SET text = 'blue festival' WHERE rowid = 8;")); // row 3
        QCOMPARE(run("solvang \"blue\" \"harbour\" \"festival\""), QString("0 | 3 | 6 [Partial matches 1, Near Solvang 1]"));
        // With a description each part is in its order.
        QCOMPARE(run("dogs \"blue\" \"harbour\" \"festival\""), QString("6 0 | 9 4 1 5 3 |  []"));
        QVERIFY(search->isRanked());
        // After a check (#994) those of its own are the first two groups.
        search->setCheckWait(std::chrono::minutes(10));
        search->setChecking(true);
        library.worker->checks({{"likely", QJsonObject{{"icloud:" + library.rows[0].id, 0.9}, {"icloud:" + library.rows[9].id, 0.9}}}});
        QCOMPARE(run("dogs \"blue\" \"harbour\" \"festival\""),
                 QString(" | 9 4 1 5 3 |  [Best matches 1, More matches 1, Partial matches 5]"));
        QCOMPARE(rowTexts(*backend.rowModel()).filter("["), (QStringList{"[Best matches 1 0]", "[More matches 1 0]", "[Partial matches 5 0]"}));
        QCOMPARE(library.numbers({backend.rowModel()->compositeKeyAt(0).section('|', 1), backend.rowModel()->compositeKeyAt(1).section('|', 1)}), QString("0 6"));
        // Only those of its own are asked about. Here it has none.
        const qsizetype asked = library.worker->asked().size();
        QCOMPARE(run("dogs \"blue\" \"harbour\" \"nowhere\""), QString(" | 9 6 4 0 |  []"));
        QCOMPARE(search->confirmed(), -1);
        QCOMPARE(library.worker->asked().size(), asked);
        search->setChecking(false);
        // A face that is hardly Anna's is no surer for the words.
        for (const auto &[likeness, byFace] : {std::pair{1., "likely"}, {0.48, "unsure"}}) {
            library.worker->faces("p1", {library.rows[0].id}, likeness);
            QCOMPARE(run("Anna \"festival blue\""), QString(" | 0 |  []"));
            QCOMPARE(search->byFace(), QString(byFace));
        }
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
        // Checked (#994), the town's own are two groups, and those around it follow.
        find({9, 6, 3, 2, 0, 5});
        worker.checks({{"likely", QJsonObject{{"icloud:" + library.rows[0].id, 0.9}, {"icloud:" + library.rows[6].id, 0.9}}}});
        search->setCheckWait(std::chrono::minutes(10));
        search->setChecking(true);
        search->run("wine bottle in solvang");
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString(" | 0 3 6 2 5"));
        QCOMPARE(groupsBelow(*backend.rowModel()), QString("Best matches 1, More matches 1, Near Solvang 3"));
        QCOMPARE(worker.asked().last(), "check wine bottle in icloud:" + library.rows[3].id + " icloud:" + library.rows[0].id);
    }

    // A town that no photo is named after is never the first meaning of a word: it is one turn away, before the plain
    // words. Choosing it shows the photos around it, and it stays in the recent searches.
    void aTownOnlyNearPhotosIsAnotherMeaning() {
        using Chip = chitra::SearchChip;
        using Near = chitra::NearTowns;
        const auto read = [](const QString &text, const chitra::SearchNames &names, const QVector<chitra::SearchTurn> &turns = {}, const QVector<Chip> &chips = {}) {
            return chitra::readSearch(text, chips, names, QLocale("en"), QDate(2025, 7, 1), turns);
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
        QCOMPARE(meanings(read("mountain-view", names)), QStringList{"Near Mountain View"});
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
        // Two in one spot are told apart by their names.
        const Near spot({{{"Napanee", 44.25012, -76.94944, 1}, {}}, {{"Greater Napanee", 44.25012, -76.94944, 1.5}, "Ontario"}});
        for (const char *name : {"Napanee", "Greater Napanee"}) {
            QVERIFY(spot.at(name, 44.25012, -76.94944));
            QCOMPARE(spot.at(name, 44.25012, -76.94944)->typed, QString(name));
        }
        QVERIFY(!spot.at("Kingston", 44.25012, -76.94944) && !spot.at("Napanee", 44.25, -76.95));
        QVERIFY(!Near().at("", 0, 0) && Near().starting("s", 8).isEmpty() && Near().called("s").isEmpty());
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
            // Misspelled, it is guessed.
            const auto guessed = [&] {
                const QVariantMap guess = shelf->guesses().value(0).toMap();
                return guess.value("label").toString() + ' ' + guess.value("photos").toString() + ' ' + guess.value("guess").toString();
            };
            shelf->setTyped("buelton");
            QTRY_COMPARE_WITH_TIMEOUT(guessed(), QString("Near Buellton 9 buellton"), kWorkerMs);
            QVERIFY(shelf->towns().isEmpty());
            // Counted again for someone, it stays there until the new number is.
            QStringList shown;
            const auto watch = connect(shelf, &chitra::SearchSuggestions::townsChanged, this, [&] { shown << guessed(); });
            QVERIFY(search->pickPerson("Anna", QString()));
            QTRY_COMPARE_WITH_TIMEOUT(guessed(), QString("Near Buellton 2 buellton"), kWorkerMs);
            disconnect(watch);
            QCOMPARE(shown, QStringList{"Near Buellton 2 buellton"});
            QVERIFY(searchEnds(search));
            backend.leaveSearch();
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

            QVERIFY(search->pickNearTown(tile.value("name").toString(), tile.value("lat").toDouble(), tile.value("lon").toDouble(), QString()));
            QVERIFY(searchEnds(search));
            QCOMPARE(library.shown(backend), QString(" | 4 7"));
            QCOMPARE(backend.rowModel()->index(0).data(chitra::PhotoRowModel::HeaderLabelRole).toString(), QString("Near Buellton"));
            QVERIFY(search->isRanked()); // no days: laid out dense
            QCOMPARE(shelf->towns().size(), 0);
            QVERIFY(!search->pickNearTown("Buellton", tile.value("lat").toDouble(), tile.value("lon").toDouble())); // there already
            QVERIFY(!search->pickNearTown("Buellton", 1, 2));
            shelf->setActive(false); // open, it lists what it did when it opened
            search->rerun();
            QVERIFY(searchEnds(search));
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

    // With a town chosen the shelf offers everyone who is on screen, also around it; its years are the town's own.
    void theShelfOffersThePeopleAroundATown() {
        TownLibrary library;
        library.spots << TownLibrary::Spot{39.8010, -89.6440, "Springfield"} << TownLibrary::Spot{39.6760, -89.7040, "Chatham"}
                      << TownLibrary::Spot{37.2090, -93.2920, "Springfield"} << TownLibrary::Spot{37.1200, -93.4800, "Republic"};
        QVERIFY(library.make());
        QVERIFY(execSql(library.dbPath(), "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Anna', 1), "
                                          "('icloud', 'p2', 'Ben', 1), ('icloud', 'p3', 'Cleo', 1), ('icloud', 'p4', 'Dan', 1);"));
        SearchWorker worker(library.opts.dataDir);
        worker.faces("p1", {library.rows[4].id, library.rows[7].id});  // around Solvang, and just too far
        worker.faces("p2", {library.rows[0].id, library.rows[2].id}); // in it and around it
        worker.faces("p3", {library.rows[9].id, library.rows[12].id}); // San Jose, and around the Springfield of Illinois
        worker.faces("p4", {library.rows[14].id}); // around that of Missouri
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        const auto offered = [&] {
            QStringList out;
            for (const QVariant &person : shelf->people())
                out << person.toMap().value("name").toString() + ' ' + person.toMap().value("photos").toString();
            out.sort();
            return shelf->isReady() ? out.join(", ") : QString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(offered(), QString("Anna 2, Ben 2, Cleo 2, Dan 1"), kWorkerMs);
        QVERIFY(search->pickTown("Solvang", QString()));
        QTRY_COMPARE_WITH_TIMEOUT(offered(), QString("Anna 1, Ben 2"), kWorkerMs);
        int inMonths = 0;
        for (const QVariant &month : shelf->months())
            inMonths += month.toMap().value("photos").toInt();
        QCOMPARE(inMonths, 2); // its own
        // What the tile says is what is found.
        QVERIFY(search->pickPerson("Anna", QString()));
        QVERIFY(searchEnds(search));
        QCOMPARE(library.shown(backend), QString(" | 4"));

        // The towns of that name that the photos found are of, as in the search.
        const auto count = [&](const QDate &to) {
            chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
            chitra::IndexReader index(library.opts.dataDir);
            QString error;
            if (!catalog.open(&error) || !index.open(false))
                return QString("not open");
            chitra::query::Filters springfield;
            springfield.towns << "Springfield";
            springfield.to = to;
            const auto shown = catalog.shelf(springfield, &index, {}, chitra::query::ShelfPlaces::None, true, [] { return false; }, &error);
            return error + QStringLiteral("%1: Cleo %2, Dan %3").arg(shown.total).arg(shown.people.value("Cleo").photos).arg(shown.people.value("Dan").photos);
        };
        QCOMPARE(count({}), QString("2: Cleo 1, Dan 1"));
        QCOMPARE(count(QDate(2024, 12, 22)), QString("1: Cleo 0, Dan 1")); // of Missouri only, though the photo near Illinois is that old too
    }

    // Backspace gives back the name that finds the town again, not where it is; and of two towns in one spot, the one picked.
    void aTownFromTheShelfIsTheOneOfItsTile() {
        TownLibrary library;
        library.spots << TownLibrary::Spot{39.8010, -89.6440, "Springfield"} << TownLibrary::Spot{39.9290, -75.3280, "Springfield"}
                      << TownLibrary::Spot{44.3000, -77.0500, nullptr};
        QVERIFY(library.make());
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        const auto tile = [&](const QString &label) {
            for (const QVariant &one : shelf->towns()) {
                if (one.toMap().value("label") == label)
                    return one.toMap();
            }
            return QVariantMap();
        };
        const auto pick = [&](const QVariantMap &one) {
            return search->pickNearTown(one.value("name").toString(), one.value("lat").toDouble(), one.value("lon").toDouble(), QString()) && searchEnds(search);
        };
        for (const auto &[typed, label, name] : {std::tuple{"springf", "Near Springfield, Pennsylvania", "Springfield"},
                                                 std::tuple{"napan", "Near Napanee", "Napanee"}, std::tuple{"napan", "Near Greater Napanee", "Greater Napanee"}}) {
            shelf->setTyped(typed);
            QTRY_VERIFY2_WITH_TIMEOUT(!tile(label).isEmpty(), label, kWorkerMs);
            QVERIFY(pick(tile(label)));
            QCOMPARE(search->chips().value(0).toMap().value("label").toString(), QString(label));
            QCOMPARE(search->takeLastChipAsText(), QString(name));
        }
    }

    // The sample library has no index: with quoted text, which needs one, nothing is counted, and it doesn't fail either.
    void theSampleLibraryCountsNoTownsNearQuotedText() {
        TownLibrary library;
        QVERIFY(library.make());
        library.opts.demo = true;
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        shelf->setTyped("bue");
        QTRY_COMPARE_WITH_TIMEOUT(shelf->towns().size(), 1, kWorkerMs);
        QSignalSpy logged(shelf, &chitra::SearchSuggestions::logged);
        search->run("\"exit\"");
        QTRY_COMPARE_WITH_TIMEOUT(shelf->towns().size(), 0, kWorkerMs);
        shelf->setTyped("buel");
        QTest::qWait(300); // a count, and not one after the other
        QCOMPARE(shelf->towns().size(), 0);
        QVERIFY(logged.size() <= 1);
        backend.leaveSearch();
        QTRY_COMPARE_WITH_TIMEOUT(shelf->towns().size(), 1, kWorkerMs);
    }

    // The first towns that a word begins can all be near none of the chips' photos: those after them are tried too.
    // The tiles that are there stay where they are.
    void theShelfLooksPastTownsWithoutPhotosOfTheChips() {
        TownLibrary library;
        library.spots << TownLibrary::Spot{34.0500, -118.2500, nullptr} << TownLibrary::Spot{40.7100, -74.0000, nullptr}
                      << TownLibrary::Spot{51.5000, -0.1200, nullptr};
        QVERIFY(library.make());
        QVERIFY(execSql(library.dbPath(), "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Anna', 1);"));
        SearchWorker worker(library.opts.dataDir);
        worker.faces("p1", {library.rows[4].id, library.rows[9].id}); // Santa Ynez, San Jose
        chitra::Backend backend(library.opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(library.rows.size()), kWorkerMs);
        chitra::SearchController *search = backend.search();
        chitra::SearchSuggestions *shelf = search->suggestions();
        shelf->setActive(true);
        QVERIFY(search->pickPerson("Anna", QString()));
        QTRY_VERIFY_WITH_TIMEOUT(shelf->isReady() && !shelf->isCounting(), kWorkerMs);
        // The names in the order they are tried, and those near one of her two photos, not both.
        chitra::query::Catalog catalog(library.opts.dataDir, library.opts.cacheDir);
        QString error;
        QVERIFY(catalog.open(&error));
        QVector<chitra::NearTowns::Town> towns;
        for (const auto &near : catalog.names(&error).near)
            towns.append({near.town, near.where});
        const chitra::NearTowns all(towns);
        const auto expected = [&](const QString &word) {
            QStringList out;
            for (const chitra::SearchChip &chip : all.starting(word, 64)) {
                const int photos = int(chip.near.kmTo(library.spots[4].lat, library.spots[4].lon) <= chitra::query::kNearbyKm)
                    + int(chip.near.kmTo(library.spots[9].lat, library.spots[9].lon) <= chitra::query::kNearbyKm);
                if (photos == 1 && out.size() < 8)
                    out << chip.label;
            }
            return out;
        };
        const auto listed = [&] {
            QStringList out;
            for (const QVariant &tile : shelf->towns())
                out << tile.toMap().value("label").toString();
            return out;
        };
        bool late = false; // the first of them came after eight others
        for (const char *word : {"b", "c", "h", "bue"}) {
            const QStringList wanted = expected(word);
            QVERIFY2(!wanted.isEmpty(), word);
            const auto first = all.starting(word, 8);
            late |= std::none_of(first.cbegin(), first.cend(), [&](const chitra::SearchChip &chip) { return wanted.contains(chip.label); });
            QVector<QStringList> steps;
            const auto follow = connect(shelf, &chitra::SearchSuggestions::townsChanged, this, [&] { steps << listed(); });
            shelf->setTyped(word);
            QTRY_COMPARE_WITH_TIMEOUT(listed(), wanted, kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!shelf->isCounting(), kWorkerMs);
            QCoreApplication::processEvents();
            QCOMPARE(listed(), wanted);
            disconnect(follow);
            for (qsizetype i = 1; i < steps.size(); ++i)
                QVERIFY2(steps[i].mid(0, steps[i - 1].size()) == steps[i - 1], qPrintable(steps[i - 1].join(", ") + " -> " + steps[i].join(", ")));
        }
        QVERIFY(late);
        // None at all: it stops, and doesn't try again for the same word.
        const int counts = shelf->countsBegun();
        shelf->setTyped("zzz");
        QCoreApplication::processEvents();
        QVERIFY(!shelf->isCounting() && shelf->towns().isEmpty());
        QCOMPARE(shelf->countsBegun(), counts);
    }
};

CHITRA_TEST_CLASS(NearbyTests)

#include "chitra_tests_nearby.moc"
