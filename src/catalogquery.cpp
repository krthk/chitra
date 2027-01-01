#include "catalogquery.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QScopeGuard>
#include <QTimeZone>
#include <QVariant>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <set>
#include <unordered_map>

#include "basemap.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "heropicker.h"
#include "indexreader.h"
#include "places.h"
#include "regions.h"
#include "sqlstatement.h"

namespace chitra::query {

namespace {

constexpr double kPi = 3.14159265358979323846;

QString readError(const QString &detail) {
    return QStringLiteral("could not read the photo library: %1").arg(detail);
}

// The singular names of the MediaKind bits, in bit order (kMediaKindViews holds the view keys).
constexpr const char *kKindNames[kMediaKindCount] = {
    "video", "live", "portrait", "panorama", "timelapse", "slomo", "burst", "screenshot", "animated",
};

// The media_kinds bit for a name, 0 for "photo" (not a video), -1 when unknown.
int kindBit(const QString &kind) {
    if (kind == QLatin1String("photo"))
        return 0;
    for (int i = 0; i < kMediaKindCount; ++i) {
        if (kind == QLatin1String(kKindNames[i]))
            return 1 << i;
    }
    const int bit = mediaKindForView(kind);
    return bit != 0 ? bit : -1;
}

QString jsonList(const QStringList &values) {
    return QString::fromUtf8(QJsonDocument(QJsonArray::fromStringList(values)).toJson(QJsonDocument::Compact));
}

void sqlDistanceKm(sqlite3_context *context, int, sqlite3_value **v) {
    sqlite3_result_double(context, haversineKm(sqlite3_value_double(v[0]), sqlite3_value_double(v[1]),
                                               sqlite3_value_double(v[2]), sqlite3_value_double(v[3])));
}

// chitra_in_region(latitude, longitude, region id)
void sqlInRegion(sqlite3_context *context, int, sqlite3_value **v) {
    auto *regions = static_cast<Regions *>(sqlite3_user_data(context));
    sqlite3_result_int(context, regions->contains(sqlite3_value_int(v[2]), sqlite3_value_double(v[0]),
                                                  sqlite3_value_double(v[1])));
}

// chitra_in_feature(latitude, longitude, feature id)
void sqlInFeature(sqlite3_context *context, int, sqlite3_value **v) {
    auto *places = static_cast<Places *>(sqlite3_user_data(context));
    sqlite3_result_int(context, places->contains(sqlite3_value_int(v[2]), sqlite3_value_double(v[0]),
                                                 sqlite3_value_double(v[1])));
}

bool hasLocation(sqlite3_value **v) {
    return sqlite3_value_type(v[0]) != SQLITE_NULL && sqlite3_value_type(v[1]) != SQLITE_NULL;
}

// NULL without a name.
void resultName(sqlite3_context *context, const QString &name) {
    const QByteArray utf8 = name.toUtf8();
    if (!utf8.isEmpty())
        sqlite3_result_text(context, utf8.constData(), int(utf8.size()), SQLITE_TRANSIENT);
}

// chitra_country(latitude, longitude): its name, NULL without a location or a country
void sqlCountry(sqlite3_context *context, int, sqlite3_value **v) {
    if (!hasLocation(v))
        return;
    auto *regions = static_cast<Regions *>(sqlite3_user_data(context));
    resultName(context, regions->region(regions->at(sqlite3_value_double(v[0]), sqlite3_value_double(v[1])).country).name);
}

// chitra_state(latitude, longitude): "Punjab, India", as --place takes it: other countries have one of that name.
void sqlState(sqlite3_context *context, int, sqlite3_value **v) {
    if (!hasLocation(v))
        return;
    auto *regions = static_cast<Regions *>(sqlite3_user_data(context));
    const Regions::Location at = regions->at(sqlite3_value_double(v[0]), sqlite3_value_double(v[1]));
    if (at.state >= 0)
        resultName(context, regions->region(at.state).name + QStringLiteral(", ") + regions->region(at.country).name);
}

bool isNear(const MapTown &town, double lat, double lon) {
    return haversineKm(lat, lon, town.lat, town.lon) <= kNearbyKm + town.reachKm;
}

// Which of the towns of one name a place that is named so is named after: the one whose edge is nearest
// (Basemap::nearestTownName), and never one farther away than kMaxNamedKm, which most are by their latitude alone.
// -1: none of them, as when it was named by another map.
qsizetype closestOf(const QVector<MapTown> &towns, double lat, double lon) {
    constexpr double kMostDegrees = 1.0;
    static_assert(Basemap::kMaxNamedKm < 111.0 * kMostDegrees);
    qsizetype closest = -1;
    double least = std::numeric_limits<double>::max();
    for (qsizetype i = 0; i < towns.size(); ++i) {
        if (std::abs(towns[i].lat - lat) > kMostDegrees)
            continue;
        const double km = haversineKm(lat, lon, towns[i].lat, towns[i].lon); // the limit is for its point, not its edge
        if (km <= Basemap::kMaxNamedKm && km - towns[i].reachKm < least) {
            least = km - towns[i].reachKm;
            closest = i;
        }
    }
    return closest;
}

// A prepared statement with its values bound in order to the '?' placeholders.
class Statement : public SqlStatement {
public:
    Statement(sqlite3 *db, const QString &sql, const QVariantList &values = {}) : SqlStatement(db, sql) { bind(values); }

    // From the start, with other values.
    void again(const QVariantList &values) {
        SqlStatement::again();
        bind(values);
    }
    // After the last next(): false (with a message) if the statement failed.
    bool check(QString *message) const {
        if (!done() && message)
            *message = readError(error());
        return done();
    }

private:
    void bind(const QVariantList &values) {
        for (int i = 0; i < values.size(); ++i) {
            const QVariant &value = values.at(i);
            if (value.typeId() == QMetaType::Double)
                set(i + 1, value.toDouble());
            else if (value.typeId() == QMetaType::QString)
                set(i + 1, value.toString());
            else
                set(i + 1, value.toLongLong());
        }
    }
};

QString toString(std::string_view text) {
    return QString::fromUtf8(text.data(), qsizetype(text.size()));
}

// One read snapshot, so a total and its page agree while the sidecar writes.
class ReadTransaction {
public:
    explicit ReadTransaction(CatalogDb &db) : m_db(db) { m_db.beginRead(); }
    ~ReadTransaction() { m_db.endRead(); }

private:
    CatalogDb &m_db;
};

// Only the iCloud photo library: not Shared Albums, nor files still waiting to upload.
constexpr QLatin1String kLibrarySources("SELECT s.source_id FROM sources s WHERE s.kind = 'icloud'");

// Whether photos, by their rows, are of the library and not of a Shared Album.
class LibraryRows {
public:
    explicit LibraryRows(sqlite3 *db)
        : m_photo(db, QStringLiteral("SELECT 1 FROM assets WHERE rowid = ? AND source_id IN (%1)").arg(kLibrarySources)) {}
    bool contains(qint64 row) {
        m_photo.again({row});
        return m_photo.next();
    }

private:
    Statement m_photo;
};

// The columns assetJson() reads. They need `a` (assets) and `m` (masters).
constexpr QLatin1String kAssetColumns(
    "a.source_id, a.asset_id, a.capture_epoch_ms, a.tz_offset_sec, a.is_favorite, a.media_kinds, "
    "COALESCE(m.item_type, 'image'), COALESCE(m.width, 0), COALESCE(m.height, 0), a.duration_ms, "
    "COALESCE(m.filename, ''), a.latitude, a.longitude");
constexpr int kAssetColumnCount = 13;
// The order of the grid, or all of it reversed: the same index serves both.
constexpr QLatin1String kNewestFirst("a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC");
constexpr QLatin1String kOldestFirst("a.local_day ASC, a.capture_epoch_ms ASC, a.asset_id ASC");
constexpr QLatin1String kMastersJoin(
    " LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id");

// One photo by id, in any source that has photos a search can return: the library and Shared
// Albums. Listing them lets the (source_id, asset_id) primary key find the row.
constexpr QLatin1String kVisibleById(
    "a.source_id IN (SELECT source_id FROM sources WHERE kind IN ('icloud', 'icloud_shared')) "
    "AND a.asset_id = ? AND a.is_deleted = 0 AND a.is_hidden != 1"); // also one folded under its burst's top photo

// How many degrees of latitude that is: a hair more, so that rounding can't leave the edge of a circle out.
double degreesOf(double km) {
    return (km / kEarthRadiusKm + 1e-8) * 180.0 / kPi;
}

// A photo in a circle: in a box around it, for idx_assets_geo, then by the exact distance.
QString circleSql(const LatLon &center, double km, QLatin1String prefix, QVariantList *values) {
    const double angle = km / kEarthRadiusKm + 1e-8;
    const double south = center.lat - degreesOf(km), north = center.lat + degreesOf(km);
    QString circle = QStringLiteral("%1latitude BETWEEN ? AND ?").arg(prefix);
    *values << south << north;
    // A circle that reaches a pole takes every longitude.
    if (south > -90.0 && north < 90.0) {
        const double dLon = std::asin(std::min(1.0, std::sin(angle) / std::cos(center.lat * kPi / 180.0))) * 180.0 / kPi;
        double west = center.lon - dLon, east = center.lon + dLon;
        const bool wraps = west < -180.0 || east > 180.0;
        if (west < -180.0)
            west += 360.0;
        if (east > 180.0)
            east -= 360.0;
        circle += QStringLiteral(" AND (%1longitude >= ? %2 %1longitude <= ?)").arg(prefix, wraps ? QLatin1String("OR") : QLatin1String("AND"));
        *values << west << east;
    }
    *values << center.lat << center.lon << km;
    return QStringLiteral("(%1 AND chitra_km(%2latitude, %2longitude, ?, ?) <= ?)").arg(circle, prefix);
}

// The photos the index found, for Among::Ranked: a JSON array of [source, id, place in the caller's list].
constexpr QLatin1String kWithRanked("WITH ranked AS MATERIALIZED (SELECT value ->> 0 AS source_id, value ->> 1 AS asset_id, "
                                    "value ->> 2 AS place FROM json_each(?)) ");

// Zero is what sync stores for a photo without a date. One from before 1970 is less.
QJsonValue isoTime(qint64 epochMs, int tzOffsetSec) {
    if (epochMs == 0)
        return {};
    return QDateTime::fromMSecsSinceEpoch(epochMs, QTimeZone::fromSecondsAheadOfUtc(tzOffsetSec))
        .toString(Qt::ISODate);
}

QJsonObject assetJson(const Statement &row, Basemap &basemap, Regions &regions, bool withGps) {
    const bool video = row.text(6) == QLatin1String("video");
    const int bits = int(row.integer(5)) | (video ? MediaVideo : 0);
    QJsonArray kinds;
    if (!(bits & MediaVideo))
        kinds << QStringLiteral("photo");
    for (int i = 0; i < kMediaKindCount; ++i) {
        if (bits & (1 << i))
            kinds << QLatin1String(kKindNames[i]);
    }
    QJsonObject out{
        {QStringLiteral("id"), row.text(1)},
        {QStringLiteral("source"), row.text(0)},
        {QStringLiteral("captured"), isoTime(row.integer(2), int(row.integer(3)))},
        {QStringLiteral("kind"), kinds},
        {QStringLiteral("favorite"), row.integer(4) != 0},
        {QStringLiteral("width"), row.integer(7)},
        {QStringLiteral("height"), row.integer(8)},
        {QStringLiteral("filename"), row.text(10)},
    };
    if (video && row.integer(9) > 0)
        out.insert(QStringLiteral("duration_s"), double(row.integer(9)) / 1000.0);
    if (!row.isNull(11) && !row.isNull(12)) {
        const double lat = row.real(11), lon = row.real(12);
        if (const QString place = basemap.nearestPlaceName(lat, lon); !place.isEmpty())
            out.insert(QStringLiteral("place"), place);
        const Regions::Location location = regions.at(lat, lon);
        if (location.country >= 0)
            out.insert(QStringLiteral("country"), regions.region(location.country).name);
        if (location.state >= 0)
            out.insert(QStringLiteral("region"), regions.region(location.state).name);
        if (withGps) {
            out.insert(QStringLiteral("latitude"), lat);
            out.insert(QStringLiteral("longitude"), lon);
        }
    }
    return out;
}

} // namespace

bool isKnownKind(const QString &kind) {
    return kindBit(kind) >= 0;
}

QStringList kindNames() {
    QStringList names{QStringLiteral("photo")};
    for (const char *name : kKindNames)
        names << QLatin1String(name);
    return names;
}

// The FROM and WHERE that the filters select, shared by search and stats.
struct Catalog::Scope {
    QString from;  // "assets a ..." with any joins the filters need
    QString where; // over a (and d, when detailsJoined)
    QVariantList values;
    bool detailsJoined = false;
    QJsonArray area; // what each place, and near, resolved to
};

Catalog::Catalog(const QString &dataDir, const QString &cacheDir)
    : m_db(std::make_unique<CatalogDb>(QDir(dataDir).filePath(QStringLiteral("catalog.db")))),
      m_cacheDir(cacheDir), m_regions(std::make_unique<Regions>()), m_places(std::make_unique<Places>()) {}

Catalog::~Catalog() = default;

bool Catalog::open(QString *error, Upgrade upgrade) {
    const QString dataDir = QFileInfo(m_db->dbPath()).absolutePath();
    if (upgrade == Upgrade::WhenAlone ? !m_db->upgradeAndOpenReadOnly(error, [&] { return whatElseUsesTheLibrary(dataDir); })
                                      : !m_db->openReadOnly(error))
        return false;
    const auto add = [this](const char *name, int arguments, void *data, void (*function)(sqlite3_context *, int, sqlite3_value **)) {
        sqlite3_create_function(m_db->handle(), name, arguments, SQLITE_UTF8 | SQLITE_DETERMINISTIC, data, function, nullptr, nullptr);
    };
    add("chitra_km", 4, nullptr, sqlDistanceKm);
    add("chitra_in_region", 3, m_regions.get(), sqlInRegion);
    add("chitra_in_feature", 3, m_places.get(), sqlInFeature);
    add("chitra_country", 2, m_regions.get(), sqlCountry);
    add("chitra_state", 2, m_regions.get(), sqlState);
    // chitra_place(latitude, longitude): the "place" of search(). The map is loaded for the first one.
    add("chitra_place", 2, this, [](sqlite3_context *context, int, sqlite3_value **v) {
        if (hasLocation(v))
            resultName(context, static_cast<Catalog *>(sqlite3_user_data(context))->basemap()
                                    .nearestPlaceName(sqlite3_value_double(v[0]), sqlite3_value_double(v[1])));
    });
    return true;
}

std::optional<qint64> Catalog::lastSyncMs() {
    // chitra-sync's LAST_SYNC_KEY
    Statement row(m_db->handle(), QStringLiteral("SELECT last_sync_epoch_ms FROM sync_zones "
                                                 "WHERE source_id = 'icloud' AND zone_name = 'LastSync'"));
    return row.next() ? std::optional(row.integer(0)) : std::nullopt;
}

qint64 Catalog::notIndexed(IndexReader &index) {
    const std::optional<IndexReader::Lacking> known = index.failure().code.isEmpty() ? index.lacking() : std::nullopt;
    if (!known)
        return -1;
    // By rowid, not through an index of all photos.
    Statement row(m_db->handle(), QStringLiteral("SELECT COUNT(*) FROM assets NOT INDEXED WHERE rowid > ? AND source_id = 'icloud' "
                                                 "AND is_deleted = 0 AND is_hidden = 0"), {known->newest});
    return row.next() ? known->photos + row.integer(0) : -1;
}

Basemap &Catalog::basemap() {
    if (!m_basemap)
        m_basemap = std::make_unique<Basemap>();
    return *m_basemap;
}

bool Catalog::listAlbums(QVector<AlbumInfo> *albums, QString *error) {
    QString failure;
    *albums = m_db->listAlbums(QString(), Library::Both, &failure);
    if (failure.isEmpty())
        return true;
    *error = readError(failure);
    return false;
}

void Catalog::mentionStates(const QVector<int> &others, QJsonObject *area) {
    QJsonArray also;
    for (const int id : others) {
        const Regions::Region other = m_regions->region(id);
        if (other.isState())
            also << other.name + QStringLiteral(", ") + m_regions->region(other.country).name;
    }
    if (!also.isEmpty())
        area->insert(QStringLiteral("also"), also);
}

QJsonObject Catalog::areaOf(int id, const QVector<int> &others) {
    const Regions::Region region = m_regions->region(id);
    QJsonObject area{{QStringLiteral("kind"), region.isCountry() ? QStringLiteral("country")
                          : region.isGroup() ? QStringLiteral("region") : QStringLiteral("state")},
                     {QStringLiteral("name"), region.name}};
    if (region.isState())
        area.insert(QStringLiteral("country"), m_regions->region(region.country).name);
    mentionStates(others, &area);
    return area;
}

QString Catalog::absentPlaceCalled(const QString &name, QString *error) {
    // The photos are asked, as names() may be of before a sync, and doesn't know the towns near all of them.
    Filters there;
    QString shown;
    for (const int id : m_regions->find(name)) { // never a state, whose names are often words
        if (const Regions::Region region = m_regions->region(id); !region.isState()) {
            there.regions << id;
            if (shown.isEmpty() || region.isGroup()) // as names() has them: "america" is all of the Americas first
                shown = region.name;
        }
    }
    if (shown.isEmpty()) {
        const std::optional<MapTown> city = basemap().majorCity(name);
        if (!city)
            return {};
        there.near = LatLon{city->lat, city->lon};
        there.radiusKm = city->reachKm + kNearbyKm;
        shown = city->name;
    }
    const ReadTransaction transaction(*m_db);
    Scope scope;
    if (!resolve(there, &scope, error))
        return {};
    Statement one(m_db->handle(), QStringLiteral("SELECT 1 FROM %1 WHERE %2 LIMIT 1").arg(scope.from, scope.where), scope.values);
    return !one.next() && one.check(error) ? shown : QString(); // not checked after a row, as more may follow
}

// What a name means, best first: a country or a group of them or of states, a major city, a state, another city on the offline
// map, a park, island or other feature, another name of a city, a small town. Names match whole;
// when none does, the beginning of one will do, but not of a small town's. False: no such place.
bool Catalog::resolvePlace(const QString &name, ResolvedPlace *place, QJsonObject *area) {
    QVector<int> found = m_regions->find(name);
    const auto isCity = [&](const QString &label, LatLon at) {
        place->center = at;
        area->insert(QStringLiteral("kind"), QStringLiteral("place"));
        area->insert(QStringLiteral("name"), label);
        mentionStates(found, area);
        return true;
    };
    const auto isFeature = [&](int id) {
        const Places::Feature feature = m_places->feature(id);
        place->feature = id;
        area->insert(QStringLiteral("kind"), feature.kind);
        area->insert(QStringLiteral("name"), feature.name);
        mentionStates(found, area);
        return true;
    };
    // A country or a group can't be a city that shares its name; a state can.
    if (found.isEmpty() || m_regions->region(found.first()).isState()) {
        QVariantMap hit = basemap().findPlace(name, PlaceMatch::Whole);
        if (hit.isEmpty() && found.isEmpty()) {
            for (const PlaceMatch match : {PlaceMatch::Whole, PlaceMatch::Beginning}) {
                if (match == PlaceMatch::Beginning) {
                    hit = basemap().findTown(name);
                    if (hit.isEmpty())
                        hit = basemap().findPlace(name, match);
                }
                if (!hit.isEmpty())
                    break;
                if (const int id = m_places->findFeature(name, match); id >= 0)
                    return isFeature(id);
                if (const std::optional<Places::City> city = m_places->findCity(name, match))
                    return isCity(city->name, {city->lat, city->lon});
            }
            if (hit.isEmpty())
                return false;
        }
        const QString label = hit.value(QStringLiteral("name")).toString();
        const LatLon at{hit.value(QStringLiteral("lat")).toDouble(), hit.value(QStringLiteral("lon")).toDouble()};
        const auto holdsHit = [&](int id) { return m_regions->contains(id, at.lat, at.lon); };
        const bool city = hit.value(QStringLiteral("kind")) == QLatin1String("city");
        if (found.isEmpty() && !city) { // the country or state the map means
            found = m_regions->find(label);
            std::stable_partition(found.begin(), found.end(), holdsHit);
        }
        // San Jose is the city in California, not Costa Rica's province of that name; but
        // Paris is its own département, whose outline is better than a circle. So is that of
        // the island Phuket is on.
        if (found.isEmpty() || (city && std::none_of(found.cbegin(), found.cend(), holdsHit))) {
            const int id = city ? m_places->findFeature(label, PlaceMatch::Whole) : -1;
            if (m_places->feature(id).kind == QLatin1String("island") && m_places->contains(id, at.lat, at.lon))
                return isFeature(id);
            return isCity(label, at);
        }
    }

    place->region = found.takeFirst();
    *area = areaOf(place->region, found);
    return true;
}

namespace {

// Anywhere in an outline, of which contains is the SQL function: bounding boxes for idx_assets_geo, then the outline
// itself. Widens south and north to take the boxes in.
QString outline(const QVector<Regions::Box> &boxes, QLatin1String contains, int id, QVariantList *values, double *south,
                double *north) {
    if (boxes.isEmpty()) {
        // A disputed area whose land the outlines give to a neighbor (Bir Tawil): no photo
        // is in it, just as none has it as its country.
        return QStringLiteral("0");
    }
    double boxSouth = 90.0, boxNorth = -90.0;
    QStringList anyBox;
    QVariantList bounds;
    for (const Regions::Box &box : boxes) {
        boxSouth = std::min(boxSouth, box.south);
        boxNorth = std::max(boxNorth, box.north);
        anyBox << QStringLiteral("(a.latitude BETWEEN ? AND ? AND a.longitude BETWEEN ? AND ?)");
        bounds << box.south << box.north << box.west << box.east;
    }
    *south = std::min(*south, boxSouth);
    *north = std::max(*north, boxNorth);
    *values << boxSouth << boxNorth << bounds << id;
    return QStringLiteral("(a.latitude BETWEEN ? AND ? AND (%1) AND %2(a.latitude, a.longitude, ?))")
        .arg(anyBox.join(QStringLiteral(" OR ")), contains);
}

} // namespace

bool Catalog::townsCalled(const QString &name, QStringList *towns, QString *error) {
    // The few names of towns, from idx_asset_towns_town, then whether a photo one can see is still where it was named.
    const QString wanted = placeKey(name);
    Statement names(m_db->handle(), QStringLiteral("SELECT DISTINCT town FROM asset_towns WHERE town != ''"));
    while (names.next()) {
        const QString town = names.text(0);
        if (placeKey(town) != wanted)
            continue;
        Statement seen(m_db->handle(),
                       QStringLiteral("SELECT 1 FROM asset_towns t CROSS JOIN assets a ON a.rowid = t.asset_row "
                                      "AND a.latitude = t.latitude AND a.longitude = t.longitude WHERE t.town = ? "
                                      "AND a.is_deleted = 0 AND a.is_hidden = 0 AND a.source_id IN (%1) LIMIT 1")
                           .arg(kLibrarySources),
                       {town});
        if (seen.next())
            *towns << town;
        else if (!seen.check(error))
            return false;
    }
    return names.check(error);
}

bool Catalog::resolve(const Filters &f, Scope *scope, QString *error, Among among) {
    const bool ranked = among == Among::Ranked;
    CatalogFilter view;
    view.library = f.library;
    view.favoritesOnly = f.favorite;
    const int bit = f.kind.isEmpty() ? -1 : kindBit(f.kind);
    view.mediaKinds = bit > 0 ? bit : 0;

    QStringList where{QStringLiteral("a.is_deleted = 0 AND a.is_hidden = 0")};
    const auto narrow = [&](const QString &sql, const QVariantList &values) {
        where << sql;
        scope->values << values;
    };

    if (!f.album.isEmpty()) {
        AlbumInfo album;
        if (!findAlbum(f.album, &album, error))
            return false;
        view.albumSourceId = album.sourceId;
        view.albumId = album.albumId;
        if (among != Among::Library && view.albumSourceId != QLatin1String("icloud")) {
            *error = QStringLiteral("Shared Albums can't be searched by content: their photos aren't in the image index");
            return false;
        }
        // CROSS JOIN: read the memberships, then each asset by primary key (see listAlbums).
        scope->from = QStringLiteral("album_assets aa CROSS JOIN assets a "
                                     "ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id");
        narrow(QStringLiteral("aa.source_id = ? AND aa.album_id = ?"), {view.albumSourceId, view.albumId});
    } else {
        scope->from = QStringLiteral("assets a");
        // The unary + keeps SQLite on the date-order index. An index that starts with the source
        // holds all it takes to list the whole library.
        const bool unfiltered = f.kind.isEmpty() && !f.favorite && !f.from.isValid() && !f.to.isValid()
            && f.camera.isEmpty() && f.lens.isEmpty() && f.fileNames.isEmpty() && f.places.isEmpty() && !f.near && !f.noLocation && f.library == Library::Both
            && f.regions.isEmpty() && f.towns.isEmpty() && f.around.isEmpty() && f.notTowns.isEmpty() && f.albums.isEmpty() && f.mediaKinds.isEmpty() && f.cameras.isEmpty()
            && f.windowMs <= 0 && f.excludeId.isEmpty();
        where << QStringLiteral("%1a.source_id IN (%2)")
                     .arg(among == Among::Indexed && unfiltered ? QString() : QStringLiteral("+"), kLibrarySources);
    }
    // CROSS JOIN: each album's memberships by its id, not those of every album.
    constexpr QLatin1String kAnyAlbum("SELECT m.source_id, m.asset_id FROM json_each(?) j CROSS JOIN album_assets m "
                                      "ON m.source_id = 'icloud' AND m.album_id = j.value");
    qsizetype joined = 0;
    if (!ranked && f.album.isEmpty() && !f.albums.isEmpty()) { // as above
        scope->from = QStringLiteral("(SELECT DISTINCT * FROM (%1)) aa CROSS JOIN assets a "
                                     "ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id").arg(kAnyAlbum);
        scope->values.prepend(jsonList(f.albums.first()));
        joined = 1;
    }
    for (const QStringList &ids : f.albums.mid(joined))
        narrow(QStringLiteral("(a.source_id, a.asset_id) IN (%1)").arg(kAnyAlbum), {jsonList(ids)});
    if (ranked) {
        // Each ranked photo by primary key, then its membership.
        scope->from = QStringLiteral("ranked r CROSS JOIN assets a ON a.source_id = r.source_id AND a.asset_id = r.asset_id");
        if (!f.album.isEmpty())
            scope->from += QStringLiteral(" CROSS JOIN album_assets aa ON aa.source_id = a.source_id AND aa.asset_id = a.asset_id");
    }
    const bool byPlace = f.album.isEmpty() && joined == 0 && !ranked; // idx_assets_geo finds the photos

    if (bit == 0)
        where << QStringLiteral("(a.media_kinds & %1) = 0").arg(int(MediaVideo));
    for (const int kind : f.mediaKinds)
        where << QStringLiteral("(a.media_kinds & %1) != 0").arg(kind);
    if (f.from.isValid())
        narrow(QStringLiteral("a.local_day >= ?"), {f.from.year() * 10000 + f.from.month() * 100 + f.from.day()});
    if (f.to.isValid())
        narrow(QStringLiteral("a.local_day > 0 AND a.local_day <= ?"), {f.to.year() * 10000 + f.to.month() * 100 + f.to.day()}); // 0: no date

    if (!f.fileNames.isEmpty()) // nothing indexes the names: read them once, then look for each photo's among those found
        narrow(QStringLiteral("(a.source_id, a.master_id) IN (SELECT f.source_id, f.master_id FROM json_each(?) n CROSS JOIN masters f "
                              "WHERE lower(substr(f.filename, 1, length(n.value))) = lower(n.value) "
                              "AND substr(f.filename, length(n.value) + 1, 1) NOT GLOB '[0-9A-Za-z]')"), {jsonList(f.fileNames)});

    if (f.noLocation)
        where << QStringLiteral("(a.latitude IS NULL OR a.longitude IS NULL)");
    if (f.windowMs > 0 && f.aroundMs != 0)
        narrow(QStringLiteral("a.capture_epoch_ms != 0 AND a.capture_epoch_ms BETWEEN ? AND ?"), 
               {f.aroundMs - f.windowMs, f.aroundMs + f.windowMs});
    if (!f.excludeId.isEmpty())
        narrow(QStringLiteral("a.asset_id != ?"), {f.excludeId});

    // Places named together mean either one, as in the search field (#697, #788): a country or state by its
    // outline, a town by the photos named after it, a park or another feature by its outline, a city by a circle.
    QVector<int> regions = f.regions, features;
    QStringList towns = f.towns;
    struct Circle {
        LatLon center;
        double km;
    };
    QVector<Circle> circles;
    // Near towns alone: their photos in the order of their rows, not of their latitude, which takes a third of the time.
    // With a limit, or SQLite would leave that order out.
    const bool nearOnly = byPlace && !f.around.isEmpty() && f.regions.isEmpty() && f.towns.isEmpty() && f.places.isEmpty() && !f.near;
    if (nearOnly) {
        QVariantList values;
        double from = 90.0, to = -90.0; // for the index: it takes no part of several circles
        for (const MapTown &town : f.around) {
            from = std::min(from, town.lat - degreesOf(kNearbyKm + town.reachKm));
            to = std::max(to, town.lat + degreesOf(kNearbyKm + town.reachKm));
        }
        values << from << to;
        QStringList any;
        for (const MapTown &town : f.around)
            any << circleSql({town.lat, town.lon}, kNearbyKm + town.reachKm, QLatin1String("g."), &values);
        scope->from = QStringLiteral("(SELECT g.rowid AS id FROM assets g INDEXED BY idx_assets_geo WHERE g.is_deleted = 0 AND g.is_hidden = 0 "
                                     "AND g.latitude IS NOT NULL AND g.longitude IS NOT NULL AND g.latitude BETWEEN ? AND ? AND (%1) ORDER BY g.rowid LIMIT -1) n "
                                     "CROSS JOIN assets a ON a.rowid = n.id").arg(any.join(QStringLiteral(" OR ")));
        scope->values = values + scope->values;
    } else {
        for (const MapTown &town : f.around)
            circles << Circle{{town.lat, town.lon}, kNearbyKm + town.reachKm};
    }
    double south = 90.0, north = -90.0; // around all of them, what idx_assets_geo goes by
    // The search field reads a country or state as a place only where the library has a photo, and a town after it.
    const auto hasPhotos = [&](int region) {
        QVariantList values;
        double s = 90.0, n = -90.0;
        const QString in = outline(m_regions->boxes(region), QLatin1String("chitra_in_region"), region, &values, &s, &n);
        Statement photo(m_db->handle(),
                        QStringLiteral("SELECT 1 FROM assets a INDEXED BY idx_assets_geo WHERE a.is_deleted = 0 AND a.is_hidden = 0 "
                                       "AND a.latitude IS NOT NULL AND a.longitude IS NOT NULL AND %1 AND a.source_id IN (%2) LIMIT 1")
                            .arg(in, kLibrarySources),
                        values);
        return photo.next() ? 1 : photo.check(error) ? 0 : -1;
    };
    for (const QString &name : f.places) {
        ResolvedPlace place;
        QJsonObject area;
        bool known = resolvePlace(name, &place, &area);
        QStringList named;
        if (!townsCalled(name, &named, error))
            return false;
        if (!named.isEmpty()) {
            // Any country, group or state of that name with a photo comes first, the first that find() lists, even where
            // resolvePlace() prefers a major city (San Jose); else the town.
            QVector<int> candidates = m_regions->find(name);
            if (place.region >= 0 && !candidates.contains(place.region))
                candidates << place.region;
            int region = -1;
            for (const int id : std::as_const(candidates)) {
                const int has = hasPhotos(id);
                if (has < 0)
                    return false;
                if (has > 0) {
                    region = id;
                    break;
                }
            }
            if (region < 0) {
                towns << named;
                scope->area << QJsonObject{{QStringLiteral("kind"), QStringLiteral("town")}, {QStringLiteral("name"), named.first()}};
                continue;
            }
            if (region != place.region) {
                place = {};
                place.region = region;
                known = true;
                candidates.removeOne(region);
                area = areaOf(region, candidates);
            }
        }
        if (!known) {
            *error = QStringLiteral("no place called \"%1\" in the offline map").arg(name);
            return false;
        }
        if (place.region >= 0) {
            regions << place.region;
        } else if (place.feature >= 0) {
            features << place.feature;
        } else {
            circles << Circle{*place.center, f.radiusKm};
            area.insert(QStringLiteral("radius_km"), f.radiusKm);
        }
        scope->area << area;
    }
    if (f.near) {
        circles << Circle{*f.near, f.radiusKm};
        scope->area << QJsonObject{{QStringLiteral("radius_km"), f.radiusKm}};
    }
    QStringList anyPlace;
    for (const int id : std::as_const(regions))
        anyPlace << outline(m_regions->boxes(id), QLatin1String("chitra_in_region"), id, &scope->values, &south, &north);
    for (const int id : std::as_const(features))
        anyPlace << outline(m_places->boxes(id), QLatin1String("chitra_in_feature"), id, &scope->values, &south, &north);
    // idx_assets_geo narrows the search, but not with towns, which can be anywhere: no band bounds them, so forcing
    // it would walk every photo with a location for each page too. SQLite plans such a query itself.
    const bool located = (south <= north || !circles.isEmpty()) && towns.isEmpty();
    for (const auto &[center, km] : std::as_const(circles)) {
        south = std::min(south, center.lat - degreesOf(km));
        north = std::max(north, center.lat + degreesOf(km));
        anyPlace << circleSql(center, km, QLatin1String("a."), &scope->values);
    }
    // A town has the photos its asset_towns rows name, while they are still where they were named (#744).
    if (!towns.isEmpty()) {
        // Each town's photos, then their rows, instead of every photo in date order. Dates or a whole camera's name
        // come first themselves: they leave few photos, and a large town's would take longer.
        const bool narrowed = f.from.isValid() || f.to.isValid() || f.windowMs > 0 || !f.cameras.isEmpty();
        if (byPlace && anyPlace.isEmpty() && !narrowed) {
            scope->from = QStringLiteral("asset_towns n CROSS JOIN assets a ON a.rowid = n.asset_row "
                                         "AND a.latitude = n.latitude AND a.longitude = n.longitude");
            anyPlace << QStringLiteral("n.town IN (SELECT value FROM json_each(?))");
        } else {
            anyPlace << QStringLiteral("(a.rowid, a.latitude, a.longitude) IN (SELECT asset_row, latitude, longitude "
                                       "FROM asset_towns WHERE town IN (SELECT value FROM json_each(?)))");
        }
        scope->values << jsonList(towns);
    }
    if (!anyPlace.isEmpty()) {
        where << QLatin1Char('(') + anyPlace.join(QStringLiteral(" OR ")) + QLatin1Char(')');
        where << QStringLiteral("a.latitude IS NOT NULL AND a.longitude IS NOT NULL");
        if (towns.isEmpty()) { // which can be anywhere
            where.last() += QStringLiteral(" AND a.latitude BETWEEN ? AND ?");
            scope->values << south << north;
        }
    }
    if (!f.notTowns.isEmpty()) // as a town's photos are found, by the row of each
        narrow(QStringLiteral("NOT EXISTS (SELECT 1 FROM asset_towns o WHERE o.asset_row = a.rowid AND o.latitude = a.latitude "
                                "AND o.longitude = a.longitude AND o.town IN (SELECT value FROM json_each(?)))"), {jsonList(f.notTowns)});
    if (byPlace && located)
        scope->from += QStringLiteral(" INDEXED BY idx_assets_geo");

    if (!f.camera.isEmpty() || !f.lens.isEmpty() || !f.cameras.isEmpty()) {
        // One camera's photos are few: found first, not each photo's details in date order.
        if (!f.cameras.isEmpty() && scope->from == QLatin1String("assets a"))
            scope->from = QStringLiteral("asset_details d CROSS JOIN assets a ON a.source_id = d.source_id AND a.asset_id = d.asset_id");
        else
            scope->from += QStringLiteral(" JOIN asset_details d ON d.source_id = a.source_id AND d.asset_id = a.asset_id");
        scope->detailsJoined = true;
        if (!f.camera.isEmpty())
            narrow(QStringLiteral("instr(lower(d.camera_make || ' ' || d.camera_model), lower(?)) > 0"), {f.camera});
        for (const QString &camera : f.cameras)
            narrow(QStringLiteral("d.camera_make || ' ' || d.camera_model = ?"), {camera});
        if (!f.lens.isEmpty())
            narrow(QStringLiteral("instr(lower(d.lens_model), lower(?)) > 0"), {f.lens});
    }

    scope->where = where.join(QStringLiteral(" AND "))
        + viewFilterSql(view, QLatin1String("a."))
        + librarySql(view.viewLibrary(), QLatin1String("a."));
    return true;
}

QJsonObject Catalog::search(const Filters &filters, const Page &page, QString *error) {
    const ReadTransaction transaction(*m_db);
    Scope scope;
    if (!resolve(filters, &scope, error))
        return {};

    Statement count(m_db->handle(),
                    QStringLiteral("SELECT COUNT(*) FROM %1 WHERE %2").arg(scope.from, scope.where), scope.values);
    const qint64 total = count.next() ? count.integer(0) : 0;
    count.next();
    if (!count.check(error))
        return {};

    const bool byProximity = filters.windowMs > 0 && filters.aroundMs != 0 && !page.oldestFirst;
    const QString orderSql = byProximity
        ? QStringLiteral("ABS(a.capture_epoch_ms - %1) ASC, a.capture_epoch_ms ASC, a.asset_id DESC").arg(filters.aroundMs)
        : QString(page.oldestFirst ? kOldestFirst : kNewestFirst);
    QVariantList values = scope.values;
    values << page.limit << page.offset;
    // Pick the page first (in grid order), then read only those photos' masters.
    // Nothing on this page (which can cost a whole scan to find out): don't look again.
    if (page.offset >= total)
        values[values.size() - 2] = 0;
    Statement rows(m_db->handle(),
                   QStringLiteral("SELECT %1 FROM (SELECT a.rowid AS id FROM %2 WHERE %3 "
                                  "ORDER BY %5 LIMIT ? OFFSET ?) p CROSS JOIN assets a ON a.rowid = p.id%4 "
                                  "ORDER BY %5")
                       .arg(kAssetColumns, scope.from, scope.where, kMastersJoin, orderSql),
                   values);
    QJsonArray assets;
    while (rows.next())
        assets << assetJson(rows, basemap(), *m_regions, page.withGps);
    if (!rows.check(error))
        return {};

    QJsonObject out{
        {QStringLiteral("total"), total},
        {QStringLiteral("limit"), page.limit},
        {QStringLiteral("offset"), page.offset},
        {QStringLiteral("assets"), assets},
    };
    if (!scope.area.isEmpty())
        out.insert(QStringLiteral("area"), scope.area);
    return out;
}

Matches Catalog::match(const Filters &filters, const std::function<bool()> &stopped, QString *error) {
    const ReadTransaction transaction(*m_db);
    return matchByDate(filters, stopped, error);
}

Matches Catalog::matchByDate(const Filters &filters, const std::function<bool()> &stopped, QString *error) {
    Scope scope;
    if (!resolve(filters, &scope, error))
        return {};
    Matches out;
    out.area = scope.area;
    Statement rows(m_db->handle(),
                   QStringLiteral("SELECT a.rowid, a.source_id, a.asset_id FROM %1 WHERE %2 ORDER BY %3")
                       .arg(scope.from, scope.where, kNewestFirst),
                   scope.values);
    while (!stopped() && rows.next())
        out.photos.append({rows.integer(0), rows.text(1), rows.text(2), {}, {}, {}, 0});
    if (!rows.check(error))
        return {};
    out.total = out.photos.size();
    return out;
}

// Whether a search has a part with the photos around its towns: a country or state is large enough, and what has no
// location is near nothing.
static bool isAroundTowns(const Filters &filters) {
    return filters.regions.isEmpty() && !filters.noLocation && !(filters.towns.isEmpty() && filters.around.isEmpty());
}

Found Catalog::find(const Filters &filters, IndexReader *index, const IndexSearch &wanted, int most,
                    const std::function<bool()> &stopped, QString *error) {
    const ReadTransaction transaction(*m_db); // one for both parts: no photo is in each
    const auto matching = [&](const Filters &some) {
        return index ? matchInRead(some, *index, wanted, {most, 0, false}, error) : matchByDate(some, stopped, error);
    };
    Found out;
    Filters own = filters;
    const bool aroundTowns = isAroundTowns(filters);
    if (aroundTowns)
        own.around.clear();
    if (!aroundTowns || !filters.towns.isEmpty()) {
        out.photos = matching(own);
        if (error->isEmpty() && index)
            out.partial = partialInRead(own, *index, wanted, {most, 0, false}, error);
        if (!error->isEmpty())
            return {};
    }
    if (!aroundTowns)
        return out;
    const Filters near = nearbyOf(filters, [&] {
        if (!index || out.photos.total <= out.photos.photos.size())
            return out.photos;
        IndexSearch all = wanted; // the best of a description say nothing of the towns of the others
        all.vector.clear();
        all.description.clear();
        return matchInRead(own, *index, all, {std::numeric_limits<int>::max(), 0, false}, error);
    }, error);
    if (!error->isEmpty())
        return {};
    if (near.around.isEmpty() || stopped()) // no photo of the library is named so, or by a map that has gone
        return out;
    out.nearby = matching(near);
    if (!error->isEmpty() || (wanted.vector.isEmpty() && !orderByTown(near.around, &out.nearby.photos, stopped, error)))
        return {};
    return out;
}

Filters Catalog::nearbyOf(const Filters &filters, const std::function<Matches()> &own, QString *error) {
    Filters near = filters;
    near.towns.clear();
    near.notTowns = filters.towns;
    for (const QString &name : filters.towns) {
        if (!townsOf(name, own, filters.library, &near.around, error))
            break;
    }
    return near;
}

bool Catalog::townsOf(const QString &name, const std::function<Matches()> &own, Library library, QVector<MapTown> *towns, QString *error) {
    const QVector<MapTown> called = basemap().townsNamed(name);
    if (called.size() < 2) {
        *towns << called;
        return true;
    }
    QVector<bool> used(called.size(), false);
    qsizetype unused = called.size();
    const auto isAt = [&](double lat, double lon) {
        if (const qsizetype town = closestOf(called, lat, lon); town >= 0 && !std::exchange(used[town], true))
            --unused;
    };
    const auto add = [&] {
        for (qsizetype i = 0; i < called.size(); ++i) {
            if (used[i])
                *towns << called[i];
        }
        return true;
    };
    // Mostly all photos named so are of one of them.
    Statement anywhere(m_db->handle(), QStringLiteral("SELECT latitude, longitude FROM asset_towns WHERE town = ?"), {name});
    while (called.size() - unused < 2 && anywhere.next())
        isAt(anywhere.real(0), anywhere.real(1));
    if (called.size() - unused < 2)
        return anywhere.check(error) && add();
    used.fill(false);
    unused = called.size();
    const Matches photos = own();
    if (!error->isEmpty())
        return false;
    const QByteArray wanted = name.toUtf8();
    Statement spot(m_db->handle(), QStringLiteral("SELECT latitude, longitude, town FROM asset_towns WHERE asset_row = ?"));
    std::vector<qint64> rows;
    rows.reserve(size_t(photos.photos.size()));
    for (const Matches::Match &photo : photos.photos)
        rows.push_back(photo.rowid);
    std::sort(rows.begin(), rows.end()); // read faster than by date
    for (auto row = rows.cbegin(); row != rows.cend() && unused > 0; ++row) {
        spot.again({*row});
        if (spot.next() && spot.bytes(2) == std::string_view(wanted.constData(), size_t(wanted.size()))) // one of several towns
            isAt(spot.real(0), spot.real(1));
    }
    if (unused == called.size()) {
        Filters all;
        all.library = library;
        all.towns << name;
        Scope scope;
        if (!resolve(all, &scope, error))
            return false;
        Statement spots(m_db->handle(), QStringLiteral("SELECT a.latitude, a.longitude FROM %1 WHERE %2").arg(scope.from, scope.where), scope.values);
        bool more = false;
        while (unused > 0 && (more = spots.next()))
            isAt(spots.real(0), spots.real(1));
        if (!more && !spots.check(error))
            return false;
    }
    return add();
}

bool Catalog::orderByTown(const QVector<MapTown> &around, QVector<Matches::Match> *photos, const std::function<bool()> &stopped, QString *error) {
    // Every town a photo near these can be named after, by its name, and how far it is from the closest of these.
    struct Named {
        QVector<MapTown> towns;
        QVector<int> places; // of each: in `order`
    };
    QHash<QString, Named> byName;
    std::vector<std::pair<double, QString>> order;
    for (const MapTown &center : around) {
        for (const MapTown &town : basemap().townsWithin(center.lat, center.lon, kNearbyKm + center.reachKm + Basemap::kMaxNamedKm)) {
            Named &named = byName[town.name];
            if (named.towns.contains(town))
                continue;
            named.towns << town;
            named.places << int(order.size());
            double km = std::numeric_limits<double>::max();
            for (const MapTown &other : around)
                km = std::min(km, haversineKm(town.lat, town.lon, other.lat, other.lon));
            order.push_back({km, town.name});
        }
    }
    std::vector<int> byDistance(order.size()), rank(order.size());
    std::iota(byDistance.begin(), byDistance.end(), 0);
    std::stable_sort(byDistance.begin(), byDistance.end(), [&](int a, int b) { return order[size_t(a)] < order[size_t(b)]; });
    for (size_t i = 0; i < byDistance.size(); ++i)
        rank[size_t(byDistance[i])] = int(i);

    const int nameless = int(order.size()); // in a state or country only, or not named yet: last
    std::vector<std::pair<int, qsizetype>> places;
    places.reserve(size_t(photos->size()));
    Statement town(m_db->handle(), QStringLiteral("SELECT t.town, t.latitude, t.longitude FROM assets a CROSS JOIN asset_towns t ON t.asset_row = a.rowid "
                                                  "AND t.latitude = a.latitude AND t.longitude = a.longitude WHERE a.rowid = ?"));
    std::vector<std::pair<qint64, qsizetype>> rows; // read in their order, which takes half the time
    rows.reserve(size_t(photos->size()));
    for (qsizetype i = 0; i < photos->size(); ++i)
        rows.push_back({photos->at(i).rowid, i});
    std::sort(rows.begin(), rows.end());
    for (const auto &[row, i] : rows) {
        if (stopped())
            return true;
        town.again({row});
        int place = nameless;
        if (town.next()) {
            const auto named = byName.constFind(town.text(0));
            const qsizetype at = named == byName.cend() ? -1 : named->towns.size() == 1 ? 0 : closestOf(named->towns, town.real(1), town.real(2));
            if (at >= 0)
                place = rank[size_t(named->places[at])];
        } else if (!town.check(error)) {
            return false;
        }
        places.push_back({place, i});
    }
    std::sort(places.begin(), places.end());
    QVector<Matches::Match> sorted;
    sorted.reserve(photos->size());
    for (const auto &[place, at] : places)
        sorted << std::move((*photos)[at]);
    *photos = std::move(sorted);
    return true;
}

// Where the photos of the library are, by squares of a tenth of a degree.
struct Catalog::Occupied {
    struct Square {
        double south, north, west, east; // of the photos in it
        bool library = false; // one of them is known to be of the library, and not of a Shared Album
    };
    std::unordered_map<int, Square> squares;

    static int row(double lat) { return std::clamp(int(std::floor((lat + 90.0) * 10.0)), 0, 1799); }
    static int column(double lon) { return std::clamp(int(std::floor((lon + 180.0) * 10.0)), 0, 3599); }
    static int key(double lat, double lon) { return row(lat) * 3600 + column(lon); }
};

// A town is near photos (isNear) if all of an occupied square is near it, mostly; where only a part may be, the
// photos themselves say. So no more is kept in memory than the squares, and the map is read once.
bool Catalog::nameNearTowns(const Occupied &occupied, Names *names, QString *error) {
    if (occupied.squares.empty() || names->towns.isEmpty()) // none is named yet: each town would seem to be nobody's
        return true;
    // Most towns of the map are far from any photo: these degrees have some near.
    std::vector<bool> close(180 * 360, false);
    const auto degree = [](int row, int column) { return size_t(std::clamp(row, 0, 179) * 360 + ((column % 360) + 360) % 360); };
    constexpr double kMostKm = kNearbyKm + 12.0; // the widest reach
    constexpr double kDegreeKm = 111.0;
    const auto degreesEast = [](double lat, double km) { // that many km are, at most
        const double cosLat = std::cos(std::min(89.0, std::abs(lat) + 0.5) * kPi / 180.0);
        return std::min(180.0, km / (kDegreeKm * cosLat));
    };
    for (const auto &[key, square] : occupied.squares) {
        const double lats = kMostKm / kDegreeKm, lons = degreesEast(std::max(std::abs(square.south), std::abs(square.north)) + lats, kMostKm);
        for (int row = int(std::floor(square.south - lats + 90.0)); row <= int(std::floor(square.north + lats + 90.0)); ++row) {
            for (int column = int(std::floor(square.west - lons + 180.0)); column <= int(std::floor(square.east + lons + 180.0)); ++column)
                close[degree(row, column)] = true;
        }
    }

    struct Candidate {
        MapTown town;
        bool near = false;
        bool named = false; // a photo is named after it
    };
    std::vector<Candidate> candidates;
    QHash<int, QVector<int>> unsure; // the candidates to compare with the photos of a square
    QHash<QByteArray, QString> libraryTowns;
    for (const Names::Town &town : std::as_const(names->towns))
        libraryTowns.insert(town.name.toUtf8(), town.name);
    QHash<QString, QVector<MapTown>> called; // all towns of the map with the name of one of those
    basemap().eachTown([&](QByteArrayView utf8, double lat, double lon, double reachKm) {
        const auto known = libraryTowns.constFind(QByteArray::fromRawData(utf8.data(), utf8.size()));
        if (known != libraryTowns.cend())
            called[*known] << MapTown{*known, lat, lon, reachKm};
        if (!close[degree(int(std::floor(lat + 90.0)), int(std::floor(lon + 180.0)))])
            return;
        const double most = kNearbyKm + reachKm;
        const double lats = most / kDegreeKm, lons = degreesEast(std::abs(lat) + lats, most);
        QVector<int> maybe;
        bool near = false;
        const int west = int(std::floor((lon - lons + 180.0) * 10.0)), columns = std::min(3600, int(std::floor((lon + lons + 180.0) * 10.0)) - west + 1);
        for (int row = Occupied::row(lat - lats); row <= Occupied::row(lat + lats) && !near; ++row) {
            for (int i = 0; i < columns && !near; ++i) {
                const int key = row * 3600 + ((west + i) % 3600 + 3600) % 3600;
                const auto found = occupied.squares.find(key);
                if (found == occupied.squares.end())
                    continue;
                const Occupied::Square *square = &found->second;
                // Beside the town also across the 180th meridian.
                const double turn = square->west - lon > 180.0 ? -360.0 : lon - square->east > 180.0 ? 360.0 : 0.0;
                const double left = square->west + turn, right = square->east + turn;
                constexpr double kMargin = 0.05; // km: the corners and the nearest point of a square aren't exactly those of a plane
                if (haversineKm(lat, lon, std::clamp(lat, square->south, square->north), std::clamp(lon, left, right)) > most + kMargin)
                    continue;
                double farthest = 0;
                for (const double y : {square->south, square->north}) {
                    for (const double x : {left, right})
                        farthest = std::max(farthest, haversineKm(lat, lon, y, x));
                }
                near = square->library && farthest <= most - kMargin;
                maybe << key;
            }
        }
        if (!near && maybe.isEmpty())
            return;
        for (const int key : near ? QVector<int>() : maybe)
            unsure[key] << int(candidates.size());
        candidates.push_back({{QString::fromUtf8(utf8), lat, lon, reachKm}, near});
    });

    const QString visible = QStringLiteral("a.is_deleted = 0 AND a.is_hidden = 0");
    if (!unsure.isEmpty()) {
        Statement spots(m_db->handle(),
                        QStringLiteral("SELECT a.latitude, a.longitude, a.rowid FROM assets a INDEXED BY idx_assets_geo WHERE %1 "
                                       "AND a.latitude IS NOT NULL AND a.longitude IS NOT NULL").arg(visible));
        LibraryRows library(m_db->handle());
        while (spots.next()) {
            const double lat = spots.real(0), lon = spots.real(1);
            const auto here = unsure.find(Occupied::key(lat, lon));
            if (here == unsure.end())
                continue;
            here->removeIf([&](int at) {
                Candidate &one = candidates[size_t(at)];
                if (!one.near && isNear(one.town, lat, lon))
                    one.near = library.contains(spots.integer(2));
                return one.near;
            });
            if (here->isEmpty())
                unsure.erase(here);
        }
        if (!unsure.isEmpty() && !spots.check(error))
            return false;
    }

    // A photo named so is named after the closest town of that name.
    QHash<QString, QVector<int>> sharing; // the candidates with the name of a town of the library
    for (size_t i = 0; i < candidates.size(); ++i) {
        if (candidates[i].near && called.contains(candidates[i].town.name))
            sharing[candidates[i].town.name] << int(i);
    }
    Statement spots(m_db->handle(),
                    QStringLiteral("SELECT latitude, longitude, asset_row FROM asset_towns WHERE town = ?"));
    Statement photo(m_db->handle(), QStringLiteral("SELECT 1 FROM assets a WHERE a.rowid = ? AND a.latitude = ? AND a.longitude = ? AND %1 "
                                                   "AND a.source_id IN (%2)").arg(visible, kLibrarySources));
    for (auto it = sharing.cbegin(); it != sharing.cend(); ++it) {
        const QVector<MapTown> &towns = called[it.key()];
        QVector<int> unnamed = it.value();
        const auto isNamed = [&](const MapTown &town) { return [&](int at) { return candidates[size_t(at)].town == town; }; };
        if (towns.size() == 1)
            unnamed.clear();
        spots.again({it.key()});
        bool more = false;
        while (!unnamed.isEmpty() && (more = spots.next())) {
            const qsizetype town = closestOf(towns, spots.real(0), spots.real(1));
            const auto named = town < 0 ? unnamed.cend() : std::find_if(unnamed.cbegin(), unnamed.cend(), isNamed(towns[town]));
            if (named == unnamed.cend())
                continue;
            photo.again({spots.integer(2), spots.real(0), spots.real(1)});
            if (photo.next()) // one that is still there, and seen
                unnamed.erase(named);
            else if (!photo.check(error))
                return false;
        }
        if (!unnamed.isEmpty() && !more && !spots.check(error))
            return false;
        for (const int at : *it)
            candidates[size_t(at)].named = !unnamed.contains(at);
    }

    // One with the name of another, or of a place or a town of the library, is told from it by where it is.
    QHash<QString, int> sharedNames;
    for (const Names::Place &place : std::as_const(names->places)) {
        for (const QString &name : place.names)
            ++sharedNames[name.toCaseFolded()];
    }
    for (const Names::Town &town : std::as_const(names->towns))
        ++sharedNames[town.name.toCaseFolded()];
    const auto isOne = [](const Candidate &one) { return one.near && !one.named; };
    for (const Candidate &one : candidates) {
        if (isOne(one))
            ++sharedNames[one.town.name.toCaseFolded()];
    }
    for (Candidate &one : candidates) {
        if (!isOne(one))
            continue;
        const QString where = sharedNames.value(one.town.name.toCaseFolded()) > 1 ? whereIs(one.town.name, one.town.lat, one.town.lon) : QString();
        names->near.append({std::move(one.town), where});
    }
    return true;
}

QString Catalog::whereIs(const QString &name, double lat, double lon) {
    const Regions::Location at = m_regions->at(lat, lon);
    const QString state = at.state >= 0 ? m_regions->region(at.state).name : QString();
    return !state.isEmpty() && state.compare(name, Qt::CaseInsensitive) != 0 ? state
        : at.country >= 0 ? m_regions->region(at.country).name : QString();
}

Names Catalog::names(QString *error) {
    Names out;
    const QJsonArray named = people(false, error).value(QStringLiteral("people")).toArray();
    if (!error->isEmpty())
        return {};
    for (const QJsonValue &person : named) {
        if (!person[QStringLiteral("pet")].toBool())
            out.people << person[QStringLiteral("name")].toString();
    }

    const ReadTransaction transaction(*m_db);
    Statement albums(m_db->handle(),
                     QStringLiteral("SELECT album_id, title FROM albums WHERE source_id = 'icloud' AND is_deleted = 0 "
                                    "AND kind != 'folder' ORDER BY title COLLATE NOCASE, album_id"));
    while (albums.next())
        out.albums.append({albums.text(0), albums.text(1)});
    if (!albums.check(error))
        return {};

    // One pass over the photos' details, which looks up only photos of a camera that isn't found yet: SQLite would look
    // up every photo to find the few cameras.
    std::set<std::pair<std::string, std::string>> cameras; // in the order of their bytes
    Statement details(m_db->handle(),
                      QStringLiteral("SELECT camera_make, camera_model, asset_id FROM asset_details "
                                     "WHERE source_id = 'icloud' AND camera_model != ''"));
    Statement seen(m_db->handle(), QStringLiteral("SELECT 1 FROM assets WHERE source_id = 'icloud' AND asset_id = ? "
                                                  "AND is_deleted = 0 AND is_hidden = 0"));
    while (details.next()) {
        std::pair camera{std::string(details.bytes(0)), std::string(details.bytes(1))};
        if (cameras.count(camera) > 0)
            continue;
        seen.again({details.text(2)});
        if (seen.next())
            cameras.insert(std::move(camera));
        else if (!seen.check(error))
            return {};
    }
    if (!details.check(error))
        return {};
    for (const auto &[make, model] : cameras)
        out.cameras.append({toString(make), toString(model)});

    std::set<int> regions;
    Occupied occupied;
    Occupied::Square *square = nullptr;
    int squareKey = -1;
    LibraryRows library(m_db->handle());
    // idx_assets_geo has all of this but the source, looked up only for a photo that would add a place.
    Statement spots(m_db->handle(),
                    QStringLiteral("SELECT latitude, longitude, rowid FROM assets INDEXED BY idx_assets_geo WHERE is_deleted = 0 AND is_hidden = 0 "
                                   "AND latitude IS NOT NULL AND longitude IS NOT NULL"));
    while (spots.next()) {
        const double lat = spots.real(0), lon = spots.real(1);
        if (const int key = Occupied::key(lat, lon); key != std::exchange(squareKey, key) || !square)
            square = &occupied.squares.try_emplace(key, Occupied::Square{lat, lat, lon, lon}).first->second;
        *square = {std::min(square->south, lat), std::max(square->north, lat), std::min(square->west, lon), std::max(square->east, lon),
                   square->library || library.contains(spots.integer(2))};
        const Regions::Location at = m_regions->at(lat, lon);
        const auto isNew = [&](int id) { return id >= 0 && regions.count(id) == 0; };
        if ((!isNew(at.country) && !isNew(at.state)) || !library.contains(spots.integer(2)))
            continue;
        for (const int id : {at.country, at.state}) {
            if (id >= 0)
                regions.insert(id);
        }
    }
    if (!spots.check(error))
        return {};
    // The groups first, whose names are never the one a country or state is shown by: America is all of the Americas
    // before it is the United States.
    for (const int id : m_regions->groups()) {
        const Regions::Region group = m_regions->region(id);
        const QVector<int> members = m_regions->group(id).members;
        if (std::any_of(members.cbegin(), members.cend(), [&](int member) { return regions.count(member) > 0; }))
            out.places.append({id, m_regions->key(id), group.name, QStringList{group.name} + group.searchNames, members});
    }
    QHash<QString, int> sharing;
    for (const int id : regions)
        ++sharing[m_regions->region(id).name];
    for (const int id : regions) {
        const Regions::Region region = m_regions->region(id);
        // Luxembourg's province of that name says nothing its country doesn't.
        if (region.name.isEmpty() || (!region.isCountry() && region.name == m_regions->region(region.country).name))
            continue;
        const bool alone = !region.isState() || sharing[region.name] == 1;
        const QString label = alone ? region.name : region.name + QStringLiteral(", ") + m_regions->region(region.country).name;
        out.places.append({id, m_regions->key(id), label, QStringList{region.name, label} + region.searchNames});
    }
    // The towns of photos one can see, as they were last named (asset_towns, #744): none before the first naming.
    // Each town once, by its first photo that is seen.
    Statement towns(m_db->handle(),
                    QStringLiteral("SELECT d.town FROM (SELECT DISTINCT town FROM asset_towns WHERE town != '') d WHERE EXISTS "
                                   "(SELECT 1 FROM asset_towns t CROSS JOIN assets a ON a.rowid = t.asset_row "
                                   "AND a.latitude = t.latitude AND a.longitude = t.longitude "
                                   "WHERE t.town = d.town AND a.is_deleted = 0 AND a.is_hidden = 0 AND a.source_id IN (%1))")
                        .arg(kLibrarySources));
    // A town with a place's name is told from it, as two places that share a name are: by where it is, its state, or
    // its country where the state has its name too.
    QSet<QString> placeNames;
    for (const Names::Place &place : std::as_const(out.places)) {
        for (const QString &name : place.names)
            placeNames.insert(name.toCaseFolded());
    }
    while (towns.next()) {
        const QString name = towns.text(0);
        QString label = name;
        if (placeNames.contains(name.toCaseFolded())) {
            // Where one of its photos is that the library still has there, as the towns above are found.
            Statement spot(m_db->handle(),
                           QStringLiteral("SELECT t.latitude, t.longitude FROM asset_towns t CROSS JOIN assets a ON a.rowid = t.asset_row "
                                          "AND a.latitude = t.latitude AND a.longitude = t.longitude WHERE t.town = ? "
                                          "AND a.is_deleted = 0 AND a.is_hidden = 0 AND a.source_id IN (%1) LIMIT 1")
                               .arg(kLibrarySources),
                           {name});
            const bool found = spot.next();
            if (!found && !spot.check(error))
                return {};
            if (found) {
                const QString where = whereIs(name, spot.real(0), spot.real(1));
                if (!where.isEmpty())
                    label = name + QStringLiteral(", ") + where;
            }
        }
        out.towns.append({name, label});
    }
    if (!towns.check(error) || !nameNearTowns(occupied, &out, error))
        return {};
    return out;
}

Matches Catalog::match(const Filters &filters, IndexReader &index, const IndexSearch &wanted, int most, QString *error) {
    const ReadTransaction transaction(*m_db);
    return matchInRead(filters, index, wanted, {most, 0, false}, error);
}

// What is left of a page for the photos that come after these, and those at their end.
static Page after(const Matches &matches, Page page) {
    page.offset = int(std::max<qsizetype>(0, page.offset - matches.total));
    page.limit -= int(matches.photos.size());
    return page;
}

static void append(const Matches &more, Matches *to) {
    to->photos += more.photos;
    to->total += more.total;
    to->aboveFloor += more.aboveFloor;
    to->weakPeople = more.weakPeople; // of the people, whatever the words: each part has the same
}

Matches Catalog::matchInRead(const Filters &filters, IndexReader &index, const IndexSearch &wanted, const Page &page, QString *error) {
    const auto indexFailed = [&] {
        *error = index.failure().message;
        return Matches();
    };
    index.watch(m_db->handle());
    const auto unwatch = qScopeGuard([this] { IndexReader::unwatch(m_db->handle()); });
    // The photos the filters allow come first, and only those are ranked: none is missed for ranking
    // low in the library, and none that is hidden or deleted by now takes part.
    const bool byWords = !wanted.words.isEmpty(), byPeople = !wanted.people.isEmpty();
    const bool ranked = !wanted.vector.isEmpty(), bySurest = !ranked && wanted.surestFirst;
    const bool byBestText = !ranked && !bySurest && wanted.bestTextFirst, byDate = !ranked && !bySurest && !byBestText;
    Scope scope;
    if (!resolve(filters, &scope, error, byWords || byPeople ? Among::Ranked : Among::Indexed))
        return {};
    QString sql = QStringLiteral("SELECT a.rowid, a.source_id, a.asset_id, %1, a.capture_epoch_ms FROM %2 WHERE %3")
                      .arg(byWords || byPeople ? QLatin1String("r.place") : QLatin1String("NULL"), scope.from, scope.where);
    QVariantList values = scope.values;
    Matches out;
    out.area = scope.area;
    // What the index found in the photos it holds this to, one after another.
    struct Found {
        qint64 textRow = 0;
        double person = 0;
        double textRank = 0;
    };
    std::vector<Found> inIndex;
    if (byWords || byPeople) {
        QJsonArray list;
        const auto add = [&](const QString &source, const QString &id, const Found &found) {
            list << QJsonArray{source, id, qint64(inIndex.size())};
            inIndex.push_back(found);
        };
        IndexReader::FoundPeople faces;
        if (byPeople) {
            IndexReader::People people;
            if (!readFaces(wanted.people, index, &people, error))
                return {};
            if (!index.findPeople(people, wanted.minPerson, &faces))
                return indexFailed();
            out.weakPeople = faces.weak;
        }
        QVector<IndexReader::TextMatch> texts;
        if (byWords && !index.findText(wanted.words, &texts, wanted.part))
            return indexFailed();
        if (byWords && byPeople)
            faces.photos.index();
        for (const IndexReader::TextMatch &photo : std::as_const(texts)) {
            const QByteArray source = photo.source.toUtf8(), id = photo.id.toUtf8();
            const qsizetype at = byPeople ? faces.photos.find({source.constData(), size_t(source.size())}, {id.constData(), size_t(id.size())}) : -1;
            if (!byPeople || at >= 0)
                add(photo.source, photo.id, {photo.row, at < 0 ? 0 : faces.scores[size_t(at)], photo.rank});
        }
        for (qsizetype at = 0; !byWords && at < faces.photos.size(); ++at)
            add(toString(faces.photos.source(at)), toString(faces.photos.id(at)), {0, faces.scores[size_t(at)], 0});
        sql.prepend(kWithRanked);
        values.prepend(QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact)));
    }
    if (!wanted.withoutId.isEmpty()) {
        sql += QLatin1String(" AND a.asset_id != ?");
        values << wanted.withoutId;
    }
    if (byDate || byBestText)
        sql += QLatin1String(" ORDER BY ") + (page.oldestFirst ? kOldestFirst : kNewestFirst);

    struct Row {
        qint64 rowid;
        Found found;
    };
    std::vector<Row> allowed;
    std::vector<qint64> captureMs; // only for a description: "like this one" is there to find the others of a moment
    PhotoKeys keys;
    Statement rows(m_db->handle(), sql, values);
    while (rows.next()) {
        allowed.push_back({rows.integer(0), inIndex.empty() ? Found() : inIndex[size_t(rows.integer(3))]});
        keys.add(rows.bytes(1), rows.bytes(2));
        if (!wanted.description.isEmpty())
            captureMs.push_back(rows.integer(4));
    }
    if (!rows.check(error))
        return {};

    const auto add = [&](qsizetype at, std::optional<double> score = {}, qint64 textRow = 0) {
        const Row &row = allowed[size_t(at)];
        out.photos.append({row.rowid, toString(keys.source(at)), toString(keys.id(at)), score, {},
                           byPeople ? std::optional(IndexReader::rounded(row.found.person)) : std::nullopt,
                           row.found.textRow != 0 ? row.found.textRow : textRow, wanted.part != IndexReader::TextPart::Exact});
    };
    const qsizetype end = qsizetype(page.offset) + page.limit;
    if (ranked) {
        IndexReader::Ranked best;
        if (!index.rank(wanted.vector, keys, wanted.minScore, end, &best, wanted.description, captureMs))
            return indexFailed();
        out.total = best.total;
        out.aboveFloor = best.aboveFloor;
        for (const IndexReader::Ranked::Photo &photo : best.best.mid(page.offset))
            add(photo.at, photo.score, photo.textRow);
        return out;
    }
    out.total = keys.size();
    std::vector<qsizetype> order;
    if (bySurest || byBestText) {
        order.resize(allowed.size());
        std::iota(order.begin(), order.end(), 0);
        std::partial_sort(order.begin(), order.begin() + std::min(end, out.total), order.end(), [&](qsizetype a, qsizetype b) {
            if (bySurest) {
                const double left = allowed[size_t(a)].found.person, right = allowed[size_t(b)].found.person;
                return left != right ? left > right : std::pair(keys.source(a), keys.id(a)) < std::pair(keys.source(b), keys.id(b));
            }
            const double left = allowed[size_t(a)].found.textRank, right = allowed[size_t(b)].found.textRank;
            return left != right ? left < right : a < b; // bm25() is lower-is-better; ties stay newest first
        });
    }
    for (qsizetype at = page.offset; at < std::min(end, out.total); ++at)
        add(bySurest || byBestText ? order[size_t(at)] : at);
    return out;
}

Matches Catalog::partialInRead(const Filters &filters, IndexReader &index, const IndexSearch &wanted, const Page &page, QString *error) {
    Matches out;
    for (const IndexReader::TextPart part : index.partialParts(wanted.words)) {
        IndexSearch some = wanted;
        some.part = part;
        const Matches found = matchInRead(filters, index, some, after(out, page), error);
        if (!error->isEmpty())
            return {};
        append(found, &out);
    }
    return out;
}

// The part of the ranked list that the confirmed photos are looked for in and put in order: past the first kCheckedPhotos,
// as new ones may have moved a checked one down.
constexpr int kReordered = 2 * kCheckedPhotos;

// photos: the ranked list as it is now, from its start, with at least kReordered if there are as many.
static void putConfirmedFirst(const QHash<QString, Likely> &checked, QVector<Matches::Match> *photos, qint64 *lookedAt, qint64 *confirmed) {
    QList<Likely> likely;
    for (qsizetype i = 0; i < std::min<qsizetype>(kReordered, photos->size()); ++i) {
        Matches::Match &photo = (*photos)[i];
        likely << checked.value(photo.key());
        if (likely.last()) {
            photo.confirmed = isConfirmed(likely.last());
            ++*lookedAt;
        }
    }
    const QList<qsizetype> places = confirmedPlaces(likely);
    *confirmed = places.size();
    *photos = confirmedFirst(*photos, places);
}

QJsonObject Catalog::search(const Filters &filters, const Page &page, IndexReader &index, const IndexSearch &wanted, QString *error,
                            const QHash<QString, Likely> *checked) {
    const ReadTransaction transaction(*m_db);
    // A confirmed photo moves within the first kReordered only, so each place after those holds the same photo as without
    // `checked`. Only a page that starts among them is cut from the new order, and so read from the start.
    const bool reordered = checked && page.offset < kReordered;
    Page read = page;
    if (reordered) {
        read.offset = 0;
        read.limit = int(std::clamp<qint64>(qint64(page.offset) + page.limit, kReordered, std::numeric_limits<int>::max()));
    }
    Matches matches = matchInRead(filters, index, wanted, read, error);
    qint64 lookedAt = 0, confirmed = 0;
    if (reordered) {
        putConfirmedFirst(*checked, &matches.photos, &lookedAt, &confirmed);
        matches.photos = matches.photos.mid(page.offset, page.limit);
    } else if (checked && error->isEmpty()) { // for the totals alone
        Matches first = matchInRead(filters, index, wanted, {kReordered, 0}, error);
        putConfirmedFirst(*checked, &first.photos, &lookedAt, &confirmed);
    }
    const bool foundGood = matches.aboveFloor > 0; // none is below a least score that is higher
    const bool hasPartial = error->isEmpty() && !index.partialParts(wanted.words).isEmpty();
    qsizetype partial = 0;
    if (hasPartial) {
        const Matches more = partialInRead(filters, index, wanted, after(matches, page), error);
        partial = more.total;
        append(more, &matches);
    }
    // Only for this page: with a common word it takes longer than the search. Without words, what is written in the
    // photo is shown when it raised its score (#594).
    const bool byWords = !wanted.words.isEmpty();
    for (Matches::Match &photo : matches.photos) {
        if (!byWords && (wanted.description.isEmpty() || photo.textRow <= 0))
            continue;
        QString text;
        if (!(byWords ? index.textAround(wanted.words, photo.textRow, &text, photo.partial) : index.evidenceAround(wanted.description, photo.textRow, &text))) {
            *error = index.failure().message;
            return {};
        }
        if (byWords || !text.isEmpty())
            photo.ocr = text;
    }
    if (!error->isEmpty())
        return {};
    QJsonObject out = pageOf(matches, page, wanted.vector.isEmpty() && !wanted.surestFirst && !wanted.bestTextFirst, error);
    if (hasPartial)
        out.insert(QStringLiteral("partial_total"), qint64(partial));
    if (checked) {
        out.insert(QStringLiteral("checked_total"), lookedAt);
        out.insert(QStringLiteral("confirmed_total"), confirmed);
    }
    if (!wanted.description.isEmpty())
        out.insert(QStringLiteral("above_floor_total"), qint64(matches.aboveFloor));
    if (!matches.weakPeople.isEmpty() && !matches.photos.isEmpty())
        out.insert(QStringLiteral("person_weak"), QJsonArray::fromStringList(matches.weakPeople));
    if (wanted.description.isEmpty() || page.offset > 0 || !error->isEmpty())
        return out;

    // A photo without a location is in no place, and one saved from a message may carry the day it was
    // saved: say when such photos match, or nobody learns that they exist (#663).
    IndexSearch good = wanted;
    good.minScore = std::max(kMinDescriptionScore, wanted.minScore.value_or(kMinDescriptionScore));
    const auto add = [&](const QString &name, const Filters &others) {
        const Matches found = matchInRead(others, index, good, {1, 0}, error);
        if (!found.photos.isEmpty())
            out.insert(name, QJsonObject{{QStringLiteral("total"), found.total},
                                         {QStringLiteral("best_score"), *found.photos.first().score}});
        return error->isEmpty();
    };
    // Every part of the place goes, as for the window's count of #757.
    const bool placed = !filters.places.isEmpty() || filters.near || !filters.regions.isEmpty() || !filters.towns.isEmpty();
    Filters others = filters;
    others.places.clear();
    others.near.reset();
    others.regions.clear();
    others.towns.clear();
    if (placed) {
        others.noLocation = true;
        if (!add(QStringLiteral("no_location"), others))
            return {};
        others.noLocation = filters.noLocation;
    }
    if ((placed || filters.from.isValid() || filters.to.isValid()) && !foundGood) {
        others.from = others.to = QDate();
        if (!add(QStringLiteral("without_place_and_dates"), others))
            return {};
    }
    return out;
}

QJsonObject Catalog::pageOf(const Matches &matches, const Page &page, bool byDate, QString *error) {
    QJsonArray assets;
    for (const Matches::Match &match : matches.photos) {
        Statement row(m_db->handle(),
                      QStringLiteral("SELECT %1 FROM assets a%2 WHERE a.rowid = ?").arg(kAssetColumns, kMastersJoin),
                      {match.rowid});
        if (!row.next()) {
            row.check(error);
            return {};
        }
        QJsonObject asset = assetJson(row, basemap(), *m_regions, page.withGps);
        if (match.score)
            asset.insert(QStringLiteral("score"), *match.score);
        if (match.ocr)
            asset.insert(QStringLiteral("ocr"), *match.ocr);
        if (match.person)
            asset.insert(QStringLiteral("person"), *match.person);
        if (match.partial)
            asset.insert(QStringLiteral("partial"), true);
        if (match.confirmed)
            asset.insert(QStringLiteral("confirmed"), *match.confirmed);
        assets << asset;
    }

    QJsonObject out{
        {QStringLiteral("order"), byDate ? QStringLiteral("date") : QStringLiteral("content")},
        {QStringLiteral("total"), matches.total},
        {QStringLiteral("limit"), page.limit},
        {QStringLiteral("offset"), page.offset},
        {QStringLiteral("assets"), assets},
    };
    if (!matches.area.isEmpty())
        out.insert(QStringLiteral("area"), matches.area);
    return out;
}

QJsonObject Catalog::stats(StatsBy by, const Filters &filters, QString *error, IndexReader *index,
                           const QVector<QStringList> &people) {
    const ReadTransaction transaction(*m_db);
    const auto indexFailed = [&] {
        *error = index->failure().message;
        return QJsonObject();
    };
    Scope scope;
    if (!resolve(filters, &scope, error, !people.isEmpty() ? Among::Ranked : by == StatsBy::Person ? Among::Indexed : Among::Library))
        return {};
    QString with;
    QStringList weakPeople;
    if (!people.isEmpty()) {
        IndexReader::People faces;
        IndexReader::FoundPeople found;
        if (!readFaces(people, *index, &faces, error))
            return {};
        if (!index->findPeople(faces, {}, &found))
            return indexFailed();
        weakPeople = found.weak;
        QJsonArray list;
        for (qsizetype at = 0; at < found.photos.size(); ++at)
            list << QJsonArray{toString(found.photos.source(at)), toString(found.photos.id(at))};
        with = kWithRanked;
        scope.values.prepend(QString::fromUtf8(QJsonDocument(list).toJson(QJsonDocument::Compact)));
    }

    static constexpr const char *kKeys[] = {
        "COALESCE(d.camera_make, ''), COALESCE(d.camera_model, '')",
        "'', COALESCE(d.lens_model, '')",
        "'', NULLIF(a.local_day / 10000, 0)",
        "'', NULLIF(a.local_day / 100, 0)",
        "'', NULLIF(a.local_day, 0)",
        "'', a.media_kinds",
        "'', chitra_country(a.latitude, a.longitude)",
        "'', chitra_state(a.latitude, a.longitude)",
        "", // place: below
        "", // person, no column: each photo, to be looked up in the index
    };
    QString key = QLatin1String(kKeys[int(by)]);
    if ((by == StatsBy::Camera || by == StatsBy::Lens) && !scope.detailsJoined)
        scope.from += QStringLiteral(" LEFT JOIN asset_details d ON d.source_id = a.source_id AND d.asset_id = a.asset_id");
    if (by == StatsBy::Place) {
        bool townsCurrent = false;
        Statement mapRow(m_db->handle(), QStringLiteral("SELECT digest FROM asset_towns_map LIMIT 1"));
        if (mapRow.next()) {
            const std::string_view stored = mapRow.bytes(0);
            const QByteArray digest = basemap().labelsDigest();
            townsCurrent = !digest.isEmpty() && stored == std::string_view(digest.constData(), size_t(digest.size()));
        }
        if (townsCurrent) {
            key = QStringLiteral("'', COALESCE(NULLIF(t.town, ''), chitra_place(a.latitude, a.longitude))");
            scope.from += QStringLiteral(" LEFT JOIN asset_towns t ON t.asset_row = a.rowid AND t.latitude = a.latitude AND t.longitude = a.longitude");
        } else {
            key = QStringLiteral("'', chitra_place(a.latitude, a.longitude)");
        }
    }

    Statement rows(m_db->handle(),
                   with + (by == StatsBy::Person
                               ? QStringLiteral("SELECT a.source_id, a.asset_id, a.is_favorite != 0 FROM %1 WHERE %2")
                                     .arg(scope.from, scope.where)
                               : QStringLiteral("SELECT %1, COUNT(*), SUM(a.is_favorite != 0) FROM %2 WHERE %3 GROUP BY 1, 2")
                                     .arg(key, scope.from, scope.where)),
                   scope.values);
    struct Group {
        qint64 count = 0;
        qint64 favorites = 0;
    };
    QHash<QString, Group> groups;
    qint64 total = 0;
    const auto add = [&groups](const QString &name, qint64 count, qint64 favorites) {
        groups[name].count += count;
        groups[name].favorites += favorites;
    };
    if (by == StatsBy::Person) {
        // Everyone in one pass over the faces. A photo of two people counts for both.
        PhotoKeys photos;
        std::vector<bool> favorite;
        while (rows.next()) {
            photos.add(rows.bytes(0), rows.bytes(1));
            favorite.push_back(rows.integer(2) != 0);
        }
        if (!rows.check(error))
            return {};
        total = photos.size();
        IndexReader::People everyone;
        if (!readFaces({}, *index, &everyone, error))
            return {};
        std::vector<bool> named(favorite.size());
        // People whose names --person takes for one ("Ana" and "ANA") are one group, under the first one's spelling.
        struct Group {
            QString name;
            qsizetype last = -1; // the photo counted last: one of two of them counts once
        };
        QHash<QString, Group> groups;
        for (const IndexReader::People::Person &person : std::as_const(everyone.all)) {
            if (!groups.contains(person.plainName))
                groups.insert(person.plainName, {person.name});
        }
        IndexReader::PeopleCounts counts;
        if (!index->countPeople(everyone, photos, {}, &counts, [&](qsizetype at, int person) {
                Group &group = groups[everyone.all[person].plainName];
                if (std::exchange(group.last, at) == at)
                    return;
                named[size_t(at)] = true;
                add(group.name, 1, favorite[size_t(at)]);
            }))
            return indexFailed();
        for (size_t at = 0; at < named.size(); ++at) {
            if (!named[at])
                add(QString(), 1, favorite[at]);
        }
    }
    while (by != StatsBy::Person && rows.next()) {
        const qint64 count = rows.integer(2), favorites = rows.integer(3);
        total += count;
        if (by == StatsBy::Kind) {
            // One photo can be of several kinds, so these groups can add up to more than total.
            const int bits = int(rows.integer(1));
            if (!(bits & MediaVideo))
                add(QStringLiteral("photo"), count, favorites);
            for (int i = 0; i < kMediaKindCount; ++i) {
                if (bits & (1 << i))
                    add(QLatin1String(kKindNames[i]), count, favorites);
            }
            continue;
        }
        const QString make = rows.text(0);
        QString name = rows.text(1);
        if (by == StatsBy::Month && !name.isEmpty()) { // YYYYMM
            const int month = int(rows.integer(1));
            name = QString::asprintf("%04d-%02d", month / 100, month % 100);
        } else if (by == StatsBy::Day && !name.isEmpty()) { // YYYYMMDD
            const int day = int(rows.integer(1));
            name = QString::asprintf("%04d-%02d-%02d", day / 10000, day / 100 % 100, day % 100);
        }
        if (!make.isEmpty() && !name.startsWith(make, Qt::CaseInsensitive))
            name = name.isEmpty() ? make : make + QLatin1Char(' ') + name;
        add(name, count, favorites);
    }
    if (!rows.check(error))
        return {};

    QStringList names = groups.keys();
    // Months and days are a timeline: in date order, those without a date last. Others by count.
    const bool byDate = by == StatsBy::Month || by == StatsBy::Day;
    std::sort(names.begin(), names.end(), [&groups, byDate](const QString &l, const QString &r) {
        if (byDate)
            return l.isEmpty() != r.isEmpty() ? r.isEmpty() : l < r;
        return groups[l].count != groups[r].count ? groups[l].count > groups[r].count : l < r;
    });
    QJsonArray out;
    for (const QString &name : std::as_const(names)) {
        out << QJsonObject{
            {QStringLiteral("key"), name.isEmpty() ? QJsonValue() : QJsonValue(name)},
            {QStringLiteral("count"), groups[name].count},
            {QStringLiteral("favorites"), groups[name].favorites},
        };
    }
    QJsonObject result{
        {QStringLiteral("by"), QLatin1String(kStatsByNames[int(by)])}, {QStringLiteral("total"), total}, {QStringLiteral("groups"), out}};
    if (!scope.area.isEmpty())
        result.insert(QStringLiteral("area"), scope.area);
    if (!weakPeople.isEmpty() && total > 0)
        result.insert(QStringLiteral("person_weak"), QJsonArray::fromStringList(weakPeople));
    return result;
}

void Shelf::Group::add(const Group &later) {
    const qint64 all = photos + later.photos;
    if (cover.isEmpty() || later.score >= score)
        *this = later;
    photos = all;
}

Shelf::Group Shelf::photosOf(const QVector<int> &ids) const {
    Group all;
    for (const int id : ids) {
        if (const auto group = regions.constFind(allInState.value(id, id)); group != regions.cend())
            all.add(*group);
    }
    return all;
}

Shelf Catalog::shelf(const Filters &filters, IndexReader *index, const IndexSearch &wanted, ShelfPlaces places,
                     bool byPerson, const std::function<bool()> &stopped, QString *error) {
    const ReadTransaction transaction(*m_db);
    const bool aroundTowns = isAroundTowns(filters) && !filters.towns.isEmpty();
    Filters own = filters; // as find() has them
    if (aroundTowns)
        own.around.clear();
    QString columns = QStringLiteral("a.source_id, a.asset_id, a.local_day, a.capture_epoch_ms, a.latitude, a.longitude, "
                                     "a.is_favorite, a.has_adjustments, a.media_kinds, a.zone_name");
    // The photos named after a town, while still where they were named (#744).
    const bool towns = places == ShelfPlaces::Towns;
    const QString town = QStringLiteral("t.asset_row = a.rowid AND t.latitude = a.latitude AND t.longitude = a.longitude "
                                        "AND t.town != ''");
    if (towns)
        columns += QStringLiteral(", t.town");
    QString sql;
    QVariantList values;
    const bool inIndex = !wanted.people.isEmpty() || !wanted.words.isEmpty();
    IndexSearch found;
    found.people = wanted.people;
    found.words = wanted.words;
    const Page all{std::numeric_limits<int>::max(), 0};
    const auto matching = [&](const Filters &some) {
        return inIndex ? matchInRead(some, *index, found, all, error) : matchByDate(some, stopped, error);
    };
    if (inIndex) {
        // Those the index finds, then each by its row.
        const Matches matches = matching(own);
        if (!error->isEmpty())
            return {};
        QJsonArray rows;
        for (const Matches::Match &photo : matches.photos)
            rows << photo.rowid;
        sql = QStringLiteral("SELECT %1 FROM json_each(?) j CROSS JOIN assets a ON a.rowid = j.value").arg(columns);
        if (towns)
            sql += QStringLiteral(" CROSS JOIN asset_towns t ON ") + town;
        values << QString::fromUtf8(QJsonDocument(rows).toJson(QJsonDocument::Compact));
    } else {
        Scope scope;
        if (!resolve(own, &scope, error))
            return {};
        if (towns && scope.from == QLatin1String("assets a")) {
            // Each town's photo, then its row: SQLite would read the library's located photos by an index, and then
            // each row out of order, five times slower.
            scope.from = QStringLiteral("asset_towns t CROSS JOIN assets a ON ") + town;
        } else if (towns) { // after the few photos of an album, or of a camera
            scope.from += QStringLiteral(" CROSS JOIN asset_towns t ON ") + town;
        }
        sql = QStringLiteral("SELECT %1 FROM %2 WHERE %3").arg(columns, scope.from, scope.where);
        values = scope.values;
    }

    // Each group's count, then its best photo: only once the index was read is it known how a photo looks.
    struct Tally {
        qint64 photos = 0;
        bool isPlace = false;
        int score = 0;
        qsizetype cover = -1;
    };
    struct Photo {
        qint64 ms = 0;
        int localDay = 0;
        int day = 0;               // its groups, in `tallies`
        int places[2] = {-1, -1};
        quint8 flags = FlagNone;
    };
    PhotoKeys photos;
    std::vector<Photo> known; // of each of them
    std::vector<Tally> tallies;
    std::vector<quint8> nearTo; // for ShelfPlaces::Near: the towns of `around` each is near, a bit for each
    static_assert(kMaxNear <= 8);
    const qsizetype nearTowns = places == ShelfPlaces::Near ? std::min<qsizetype>(kMaxNear, filters.around.size()) : 0;
    tallies.resize(size_t(nearTowns), {0, true, 0, -1}); // the first ones
    const auto count = [&](auto &groups, const auto &key, bool isPlace) {
        auto group = groups.find(key);
        if (group == groups.end()) {
            group = groups.insert({key, int(tallies.size())}).first;
            tallies.push_back({0, isPlace, 0, -1});
        }
        ++tallies[size_t(group->second)].photos;
        return group->second;
    };
    std::map<int, int> days;
    std::unordered_map<int, int> regions;
    std::unordered_map<QString, int> named;
    // Looking up where a photo is takes the longest, and many are in the very same spot as another: the last ones seen.
    struct Spot {
        double lat = qQNaN(), lon = qQNaN();
        Regions::Location location;
    };
    std::vector<Spot> spots(places == ShelfPlaces::Regions ? 8192 : 0);
    Statement rows(m_db->handle(), sql, values);
    while (!stopped() && rows.next()) {
        photos.add(rows.bytes(0), rows.bytes(1));
        Photo photo;
        photo.localDay = int(rows.integer(2));
        photo.ms = rows.integer(3);
        photo.flags = coverFlags(int(rows.integer(8)));
        if (rows.integer(6) != 0)
            photo.flags |= FlagFavorite;
        if (rows.integer(7) != 0)
            photo.flags |= FlagEdited;
        if (rows.bytes(9).substr(0, 10) == "SharedSync")
            photo.flags |= FlagShared;
        if (!known.empty() && known.back().localDay == photo.localDay) // mostly, as they come by date
            ++tallies[size_t(photo.day = known.back().day)].photos;
        else
            photo.day = count(days, photo.localDay, false);
        if (places == ShelfPlaces::Regions && !rows.isNull(4) && !rows.isNull(5)) {
            const double lat = rows.real(4), lon = rows.real(5);
            Spot &spot = spots[std::hash<double>()(lat * 181 + lon) * 0x9E3779B97F4A7C15ull >> 51]; // 13 bits: one of 8192
            if (spot.lat != lat || spot.lon != lon)
                spot = {lat, lon, m_regions->at(lat, lon)};
            const Regions::Location location = spot.location;
            if (location.country >= 0)
                photo.places[0] = count(regions, location.country, true);
            if (location.state >= 0)
                photo.places[1] = count(regions, location.state, true);
        } else if (places == ShelfPlaces::Towns) {
            photo.places[0] = count(named, rows.text(10), true);
        } else if (places == ShelfPlaces::Near) {
            nearTo.push_back(0);
            for (qsizetype i = 0; i < nearTowns; ++i) {
                if (rows.isNull(4) || rows.isNull(5) || !isNear(filters.around[i], rows.real(4), rows.real(5)))
                    continue;
                nearTo.back() |= quint8(1 << i);
                ++tallies[size_t(i)].photos;
            }
        }
        known.push_back(photo);
    }
    if (stopped() || !rows.check(error))
        return {};
    // A state with all of its country's photos says no more than the country.
    Shelf out;
    for (auto it = regions.begin(); it != regions.end();) {
        const auto country = regions.find(m_regions->region(it->first).country);
        if (country != regions.end() && country != it && tallies[size_t(country->second)].photos == tallies[size_t(it->second)].photos) {
            out.allInState.insert(it->first, country->first);
            it = regions.erase(it);
        } else
            ++it;
    }

    QHash<QString, qint64> people;
    std::vector<PhotoLook> looks;
    if (byPerson && index) {
        // As stats() counts them: people whose names --person takes for one are one, under the first one's spelling.
        IndexReader::People everyone;
        if (!readFaces({}, *index, &everyone, error))
            return {};
        struct Named {
            QString name;
            qint64 photos = 0;
            qsizetype last = -1; // the photo counted last: one of two of them counts once
            bool known = false;
        };
        std::vector<Named> names;
        std::vector<size_t> nameOf; // of each person: in `names`
        QHash<QString, size_t> places;
        for (const IndexReader::People::Person &person : std::as_const(everyone.all)) {
            if (!places.contains(person.plainName)) {
                places.insert(person.plainName, names.size());
                names.push_back({person.name});
            }
            nameOf.push_back(places.value(person.plainName));
            names[nameOf.back()].known |= person.known;
        }
        // So are the partial matches on screen (#992), and those around the towns (#894): only people are counted in
        // them. They have no `known`.
        if (aroundTowns || !isAroundTowns(filters)) {
            const Matches partial = partialInRead(own, *index, found, all, error);
            if (stopped() || !error->isEmpty())
                return {};
            for (const Matches::Match &photo : partial.photos)
                photos.add(photo.source.toStdString(), photo.id.toStdString());
        }
        if (aroundTowns) {
            const Filters near = nearbyOf(filters, [&] { return matching(own); }, error);
            const Matches nearby = !error->isEmpty() || near.around.isEmpty() ? Matches() : matching(near);
            if (stopped() || !error->isEmpty())
                return {};
            for (const Matches::Match &photo : nearby.photos)
                photos.add(photo.source.toStdString(), photo.id.toStdString());
        }
        IndexReader::PeopleCounts counts;
        if (!index->countPeople(everyone, photos, {}, &counts, [&](qsizetype at, int person) {
                Named &named = names[nameOf[size_t(person)]];
                if (std::exchange(named.last, at) != at)
                    ++named.photos;
            }, &looks)) {
            *error = index->failure().message;
            return {};
        }
        // Everyone it could count is there, also in none of them: one who isn't has no reference picture to go by.
        for (const Named &named : names) {
            if (named.known || named.photos > 0)
                people.insert(named.name, named.photos);
        }
    } else if (index) {
        index->readLooks(photos, &looks);
    }
    looks.resize(known.size());

    // The best photo of each, and of equals the newest as the grid orders them (kNewestFirst).
    const auto newer = [&](qsizetype a, qsizetype b) {
        const Photo &x = known[size_t(a)], &y = known[size_t(b)];
        return std::pair(x.localDay, x.ms) != std::pair(y.localDay, y.ms) ? std::pair(x.localDay, x.ms) > std::pair(y.localDay, y.ms)
                                                                          : photos.id(a) > photos.id(b);
    };
    const auto scoreOf = [&](qsizetype at, bool forPlace) {
        const Photo &photo = known[size_t(at)];
        CoverFacts facts;
        facts.flags = photo.flags;
        facts.dayCount = int(tallies[size_t(photo.day)].photos);
        facts.forPlace = forPlace;
        facts.look = looks[size_t(at)];
        return coverScore(facts);
    };
    const auto better = [&](qsizetype at, int score, const Tally &tally) {
        return tally.cover < 0 || score > tally.score || (score == tally.score && newer(at, tally.cover));
    };
    for (qsizetype at = 0; at < qsizetype(known.size()); ++at) {
        const Photo &photo = known[size_t(at)];
        const int score = scoreOf(at, false), asPlace = scoreOf(at, true);
        const auto consider = [&](int group) {
            if (group < 0)
                return;
            Tally &tally = tallies[size_t(group)];
            const int here = tally.isPlace ? asPlace : score;
            if (better(at, here, tally)) {
                tally.score = here;
                tally.cover = at;
            }
        };
        for (const int group : {photo.day, photo.places[0], photo.places[1]})
            consider(group);
        for (int i = 0; i < int(nearTowns); ++i)
            consider(nearTo[size_t(at)] & (1 << i) ? i : -1);
    }

    // The best photo of a country is in one of its states, so it is that state's cover too, on the tile beside it. The
    // country takes the best of the days that no cover of its states is from, else (or if that is a poor one) its best
    // other photo. It keeps the one it had if that is poor as well (#867).
    struct Others {
        std::vector<qsizetype> states; // their covers
        bool repeats = false;
        Tally otherDay, otherPhoto;
    };
    std::unordered_map<int, Others> countries; // by the country's group
    for (const auto &[region, tally] : regions) {
        const Regions::Region place = m_regions->region(region);
        const auto country = regions.find(place.country);
        if (country == regions.end() || country->first == region || place.name.isEmpty()) // a nameless part has no tile
            continue;
        Others &others = countries[country->second];
        others.states.push_back(tallies[size_t(tally)].cover);
        others.repeats |= others.states.back() == tallies[size_t(country->second)].cover;
    }
    std::vector<Others *> repeating(tallies.size(), nullptr);
    bool anyRepeats = false;
    for (auto &[country, others] : countries) {
        if (others.repeats) {
            repeating[size_t(country)] = &others;
            anyRepeats = true;
        }
    }
    for (qsizetype at = 0; anyRepeats && at < qsizetype(known.size()); ++at) {
        const Photo &photo = known[size_t(at)];
        Others *others = photo.places[0] < 0 ? nullptr : repeating[size_t(photo.places[0])];
        if (!others)
            continue;
        const int score = scoreOf(at, true);
        const auto none = [&](auto &&same) { return std::none_of(others->states.cbegin(), others->states.cend(), same); };
        if (better(at, score, others->otherPhoto) && none([&](qsizetype cover) { return cover == at; })) {
            others->otherPhoto.score = score;
            others->otherPhoto.cover = at;
        }
        if (better(at, score, others->otherDay) && none([&](qsizetype cover) { return known[size_t(cover)].day == photo.day; })) {
            others->otherDay.score = score;
            others->otherDay.cover = at;
        }
    }
    for (const auto &[country, others] : countries) {
        if (!others.repeats)
            continue;
        for (const Tally &other : {others.otherDay, others.otherPhoto}) {
            if (other.cover < 0 || other.score < kPoorCover)
                continue;
            tallies[size_t(country)].score = other.score;
            tallies[size_t(country)].cover = other.cover;
            break;
        }
    }

    const auto group = [&](int of) {
        const Tally &tally = tallies[size_t(of)];
        const PhotoLook &look = looks[size_t(tally.cover)];
        return Shelf::Group{tally.photos, toString(photos.source(tally.cover)) + QLatin1Char('|') + toString(photos.id(tally.cover)),
                            tally.score, look.focusX, look.focusY};
    };
    out.total = qint64(known.size());
    for (const auto &[day, tally] : days) {
        const Shelf::Group &added = out.days.emplace(day, group(tally)).first->second;
        out.best.add(added);
    }
    for (const auto &[region, tally] : regions)
        out.regions.insert(region, group(tally));
    for (const auto &[town, tally] : named)
        out.towns.insert(town, group(tally));
    for (int i = 0; i < int(nearTowns); ++i)
        out.near << (tallies[size_t(i)].photos > 0 ? group(i) : Shelf::Group());
    for (auto it = people.cbegin(); it != people.cend(); ++it) {
        Shelf::Group person;
        person.photos = *it;
        out.people.insert(it.key(), person);
    }
    return out;
}

bool Catalog::findAlbum(const QString &wanted, AlbumInfo *album, QString *error) {
    QVector<AlbumInfo> all;
    if (!listAlbums(&all, error))
        return false;
    QVector<AlbumInfo> matches;
    all.removeIf([](const AlbumInfo &a) { return a.kind == QLatin1String("folder"); });
    std::copy_if(all.cbegin(), all.cend(), std::back_inserter(matches), [&](const AlbumInfo &a) { return a.albumId == wanted; });
    if (matches.isEmpty())
        std::copy_if(all.cbegin(), all.cend(), std::back_inserter(matches),
                     [&](const AlbumInfo &a) { return a.title.compare(wanted, Qt::CaseInsensitive) == 0; });
    if (matches.isEmpty()) {
        *error = QStringLiteral("no album with the title or id \"%1\" (see `chitra albums`)").arg(wanted);
        return false;
    }
    if (matches.size() > 1) {
        QStringList ids;
        for (const AlbumInfo &a : std::as_const(matches))
            ids << a.albumId;
        *error = QStringLiteral("%1 albums are titled \"%2\"; use an id: %3")
                     .arg(matches.size())
                     .arg(wanted, ids.join(QStringLiteral(", ")));
        return false;
    }
    *album = matches.first();
    return true;
}

QJsonArray Catalog::albums(QString *error) {
    const ReadTransaction transaction(*m_db);
    QJsonArray out;
    QVector<AlbumInfo> all;
    if (!listAlbums(&all, error))
        return {};
    for (const AlbumInfo &album : std::as_const(all)) {
        out << QJsonObject{
            {QStringLiteral("id"), album.albumId},
            {QStringLiteral("source"), album.sourceId},
            {QStringLiteral("title"), album.title},
            {QStringLiteral("kind"), album.kind},
            {QStringLiteral("parent"), album.parentId.isEmpty() ? QJsonValue() : QJsonValue(album.parentId)},
            {QStringLiteral("count"), album.itemCount},
        };
    }
    return out;
}

struct Catalog::Person {
    QString name;
    bool pet = false;
    bool merged = false;  // into another, who has their crops
    qint64 crops = 0;
    QStringList cached; // those of the crops that are here
    QStringList others; // who was merged into them
};

bool Catalog::readPeople(QHash<QString, Person> *people, Crops withCrops, QString *error) {
    QHash<QString, QString> targets;
    Statement rows(m_db->handle(),
                   QStringLiteral("SELECT person_id, CASE WHEN full_name <> '' THEN full_name ELSE display_name END, "
                                  "merge_target, detection_type FROM people WHERE source_id = 'icloud'"));
    while (rows.next()) {
        people->insert(rows.text(0), {rows.text(1), rows.integer(3) == 3, false, 0, {}, {}});
        targets.insert(rows.text(0), rows.text(2));
    }
    if (!rows.check(error))
        return false;

    const auto resolved = [&targets](const QString &id) { return CatalogDb::mergedInto(targets, id); };
    for (auto person = people->begin(); person != people->end(); ++person) {
        const QString into = resolved(person.key());
        person->merged = into != person.key();
        if (const auto root = people->find(into); person->merged && root != people->end())
            root->others << person.key();
    }
    if (withCrops == Crops::No)
        return true;
    Statement crops(m_db->handle(), QStringLiteral("SELECT person_id, crop_id, cached FROM face_crops WHERE source_id = 'icloud'"));
    while (crops.next()) {
        const auto person = people->find(resolved(crops.text(0)));
        if (person == people->end())
            continue; // a crop whose person iCloud hasn't sent
        ++person->crops;
        if (crops.integer(2) != 0)
            person->cached << crops.text(1);
    }
    return crops.check(error);
}

bool Catalog::readFaces(const QVector<QStringList> &names, IndexReader &index, IndexReader::People *people, QString *error) {
    QHash<QString, Person> all;
    if (!readPeople(&all, Crops::Yes, error))
        return false;
    QVector<PersonFaces> named;
    for (auto person = all.cbegin(); person != all.cend(); ++person) {
        if (!person->name.isEmpty() && !person->merged)
            named.append({person.key(), person->name, person->pet, person->crops > person->cached.size(), person->cached, person->others});
    }
    std::sort(named.begin(), named.end(), [](const PersonFaces &a, const PersonFaces &b) { return a.id < b.id; });
    if (index.readPeople(named, m_cacheDir, names, people))
        return true;
    *error = index.failure().message;
    return false;
}

bool Catalog::canFind(const QVector<QStringList> &people, IndexReader &index, QString *error) {
    const ReadTransaction transaction(*m_db);
    IndexReader::People found;
    return readFaces(people, index, &found, error);
}

IndexReader::PeopleCounts Catalog::countPhotos(Library library, IndexReader &index, QString *error) {
    const ReadTransaction transaction(*m_db);
    index.watch(m_db->handle());
    const auto unwatch = qScopeGuard([this] { IndexReader::unwatch(m_db->handle()); });
    IndexReader::PeopleCounts counts;
    IndexReader::People people;
    if (!readFaces({}, index, &people, error))
        return counts;

    // What says that a photo is still the one the index looked at: the keys its images are cached under
    // now (CacheManager::lookupKeys, and Photo in the worker), of which only the hashes are kept.
    struct Images {
        qint64 thumb = 0;
        size_t edited = 0, original = 0; // 0: none
        bool isVideo = false, hasOriginal = false;
    };
    const auto composite = [](std::string_view source, std::string_view id) { return std::string(source).append("|").append(id); };
    constexpr std::string_view kOriginal = "original:"; // before an original's key in the index
    const std::hash<std::string_view> hashOf;
    std::vector<Images> images;
    PhotoKeys photos;
    QCryptographicHash hash(QCryptographicHash::Sha256);
    Statement rows(m_db->handle(),
                   QStringLiteral("SELECT a.source_id, a.asset_id, COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), COALESCE(a.edited_checksum, ''), "
                                  "COALESCE(m.original_checksum, ''), COALESCE(m.item_type, 'image') = 'video', "
                                  "a.has_adjustments = 0, (a.media_kinds & %1) != 0 FROM assets a%2 "
                                  "WHERE a.source_id = 'icloud' AND a.is_deleted = 0 AND a.is_hidden = 0%3")
                       .arg(int(MediaVideo)).arg(kMastersJoin, librarySql(library, QLatin1String("a."))));
    while (rows.next()) {
        const std::string own = composite(rows.bytes(0), rows.bytes(1));
        const std::string_view thumb = rows.bytes(2).empty() ? std::string_view(own) : rows.bytes(2);
        Images image;
        hash.reset();
        hash.addData(QByteArrayView(thumb.data(), qsizetype(thumb.size())));
        image.thumb = qFromBigEndian<qint64>(hash.resultView().data());
        if (!rows.bytes(3).empty())
            image.edited = hashOf(rows.bytes(3));
        image.hasOriginal = rows.integer(6) != 0 && rows.integer(5) == 0;
        if (image.hasOriginal && !rows.bytes(4).empty())
            image.original = hashOf(rows.bytes(4));
        image.isVideo = rows.integer(5) != 0 || rows.integer(7) != 0;
        counts.of += !image.isVideo;
        images.push_back(image);
        photos.add(rows.bytes(0), rows.bytes(1));
    }
    if (!rows.check(error))
        return counts;

    const auto isCurrent = [&](qsizetype at, qint64 imageKey, std::string_view largerKey) {
        const Images &image = images[size_t(at)];
        if (image.isVideo || image.thumb != imageKey)
            return false;
        if (largerKey.empty())
            return true;
        const std::string own = composite(photos.source(at), photos.id(at));
        if (largerKey == own || hashOf(largerKey) == image.edited)
            return true;
        if (!image.hasOriginal || largerKey.substr(0, kOriginal.size()) != kOriginal)
            return false;
        largerKey.remove_prefix(kOriginal.size());
        return largerKey == own || hashOf(largerKey) == image.original;
    };
    if (!index.countPeople(people, photos, isCurrent, &counts))
        *error = index.failure().message;
    return counts;
}

QJsonObject Catalog::people(bool unnamed, QString *error) {
    const ReadTransaction transaction(*m_db);
    QHash<QString, Person> all;
    if (!readPeople(&all, Crops::Yes, error))
        return {};

    QStringList ids;
    for (auto it = all.cbegin(); it != all.cend(); ++it) {
        if ((unnamed || !it->name.isEmpty()) && !it->merged)
            ids << it.key();
    }
    std::sort(ids.begin(), ids.end(), [&all](const QString &a, const QString &b) {
        const Person &left = all[a], &right = all[b];
        if (left.name.isEmpty() != right.name.isEmpty())
            return right.name.isEmpty();
        const int order = left.name.compare(right.name, Qt::CaseInsensitive);
        return order != 0 ? order < 0 : a < b;
    });
    QJsonArray list;
    for (const QString &id : std::as_const(ids)) {
        const Person &person = all[id];
        QJsonObject entry{
            {QStringLiteral("id"), id},
            {QStringLiteral("name"), person.name.isEmpty() ? QJsonValue() : QJsonValue(person.name)},
            {QStringLiteral("crops"), person.crops},
            {QStringLiteral("cached_crops"), person.cached.size()},
        };
        if (person.pet)
            entry.insert(QStringLiteral("pet"), true); // never matched by face
        list << entry;
    }
    return {{QStringLiteral("people"), list}};
}

// What cachedPath() asks of a photo: three checksums from that column on.
static LightAsset cacheKeysOf(const QString &source, const QString &id, const Statement &row, int column) {
    LightAsset asset;
    asset.sourceId = source;
    asset.assetId = id;
    asset.editedChecksum = row.text(column);
    asset.thumbChecksum = row.text(column + 1);
    asset.originalChecksum = row.text(column + 2);
    return asset;
}

QString Catalog::cachedPath(const LightAsset &asset, CacheTier tier, QString *error) const {
    // Without an original in iCloud, sync caches the next best version in its place, under
    // the photo's own key. Only an entry under the original's checksum is the original.
    if (tier == CacheTier::Original)
        return CacheManager::findPath(*m_db, m_cacheDir, asset.originalChecksum, tier, error);
    for (const QString &key : CacheManager::lookupKeys(asset, tier)) {
        const QString path = CacheManager::findPath(*m_db, m_cacheDir, key, tier, error);
        if (!path.isEmpty())
            return path;
    }
    return {};
}

CachedFile Catalog::find(const QString &id, const QVector<CacheTier> &tiers, QString *error) {
    const ReadTransaction transaction(*m_db);
    CachedFile file;
    file.id = id;
    Statement row(m_db->handle(),
                  QStringLiteral("SELECT a.source_id, COALESCE(m.filename, ''), a.capture_epoch_ms, a.tz_offset_sec, "
                                 "a.edited_checksum, COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), COALESCE(m.original_checksum, ''), "
                                 "a.media_kinds FROM assets a%1 WHERE %2 LIMIT 1")
                      .arg(kMastersJoin, kVisibleById),
                  {id});
    if (!row.next()) {
        row.check(error);
        return file;
    }
    if (!m_db->mayLeaveApp(row.text(0), id))
        return file;
    file.source = row.text(0);
    file.filename = row.text(1);
    file.captureEpochMs = row.integer(2);
    file.tzOffsetSec = int(row.integer(3));
    const LightAsset asset = cacheKeysOf(file.source, id, row, 4);
    file.hasOriginal = !asset.originalChecksum.isEmpty();
    file.isVideo = (row.integer(7) & MediaVideo) != 0;
    QString cacheError;
    for (const CacheTier tier : tiers) {
        file.path = cachedPath(asset, tier, &cacheError);
        file.tier = tier;
        if (!file.path.isEmpty() || !cacheError.isEmpty())
            break;
    }
    if (!cacheError.isEmpty())
        *error = readError(cacheError);
    return file;
}

QSet<QString> Catalog::visible(const QStringList &keys, Library library, QString *error) {
    const ReadTransaction transaction(*m_db);
    const QString sql = QStringLiteral("SELECT 1 FROM assets a WHERE a.source_id = ? AND a.asset_id = ? AND a.is_deleted = 0 AND a.is_hidden != 1")
        + librarySql(library, QLatin1String("a."));
    QSet<QString> out;
    for (const QString &key : keys) {
        Statement row(m_db->handle(), sql, {key.section(QLatin1Char('|'), 0, 0), key.section(QLatin1Char('|'), 1)});
        if (row.next())
            out.insert(key);
        else if (!row.check(error))
            return {};
    }
    return out;
}

QJsonObject Catalog::info(const QStringList &ids, bool withGps, QString *error) {
    const ReadTransaction transaction(*m_db);
    sqlite3 *db = m_db->handle();

    QJsonArray assets;
    for (const QString &id : ids) {
        Statement row(db,
                      QStringLiteral("SELECT %1, a.added_epoch_ms, a.has_adjustments, a.edited_checksum, "
                                     "COALESCE(NULLIF(a.edited_thumb_checksum, ''), m.thumb_checksum, ''), COALESCE(m.original_checksum, '') "
                                     "FROM assets a%2 WHERE %3 LIMIT 1")
                          .arg(kAssetColumns, kMastersJoin, kVisibleById),
                      {id});
        if (!row.next()) {
            if (!row.check(error))
                return {};
            assets << QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("found"), false}};
            continue;
        }
        QJsonObject out = assetJson(row, basemap(), *m_regions, withGps);
        const QString source = row.text(0);
        const int tz = int(row.integer(3));
        constexpr int c = kAssetColumnCount;
        out.insert(QStringLiteral("found"), true);
        out.insert(QStringLiteral("added"), isoTime(row.integer(c), tz));
        out.insert(QStringLiteral("edited"), row.integer(c + 1) != 0);

        const LightAsset asset = cacheKeysOf(source, id, row, c + 2);
        QJsonObject files;
        QString cacheError;
        const auto addFile = [&](const char *name, CacheTier tier) {
            const QString path = cachedPath(asset, tier, &cacheError);
            files.insert(QLatin1String(name), path.isEmpty() ? QJsonValue() : QJsonValue(path));
        };
        addFile("preview", CacheTier::Preview);
        addFile("thumb", CacheTier::Thumb);
        addFile("medium", CacheTier::Display);
        addFile("original", CacheTier::Original);
        addFile("video", CacheTier::Video);
        if (!cacheError.isEmpty()) {
            *error = readError(cacheError);
            return {};
        }
        out.insert(QStringLiteral("files"), files);

        Statement memberships(db,
                              QStringLiteral("SELECT al.album_id, al.title FROM album_assets aa "
                                             "INDEXED BY idx_album_assets_asset CROSS JOIN albums al ON al.source_id = aa.source_id "
                                             "AND al.album_id = aa.album_id "
                                             "WHERE aa.source_id = ? AND aa.asset_id = ? AND al.is_deleted = 0 "
                                             "AND al.kind != 'folder' ORDER BY al.title COLLATE NOCASE, al.album_id"),
                              {source, id});
        QJsonArray albums;
        while (memberships.next())
            albums << QJsonObject{{QStringLiteral("id"), memberships.text(0)},
                                  {QStringLiteral("title"), memberships.text(1)}};
        if (!memberships.check(error))
            return {};
        out.insert(QStringLiteral("albums"), albums);

        Statement d(db,
                    QStringLiteral("SELECT camera_make, camera_model, lens_model, focal_length, focal_length_35mm, "
                                   "f_number, exposure_time, iso, exposure_bias, altitude, direction, keywords, "
                                   "view_count, play_count, share_count, last_viewed_epoch_ms, "
                                   "last_shared_epoch_ms, burst_flags FROM asset_details WHERE source_id = ? AND asset_id = ?"),
                    {source, id});
        const bool has = d.next();
        if (!has && !d.check(error))
            return {};
        // Zero, empty or NULL means iCloud didn't say (017); the counts really can be zero.
        const auto text = [&](int col) { return has && !d.text(col).isEmpty() ? QJsonValue(d.text(col)) : QJsonValue(); };
        const auto positive = [&](int col) { return has && d.real(col) > 0 ? QJsonValue(d.real(col)) : QJsonValue(); };
        const auto recorded = [&](int col) { return has && !d.isNull(col) ? QJsonValue(d.real(col)) : QJsonValue(); };
        const auto count = [&](int col) { return has ? QJsonValue(d.integer(col)) : QJsonValue(); };
        const auto when = [&](int col) { return has ? isoTime(d.integer(col), tz) : QJsonValue(); };
        out.insert(QStringLiteral("camera_make"), text(0));
        out.insert(QStringLiteral("camera_model"), text(1));
        out.insert(QStringLiteral("lens_model"), text(2));
        out.insert(QStringLiteral("focal_length_mm"), positive(3));
        out.insert(QStringLiteral("focal_length_35mm"), positive(4));
        out.insert(QStringLiteral("f_number"), positive(5));
        out.insert(QStringLiteral("exposure_time_s"), positive(6));
        out.insert(QStringLiteral("iso"), positive(7));
        out.insert(QStringLiteral("exposure_bias_ev"), recorded(8));
        out.insert(QStringLiteral("altitude_m"), recorded(9));
        out.insert(QStringLiteral("direction_deg"), recorded(10));
        out.insert(QStringLiteral("keywords"),
                   has ? QJsonDocument::fromJson(d.text(11).toUtf8()).array() : QJsonArray());
        out.insert(QStringLiteral("view_count"), count(12));
        out.insert(QStringLiteral("play_count"), count(13));
        out.insert(QStringLiteral("share_count"), count(14));
        out.insert(QStringLiteral("last_viewed"), when(15));
        out.insert(QStringLiteral("last_shared"), when(16));
        out.insert(QStringLiteral("burst_flags"), positive(17));
        assets << out;
    }
    return {{QStringLiteral("assets"), assets}};
}

bool Catalog::addInfoPeople(QJsonObject *result, IndexReader &index, QString *error) {
    const auto indexFailed = [&] {
        *error = index.failure().message;
        return false;
    };
    bool has = false, named = false;
    if (!index.hasFaces(&has))
        return indexFailed();
    if (!has)
        return true;
    if (!index.hasStoredNames(&named))
        return indexFailed();
    const ReadTransaction transaction(*m_db);
    QHash<QByteArray, QString> personNames;
    IndexReader::People everyone;
    if (named) {
        QHash<QString, Person> all;
        if (!readPeople(&all, Crops::No, error))
            return false;
        for (auto person = all.cbegin(); person != all.cend(); ++person) {
            if (person->merged || person->pet || person->name.isEmpty())
                continue;
            for (const QString &id : QStringList{person.key()} + person->others)
                personNames.insert(id.toUtf8(), person->name);
        }
    } else if (!readFaces({}, index, &everyone, error)) {
        return false;
    }
    QJsonArray assets = result->value(QStringLiteral("assets")).toArray();
    for (QJsonValueRef value : assets) {
        QJsonObject asset = value.toObject();
        if (!asset.value(QStringLiteral("found")).toBool())
            continue;
        const QString source = asset.value(QStringLiteral("source")).toString();
        const QString id = asset.value(QStringLiteral("id")).toString();
        QVector<IndexReader::PhotoPerson> found;
        const bool ok = named ? index.readNamedPeopleOf(personNames, source, id, &found)
                              : index.readPeopleOf(everyone, source, id, &found);
        if (!ok)
            return indexFailed();
        QJsonArray list;
        for (const IndexReader::PhotoPerson &person : std::as_const(found))
            list << QJsonObject{{QStringLiteral("name"), person.name}, {QStringLiteral("score"), person.score}};
        asset.insert(QStringLiteral("people"), list);
        value = asset;
    }
    result->insert(QStringLiteral("assets"), assets);
    return true;
}

} // namespace chitra::query
