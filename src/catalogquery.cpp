#include "catalogquery.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QTimeZone>
#include <QVariant>

#include <sqlite3.h>

#include <algorithm>
#include <cmath>

#include "basemap.h"
#include "catalogdb.h"

namespace chitra::query {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kEarthRadiusKm = 6371.0;
constexpr double kKmPerDegree = 111.32;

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

double haversineKm(double lat1, double lon1, double lat2, double lon2) {
    constexpr double rad = kPi / 180.0;
    const double a = std::pow(std::sin((lat2 - lat1) * rad / 2), 2)
        + std::cos(lat1 * rad) * std::cos(lat2 * rad) * std::pow(std::sin((lon2 - lon1) * rad / 2), 2);
    return 2 * kEarthRadiusKm * std::asin(std::min(1.0, std::sqrt(a)));
}

void sqlDistanceKm(sqlite3_context *context, int, sqlite3_value **v) {
    sqlite3_result_double(context, haversineKm(sqlite3_value_double(v[0]), sqlite3_value_double(v[1]),
                                               sqlite3_value_double(v[2]), sqlite3_value_double(v[3])));
}

// A prepared statement with its values bound in order to the '?' placeholders.
class Statement {
public:
    Statement(sqlite3 *db, const QString &sql, const QVariantList &values = {}) : m_db(db) {
        const QByteArray utf8 = sql.toUtf8();
        m_rc = sqlite3_prepare_v2(db, utf8.constData(), int(utf8.size()), &m_stmt, nullptr);
        for (int i = 0; m_rc == SQLITE_OK && i < values.size(); ++i) {
            const QVariant &value = values.at(i);
            if (value.typeId() == QMetaType::Double) {
                m_rc = sqlite3_bind_double(m_stmt, i + 1, value.toDouble());
            } else if (value.typeId() == QMetaType::QString) {
                const QByteArray text = value.toString().toUtf8();
                m_rc = sqlite3_bind_text(m_stmt, i + 1, text.constData(), int(text.size()), SQLITE_TRANSIENT);
            } else {
                m_rc = sqlite3_bind_int64(m_stmt, i + 1, value.toLongLong());
            }
        }
    }
    ~Statement() { sqlite3_finalize(m_stmt); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    bool next() {
        if (m_rc != SQLITE_OK && m_rc != SQLITE_ROW)
            return false;
        m_rc = sqlite3_step(m_stmt);
        return m_rc == SQLITE_ROW;
    }
    // After the last next(): false (with a message) if the statement failed.
    bool check(QString *error) const {
        if (m_rc == SQLITE_DONE)
            return true;
        if (error)
            *error = QStringLiteral("could not read the photo library: %1").arg(QString::fromUtf8(sqlite3_errmsg(m_db)));
        return false;
    }

    QString text(int col) const {
        const unsigned char *value = sqlite3_column_text(m_stmt, col);
        return value ? QString::fromUtf8(reinterpret_cast<const char *>(value), sqlite3_column_bytes(m_stmt, col))
                     : QString();
    }
    qint64 integer(int col) const { return sqlite3_column_int64(m_stmt, col); }
    double real(int col) const { return sqlite3_column_double(m_stmt, col); }
    bool isNull(int col) const { return sqlite3_column_type(m_stmt, col) == SQLITE_NULL; }

private:
    sqlite3 *m_db;
    sqlite3_stmt *m_stmt = nullptr;
    int m_rc = SQLITE_ERROR;
};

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

// The columns assetJson() reads. They need `a` (assets) and `m` (masters).
constexpr QLatin1String kAssetColumns(
    "a.source_id, a.asset_id, a.capture_epoch_ms, a.tz_offset_sec, a.is_favorite, a.media_kinds, "
    "COALESCE(m.item_type, 'image'), COALESCE(m.width, 0), COALESCE(m.height, 0), a.duration_ms, "
    "COALESCE(m.filename, ''), a.latitude, a.longitude");
constexpr int kAssetColumnCount = 13;
constexpr QLatin1String kMastersJoin(
    " LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id");

QString isoTime(qint64 epochMs, int tzOffsetSec) {
    return QDateTime::fromMSecsSinceEpoch(epochMs, QTimeZone::fromSecondsAheadOfUtc(tzOffsetSec))
        .toString(Qt::ISODate);
}

QJsonObject assetJson(const Statement &row, Basemap &basemap, bool withGps) {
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
    QJsonObject area; // what place/near resolved to
};

Catalog::Catalog(const QString &dataDir, const QString &cacheDir)
    : m_db(std::make_unique<CatalogDb>(QDir(dataDir).filePath(QStringLiteral("catalog.db")))),
      m_cacheDir(cacheDir) {}

Catalog::~Catalog() = default;

bool Catalog::open(QString *error) {
    if (!m_db->openReadOnly(error))
        return false;
    sqlite3_create_function(m_db->handle(), "chitra_km", 4, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
                            sqlDistanceKm, nullptr, nullptr);
    return true;
}

Basemap &Catalog::basemap() {
    if (!m_basemap)
        m_basemap = std::make_unique<Basemap>();
    return *m_basemap;
}

bool Catalog::resolve(const Filters &f, Scope *scope, QString *error) {
    CatalogFilter view;
    view.library = f.library;
    view.favoritesOnly = f.favorite;
    const int bit = f.kind.isEmpty() ? -1 : kindBit(f.kind);
    view.mediaKinds = bit > 0 ? bit : 0;

    QStringList where{QStringLiteral("a.is_deleted = 0 AND a.is_hidden = 0")};

    if (!f.album.isEmpty()) {
        const QVector<AlbumInfo> all = m_db->listAlbums();
        QVector<AlbumInfo> matches;
        for (const AlbumInfo &album : all) {
            if (album.kind != QLatin1String("folder") && album.albumId == f.album)
                matches << album;
        }
        if (matches.isEmpty()) {
            for (const AlbumInfo &album : all) {
                if (album.kind != QLatin1String("folder")
                    && album.title.compare(f.album, Qt::CaseInsensitive) == 0)
                    matches << album;
            }
        }
        if (matches.isEmpty()) {
            *error = QStringLiteral("no album with the title or id \"%1\" (see `chitra albums`)").arg(f.album);
            return false;
        }
        if (matches.size() > 1) {
            QStringList ids;
            for (const AlbumInfo &album : std::as_const(matches))
                ids << album.albumId;
            *error = QStringLiteral("%1 albums are titled \"%2\"; use an id: %3")
                         .arg(matches.size())
                         .arg(f.album, ids.join(QStringLiteral(", ")));
            return false;
        }
        view.albumSourceId = matches.first().sourceId;
        view.albumId = matches.first().albumId;
        // CROSS JOIN: read the memberships, then each asset by primary key (see listAlbums).
        scope->from = QStringLiteral("album_assets aa CROSS JOIN assets a "
                                     "ON a.source_id = aa.source_id AND a.asset_id = aa.asset_id");
        where << QStringLiteral("aa.source_id = ? AND aa.album_id = ?");
        scope->values << view.albumSourceId << view.albumId;
    } else {
        scope->from = QStringLiteral("assets a");
        // The unary + keeps SQLite on the date-order index.
        where << QStringLiteral("+a.source_id IN (%1)").arg(kLibrarySources);
    }

    if (bit == 0)
        where << QStringLiteral("(a.media_kinds & %1) = 0").arg(int(MediaVideo));
    if (f.from.isValid()) {
        where << QStringLiteral("a.local_day >= ?");
        scope->values << f.from.year() * 10000 + f.from.month() * 100 + f.from.day();
    }
    if (f.to.isValid()) {
        where << QStringLiteral("a.local_day <= ?");
        scope->values << f.to.year() * 10000 + f.to.month() * 100 + f.to.day();
    }

    std::optional<LatLon> center = f.near;
    if (!f.place.isEmpty()) {
        const QVariantList hits = basemap().searchPlaces(f.place, 1);
        if (hits.isEmpty()) {
            *error = QStringLiteral("no place called \"%1\" in the offline map").arg(f.place);
            return false;
        }
        const QVariantMap hit = hits.first().toMap();
        center = LatLon{hit.value(QStringLiteral("lat")).toDouble(), hit.value(QStringLiteral("lon")).toDouble()};
        scope->area.insert(QStringLiteral("place"), hit.value(QStringLiteral("name")).toString());
    }
    if (center) {
        // A bounding box for idx_assets_geo, then the exact distance.
        const double dLat = f.radiusKm / kKmPerDegree;
        const double south = center->lat - dLat, north = center->lat + dLat;
        where << QStringLiteral("a.latitude IS NOT NULL AND a.longitude IS NOT NULL "
                                "AND a.latitude BETWEEN ? AND ?");
        scope->values << south << north;
        // A box that reaches a pole, or half way round, takes every longitude.
        const double cosLat = std::cos(std::min(90.0, std::max(std::abs(south), std::abs(north)))
                                       * kPi / 180.0);
        const double dLon = cosLat > 0.01 ? dLat / cosLat : 360.0;
        if (dLon < 180.0) {
            double west = center->lon - dLon, east = center->lon + dLon;
            const bool wraps = west < -180.0 || east > 180.0;
            if (west < -180.0)
                west += 360.0;
            if (east > 180.0)
                east -= 360.0;
            where << QStringLiteral("(a.longitude >= ? %1 a.longitude <= ?)")
                         .arg(wraps ? QLatin1String("OR") : QLatin1String("AND"));
            scope->values << west << east;
        }
        where << QStringLiteral("chitra_km(a.latitude, a.longitude, ?, ?) <= ?");
        scope->values << center->lat << center->lon << f.radiusKm;
        scope->area.insert(QStringLiteral("radius_km"), f.radiusKm);
        if (f.album.isEmpty())
            scope->from += QStringLiteral(" INDEXED BY idx_assets_geo");
    }

    if (!f.camera.isEmpty() || !f.lens.isEmpty()) {
        scope->from += QStringLiteral(" JOIN asset_details d ON d.source_id = a.source_id AND d.asset_id = a.asset_id");
        scope->detailsJoined = true;
        if (!f.camera.isEmpty()) {
            where << QStringLiteral("instr(lower(d.camera_make || ' ' || d.camera_model), lower(?)) > 0");
            scope->values << f.camera;
        }
        if (!f.lens.isEmpty()) {
            where << QStringLiteral("instr(lower(d.lens_model), lower(?)) > 0");
            scope->values << f.lens;
        }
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

    QVariantList values = scope.values;
    values << page.limit << page.offset;
    // Pick the page first (in grid order), then read only those photos' masters.
    // Nothing on this page (which can cost a whole scan to find out): don't look again.
    if (page.offset >= total)
        values[values.size() - 2] = 0;
    Statement rows(m_db->handle(),
                   QStringLiteral("SELECT %1 FROM (SELECT a.rowid AS id FROM %2 WHERE %3 "
                                  "ORDER BY a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC "
                                  "LIMIT ? OFFSET ?) p CROSS JOIN assets a ON a.rowid = p.id%4 "
                                  "ORDER BY a.local_day DESC, a.capture_epoch_ms DESC, a.asset_id DESC")
                       .arg(kAssetColumns, scope.from, scope.where, kMastersJoin),
                   values);
    QJsonArray assets;
    while (rows.next())
        assets << assetJson(rows, basemap(), page.withGps);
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

QJsonObject Catalog::stats(StatsBy by, const Filters &filters, QString *error) {
    const ReadTransaction transaction(*m_db);
    Scope scope;
    if (!resolve(filters, &scope, error))
        return {};

    QString key, byName;
    switch (by) {
    case StatsBy::Camera:
        byName = QStringLiteral("camera");
        key = QStringLiteral("COALESCE(d.camera_make, ''), COALESCE(d.camera_model, '')");
        break;
    case StatsBy::Lens:
        byName = QStringLiteral("lens");
        key = QStringLiteral("'', COALESCE(d.lens_model, '')");
        break;
    case StatsBy::Year:
        byName = QStringLiteral("year");
        key = QStringLiteral("'', a.local_day / 10000");
        break;
    case StatsBy::Kind:
        byName = QStringLiteral("kind");
        key = QStringLiteral("'', a.media_kinds");
        break;
    }
    if ((by == StatsBy::Camera || by == StatsBy::Lens) && !scope.detailsJoined)
        scope.from += QStringLiteral(" LEFT JOIN asset_details d ON d.source_id = a.source_id AND d.asset_id = a.asset_id");

    Statement rows(m_db->handle(),
                   QStringLiteral("SELECT %1, COUNT(*), SUM(a.is_favorite != 0) FROM %2 WHERE %3 GROUP BY 1, 2")
                       .arg(key, scope.from, scope.where),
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
    while (rows.next()) {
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
        if (!make.isEmpty() && !name.startsWith(make, Qt::CaseInsensitive))
            name = name.isEmpty() ? make : make + QLatin1Char(' ') + name;
        add(name, count, favorites);
    }
    if (!rows.check(error))
        return {};

    QStringList names = groups.keys();
    std::sort(names.begin(), names.end(), [&groups](const QString &l, const QString &r) {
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
    return {{QStringLiteral("by"), byName}, {QStringLiteral("total"), total}, {QStringLiteral("groups"), out}};
}

QJsonArray Catalog::albums(QString *error) {
    Q_UNUSED(error)
    const ReadTransaction transaction(*m_db);
    QJsonArray out;
    const QVector<AlbumInfo> all = m_db->listAlbums();
    for (const AlbumInfo &album : all) {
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

QJsonObject Catalog::info(const QStringList &ids, bool withGps, QString *error) {
    const ReadTransaction transaction(*m_db);
    sqlite3 *db = m_db->handle();

    // A file of the cache, only if it is there and inside the cache folder.
    const QString root = QDir(m_cacheDir).absolutePath() + QLatin1Char('/');
    const auto cached = [&](const QStringList &keys, CacheTier tier) {
        for (const QString &key : keys) {
            const QString rel = key.isEmpty() ? QString() : m_db->lookupCacheRelPath(key, tier);
            if (rel.isEmpty() || QDir::isAbsolutePath(rel))
                continue;
            const QString path = QDir::cleanPath(root + rel);
            if (path.startsWith(root) && QFileInfo(path).isFile())
                return path;
        }
        return QString();
    };

    QJsonArray assets;
    for (const QString &id : ids) {
        // Every source that has photos a search can return: the library and Shared Albums.
        // Listing them lets the (source_id, asset_id) primary key find the row.
        Statement row(db,
                      QStringLiteral("SELECT %1, a.added_epoch_ms, a.has_adjustments, a.edited_checksum, "
                                     "COALESCE(m.thumb_checksum, ''), COALESCE(m.original_checksum, '') "
                                     "FROM assets a%2 "
                                     "WHERE a.source_id IN (SELECT source_id FROM sources "
                                     "WHERE kind IN ('icloud', 'icloud_shared')) AND a.asset_id = ? "
                                     "AND a.is_deleted = 0 AND a.is_hidden = 0 LIMIT 1")
                          .arg(kAssetColumns, kMastersJoin),
                      {id});
        if (!row.next()) {
            if (!row.check(error))
                return {};
            assets << QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("found"), false}};
            continue;
        }
        QJsonObject out = assetJson(row, basemap(), withGps);
        const QString source = row.text(0);
        const int tz = int(row.integer(3));
        constexpr int c = kAssetColumnCount;
        out.insert(QStringLiteral("found"), true);
        out.insert(QStringLiteral("added"), row.integer(c) > 0 ? QJsonValue(isoTime(row.integer(c), tz)) : QJsonValue());
        out.insert(QStringLiteral("edited"), row.integer(c + 1) != 0);

        const QString composite = source + QLatin1Char('|') + id;
        const QString edited = row.text(c + 2);
        QJsonObject files;
        const auto addFile = [&files](const char *name, const QString &path) {
            files.insert(QLatin1String(name), path.isEmpty() ? QJsonValue() : QJsonValue(path));
        };
        addFile("thumb", cached({row.text(c + 3), composite}, CacheTier::Thumb));
        addFile("medium", cached({edited, composite}, CacheTier::Display));
        addFile("original", cached({row.text(c + 4), composite}, CacheTier::Original));
        addFile("video", cached({composite}, CacheTier::Video));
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
                                   "last_shared_epoch_ms FROM asset_details WHERE source_id = ? AND asset_id = ?"),
                    {source, id});
        const bool has = d.next();
        if (!has && !d.check(error))
            return {};
        // Zero, empty or NULL means iCloud didn't say (017); the counts really can be zero.
        const auto text = [&](int col) { return has && !d.text(col).isEmpty() ? QJsonValue(d.text(col)) : QJsonValue(); };
        const auto positive = [&](int col) { return has && d.real(col) > 0 ? QJsonValue(d.real(col)) : QJsonValue(); };
        const auto recorded = [&](int col) { return has && !d.isNull(col) ? QJsonValue(d.real(col)) : QJsonValue(); };
        const auto count = [&](int col) { return has ? QJsonValue(d.integer(col)) : QJsonValue(); };
        const auto when = [&](int col) {
            return has && d.integer(col) > 0 ? QJsonValue(isoTime(d.integer(col), tz)) : QJsonValue();
        };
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
        assets << out;
    }
    return {{QStringLiteral("assets"), assets}};
}

} // namespace chitra::query
