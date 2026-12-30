#include "inforeader.h"

#include <QDir>
#include <QElapsedTimer>
#include <QHash>
#include <QSet>
#include <QUrl>

#include <sqlite3.h>

#include <algorithm>
#include <cmath>

#include "cachemanager.h"
#include "catalogdb.h"
#include "indexreader.h"
#include "peoplecontroller.h"
#include "photokeys.h"

namespace chitra {

namespace {

constexpr int kStopEvery = 1000; // steps of SQLite's
// An index that is locked, as it is for a moment while a build starts, doesn't keep the rest of the panel waiting.
constexpr int kIndexWaitMs = 250;

// The files' keys of a photo's thumbnail (CacheManager::lookupKeys): "" for its own key.
#define CHITRA_THUMB_KEY(a, m) "COALESCE(NULLIF(" a ".edited_thumb_checksum, ''), " m ".thumb_checksum, '')"

class Statement {
public:
    Statement(sqlite3 *db, const QByteArray &sql) { m_ok = sqlite3_prepare_v2(db, sql.constData(), int(sql.size()), &m_stmt, nullptr) == SQLITE_OK; }
    ~Statement() { sqlite3_finalize(m_stmt); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    Statement &bind(const QString &text) {
        const QByteArray utf8 = text.toUtf8();
        sqlite3_bind_text(m_stmt, ++m_bound, utf8.constData(), int(utf8.size()), SQLITE_TRANSIENT);
        return *this;
    }
    Statement &bind(const std::string &text) { // which outlives the statement
        sqlite3_bind_text(m_stmt, ++m_bound, text.data(), int(text.size()), SQLITE_STATIC);
        return *this;
    }
    Statement &bind(qint64 value) {
        sqlite3_bind_int64(m_stmt, ++m_bound, value);
        return *this;
    }
    bool next() {
        const int rc = m_ok ? sqlite3_step(m_stmt) : SQLITE_ERROR;
        m_done = rc == SQLITE_DONE;
        return rc == SQLITE_ROW;
    }
    bool done() const { return m_done; } // to the end, not stopped or failed
    QByteArray bytes(int col) const {    // until the next next()
        const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(m_stmt, col));
        return QByteArray::fromRawData(text ? text : "", sqlite3_column_bytes(m_stmt, col));
    }
    QString text(int col) const { return QString::fromUtf8(bytes(col)); }
    int integer(int col) const { return sqlite3_column_int(m_stmt, col); }
    double real(int col) const { return sqlite3_column_double(m_stmt, col); }
    bool isNull(int col) const { return sqlite3_column_type(m_stmt, col) == SQLITE_NULL; }

private:
    sqlite3_stmt *m_stmt = nullptr;
    int m_bound = 0;
    bool m_ok = false, m_done = false;
};

// Whether what the index says of a photo is about the picture it has now, as Catalog::countPhotos() tells.
bool isCurrent(const IndexReader::PhotoFaces &looked, const QString &own, const QString &thumb, const QString &edited, const QString &original,
               bool hasOriginal) {
    if (looked.imageKey != IndexReader::imageKeyOf((thumb.isEmpty() ? own : thumb).toUtf8()))
        return false;
    const QString &larger = looked.largerKey;
    if (larger.isEmpty() || larger == own || larger == edited)
        return true;
    const QLatin1String prefix("original:");
    return hasOriginal && larger.startsWith(prefix) && (larger.mid(prefix.size()) == own || larger.mid(prefix.size()) == original);
}

QVector<InfoReader::Count> mostCommon(QVector<InfoReader::Count> all) {
    std::sort(all.begin(), all.end(), [](const InfoReader::Count &a, const InfoReader::Count &b) {
        if (a.photos != b.photos)
            return a.photos > b.photos;
        const int order = a.name.compare(b.name, Qt::CaseInsensitive);
        return order != 0 ? order < 0 : a.id < b.id;
    });
    return all;
}

} // namespace

InfoReader::InfoReader(const QString &dataDir, const QString &cacheDir) : m_dataDir(dataDir), m_cacheDir(cacheDir) {}

InfoReader::~InfoReader() = default;

bool InfoReader::open() {
    if (m_db)
        return true;
    if (m_dataDir.isEmpty())
        return false;
    auto db = std::make_unique<CatalogDb>(QDir(m_dataDir).filePath(QStringLiteral("catalog.db")));
    if (!db->openReadOnly())
        return false;
    sqlite3_progress_handler(db->handle(), kStopEvery, [](void *self) {
        const auto &stop = static_cast<InfoReader *>(self)->m_stop;
        return int(stop && stop());
    }, this);
    m_db = std::move(db);
    return true;
}

void InfoReader::setStop(std::function<bool()> stop) {
    m_stop = std::move(stop);
}

const QVector<NamedPerson> &InfoReader::people() {
    if (!m_people) {
        m_people.emplace();
        QHash<QString, QString> merged;
        m_people->all = m_db->loadNamedPeople(&merged);
        m_people->cutShort = m_stop && m_stop();
        QHash<QString, int> places;
        for (int i = 0; i < m_people->all.size(); ++i) {
            if (!m_people->all[i].pet)
                places.insert(m_people->all[i].id, i);
        }
        m_people->places = places;
        for (auto it = merged.cbegin(); it != merged.cend(); ++it) {
            if (const auto into = places.constFind(*it); into != places.cend())
                m_people->places.insert(it.key(), *into);
        }
    }
    return m_people->all;
}

void InfoReader::forgetPeopleCutShort() {
    if (m_people && m_people->cutShort)
        m_people.reset();
}

int InfoReader::personAt(const QString &id) {
    people();
    return m_people->places.value(id, -1);
}

QString InfoReader::cachedFile(const QString &key, CacheTier tier) const {
    return CacheManager::findPath(*m_db, m_cacheDir, key, tier);
}

QString InfoReader::coverUrl(const QString &sourceId, const QString &assetId, const QString &checksum) const {
    if (assetId.isEmpty())
        return {};
    const QString own = sourceId + QLatin1Char('|') + assetId;
    // Not asked for when it isn't here: that would download it.
    for (const auto &[tier, name] : {std::pair(CacheTier::Thumb, "thumb"), std::pair(CacheTier::Preview, "preview")}) {
        const bool here = !cachedFile(checksum.isEmpty() ? own : checksum, tier).isEmpty()
            || (tier == CacheTier::Thumb && !checksum.isEmpty() && !cachedFile(own, tier).isEmpty());
        if (here) // with the checksum, as in the grid: an edited cover is another picture
            return QStringLiteral("image://chitra/%1/%2?r=%3").arg(QLatin1String(name), QString::fromLatin1(QUrl::toPercentEncoding(own)),
                                                                   checksum.isEmpty() ? QStringLiteral("0") : QString::fromLatin1(QUrl::toPercentEncoding(checksum)));
    }
    return {};
}

InfoReader::Photo InfoReader::photo(const LightAsset &asset, Library library, bool full) {
    Photo out;
    if (!open())
        return out;
    forgetPeopleCutShort();
    const QString own = asset.compositeKey();
    QString thumb = asset.thumbChecksum, edited = asset.editedChecksum, original;
    bool hasOriginal = false;
    int day = 0;
    {
        Statement row(m_db->handle(), QByteArrayLiteral(
            "SELECT a.latitude, a.longitude, a.edited_checksum, " CHITRA_THUMB_KEY("a", "m") ", COALESCE(m.original_checksum, ''), "
            "a.has_adjustments = 0 AND COALESCE(m.item_type, 'image') != 'video', a.local_day, d.direction, COALESCE(n.town, '') FROM assets a "
            "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
            "LEFT JOIN asset_details d ON d.source_id = a.source_id AND d.asset_id = a.asset_id "
            // The town of where the photo was when it was named: not one that moved since.
            "LEFT JOIN asset_towns n ON n.asset_row = a.rowid AND n.latitude = a.latitude AND n.longitude = a.longitude "
            "WHERE a.source_id = ? AND a.asset_id = ?"));
        if (row.bind(asset.sourceId).bind(asset.assetId).next()) {
            if (!row.isNull(0) && !row.isNull(1) && !(row.real(0) == 0 && row.real(1) == 0)) {
                out.latitude = row.real(0);
                out.longitude = row.real(1);
                if (!row.isNull(7) && std::isfinite(row.real(7)))
                    out.direction = std::fmod(std::fmod(row.real(7), 360) + 360, 360);
                out.town = row.text(8);
            }
            edited = row.text(2);
            thumb = row.text(3);
            original = row.text(4);
            hasOriginal = row.integer(5) != 0;
            day = row.integer(6);
        }
    }
    if (!full)
        return out;
    out.addedBy = m_db->loadContributors(asset.sourceId, asset.assetId);

    struct Cover {
        QString asset, checksum;
    };
    QVector<Cover> covers;
    {
        Statement rows(m_db->handle(), QByteArrayLiteral(
            "SELECT al.album_id, al.title, al.item_count, a.asset_id, " CHITRA_THUMB_KEY("a", "m") " FROM album_assets aa "
            "INDEXED BY idx_album_assets_asset CROSS JOIN albums al ON al.source_id = aa.source_id AND al.album_id = aa.album_id "
            "LEFT JOIN assets a ON a.source_id = al.source_id AND a.asset_id = al.cover_asset_id AND a.is_deleted = 0 AND a.is_hidden = 0 "
            "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
            "WHERE aa.source_id = ? AND aa.asset_id = ? AND al.is_deleted = 0 AND al.kind != 'folder' AND al.title != '' "
            "ORDER BY al.title COLLATE NOCASE, al.album_id"));
        rows.bind(asset.sourceId).bind(asset.assetId);
        while (rows.next()) {
            out.albums.append({asset.sourceId, rows.text(0), rows.text(1), {}, rows.integer(2)});
            covers.append({rows.text(3), rows.text(4)});
        }
    }
    for (int i = 0; i < covers.size(); ++i)
        out.albums[i].cover = coverUrl(asset.sourceId, covers[i].asset, covers[i].checksum);

    // What a search for the town and the day finds: Shared Albums have no part in it.
    if (!out.town.isEmpty() && day > 0 && asset.sourceId == QLatin1String("icloud")) {
        Statement count(m_db->handle(), (QStringLiteral(
            "SELECT COUNT(*) FROM assets a INDEXED BY idx_assets_active_localday CROSS JOIN asset_towns n ON n.asset_row = a.rowid "
            "AND n.latitude = a.latitude AND n.longitude = a.longitude WHERE a.is_deleted = 0 AND a.is_hidden = 0 AND a.local_day = ? "
            "AND a.source_id = 'icloud' AND n.town = ?") + librarySql(m_db->effectiveLibrary(library), QLatin1String("a."))).toUtf8());
        if (count.bind(qint64(day)).bind(out.town).next())
            out.thatDay = count.integer(0);
    } else {
        out.town.clear();
    }

    if (!asset.isVideo()) { // video posters carry no camera tags
        const QString path = cachedFile(thumb.isEmpty() ? own : thumb, CacheTier::Thumb);
        out.hadThumbnail = !path.isEmpty();
        out.exif = ExifReader::readFile(path);
        if (!out.exif.hasCamera())
            out.exif = ExifReader::readFile(cachedFile(edited.isEmpty() ? own : edited, CacheTier::Display));
    }

    IndexReader index(m_dataDir);
    QElapsedTimer waited;
    waited.start();
    index.setStop([this, &waited] { return (m_stop && m_stop()) || waited.hasExpired(kIndexWaitMs); });
    const auto failed = [&] {
        const QString &code = index.failure().code;
        if (code != QLatin1String("index_missing") && code != QLatin1String("index_mismatch"))
            out.problem = index.failure().message;
    };
    // The text and faces are of use whichever model made the vectors.
    bool named = false, hasText = false;
    if (!index.open(false, false) || !index.hasText(&hasText) || !index.hasStoredNames(&named)) {
        failed();
        return out;
    }
    if (hasText) {
        IndexReader::PhotoText text;
        if (index.readText(asset.sourceId, asset.assetId, &text))
            out.text = text.text.trimmed();
        else
            failed();
    }
    if (named && !asset.isVideo()) {
        IndexReader::PhotoFaces looked;
        if (!index.readNamedFaces(asset.sourceId, asset.assetId, &looked)) {
            failed();
            return out;
        }
        // The surest face of each, also of those merged into them.
        QHash<int, IndexReader::NamedFace> best;
        for (const IndexReader::NamedFace &face : std::as_const(looked.faces)) {
            const int person = personAt(face.person);
            if (person >= 0 && (!best.contains(person) || face.score > best[person].score))
                best.insert(person, face);
        }
        QVector<int> order = best.keys();
        std::sort(order.begin(), order.end(), [&](int a, int b) { // people() are by name
            const double left = best[a].box.center().x(), right = best[b].box.center().x();
            return left != right ? left < right : a < b;
        });
        const bool current = isCurrent(looked, own, thumb, edited, original, hasOriginal);
        out.boxAspect = looked.aspect;
        for (const int at : std::as_const(order)) {
            const NamedPerson &person = m_people->all[at];
            out.people.append({person.id, person.name, FaceImageProvider::urlFor(person), current ? best[at].box : QRectF()});
        }
    }
    return out;
}

std::optional<InfoReader::Years> InfoReader::years(const QString &town, Library library, const Years &known) {
    if (!open())
        return std::nullopt;
    Years out;
    out.revision = m_db->revision();
    if (out.revision != 0 && out.revision == known.revision)
        return known;
    Statement rows(m_db->handle(), (QStringLiteral(
        "SELECT DISTINCT a.local_day / 10000 FROM asset_towns n INDEXED BY idx_asset_towns_town CROSS JOIN assets a ON a.rowid = n.asset_row "
        "AND a.latitude = n.latitude AND a.longitude = n.longitude WHERE n.town = ? AND a.source_id = 'icloud' AND a.is_deleted = 0 "
        "AND a.is_hidden = 0 AND a.local_day > 0") + librarySql(m_db->effectiveLibrary(library), QLatin1String("a."))).toUtf8());
    rows.bind(town);
    while (rows.next())
        out.years.append(rows.integer(0));
    if (!rows.done())
        return std::nullopt;
    std::sort(out.years.begin(), out.years.end());
    return out;
}

InfoReader::Summary InfoReader::summary(const GridPhotos &photos, const std::function<QString(double, double)> &placeOf) {
    Summary out;
    if (!open())
        return out;
    forgetPeopleCutShort();
    std::string keys;
    {
        PhotoKeys all;
        for (int i = 0; i < photos.size(); ++i)
            all.add(photos.photo(i).source(), photos.text.field(photos.items[i], GridText::AssetId));
        keys = all.json();
    }
    const auto counts = [](const QHash<QString, int> &photosOf) {
        QVector<Count> list;
        for (auto it = photosOf.cbegin(); it != photosOf.cend(); ++it)
            list.append({{}, {}, it.key(), {}, *it});
        return mostCommon(std::move(list));
    };
    {
        // A town is what the place is called where there is one, and quicker to read than to find on the map.
        QHash<QByteArray, int> towns;
        QHash<QString, int> places;
        Statement rows(m_db->handle(), QByteArrayLiteral(
            "SELECT COALESCE(n.town, ''), a.latitude, a.longitude FROM json_each(?) k CROSS JOIN assets a ON a.source_id = k.value ->> 0 "
            "AND a.asset_id = k.value ->> 1 LEFT JOIN asset_towns n ON n.asset_row = a.rowid AND n.latitude = a.latitude "
            "AND n.longitude = a.longitude WHERE a.latitude IS NOT NULL AND a.longitude IS NOT NULL AND (a.latitude != 0 OR a.longitude != 0)"));
        rows.bind(keys);
        while (rows.next()) {
            const QByteArray town = rows.bytes(0);
            if (const auto it = towns.find(town); it != towns.end()) {
                ++*it;
            } else if (!town.isEmpty()) {
                towns.insert(QByteArray(town.constData(), town.size()), 1);
            } else if (m_stop && m_stop()) {
                return out;
            } else if (const QString place = placeOf(rows.real(1), rows.real(2)); !place.isEmpty()) {
                ++places[place];
            }
        }
        for (auto it = towns.cbegin(); it != towns.cend(); ++it)
            places[QString::fromUtf8(it.key())] += *it;
        out.places = counts(places);
    }
    if (photos.size() > kSummaryMost)
        return out;

    {
        Statement rows(m_db->handle(), QByteArrayLiteral(
            "SELECT c.source_id, c.album_id, al.title, c.n, a.asset_id, " CHITRA_THUMB_KEY("a", "m") " FROM (SELECT aa.source_id, aa.album_id, "
            "COUNT(*) AS n FROM json_each(?) k CROSS JOIN album_assets aa INDEXED BY idx_album_assets_asset ON aa.source_id = k.value ->> 0 "
            "AND aa.asset_id = k.value ->> 1 GROUP BY 1, 2) c CROSS JOIN albums al ON al.source_id = c.source_id AND al.album_id = c.album_id "
            "LEFT JOIN assets a ON a.source_id = al.source_id AND a.asset_id = al.cover_asset_id AND a.is_deleted = 0 AND a.is_hidden = 0 "
            "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id "
            "WHERE al.is_deleted = 0 AND al.kind != 'folder' AND al.title != ''"));
        rows.bind(keys);
        QHash<QString, std::pair<QString, QString>> covers;
        while (rows.next()) {
            out.albums.append({rows.text(1), rows.text(0), rows.text(2), {}, rows.integer(3)});
            covers.insert(rows.text(0) + QLatin1Char('|') + rows.text(1), {rows.text(4), rows.text(5)});
        }
        out.albums = mostCommon(std::move(out.albums)).mid(0, kSummaryRows);
        for (Count &album : out.albums) {
            const auto [asset, checksum] = covers.value(album.sourceId + QLatin1Char('|') + album.id);
            album.picture = coverUrl(album.sourceId, asset, checksum);
        }
    }
    {
        QHash<QString, int> cameras;
        Statement rows(m_db->handle(), QByteArrayLiteral(
            "SELECT d.camera_make, d.camera_model, COUNT(*) FROM json_each(?) k CROSS JOIN asset_details d ON d.source_id = k.value ->> 0 "
            "AND d.asset_id = k.value ->> 1 WHERE d.camera_make != '' OR d.camera_model != '' GROUP BY 1, 2"));
        rows.bind(keys);
        while (rows.next()) {
            ExifInfo camera;
            camera.make = rows.text(0);
            camera.model = rows.text(1);
            cameras[camera.cameraName()] += rows.integer(2);
        }
        out.cameras = counts(cameras).mid(0, kSummaryRows);
    }
    {
        IndexReader index(m_dataDir);
        QElapsedTimer waited;
        waited.start();
        bool named = false;
        index.setStop([this, &waited, &named] { return (m_stop && m_stop()) || (!named && waited.hasExpired(kIndexWaitMs)); });
        QHash<int, int> photosOf;
        QSet<int> inPhoto;
        qint64 last = -1;
        if (index.open(false, false) && index.hasStoredNames(&named) && named) {
            index.eachNamedFace(keys, [&](qint64 photo, const QString &id) {
                if (std::exchange(last, photo) != photo)
                    inPhoto.clear();
                const int person = personAt(id);
                if (person >= 0 && !inPhoto.contains(person)) {
                    inPhoto.insert(person);
                    ++photosOf[person];
                }
            });
        }
        for (auto it = photosOf.cbegin(); it != photosOf.cend(); ++it) {
            const NamedPerson &person = m_people->all[it.key()];
            out.people.append({person.id, {}, person.name, FaceImageProvider::urlFor(person), *it});
        }
        out.people = mostCommon(std::move(out.people)).mid(0, kSummaryRows);
    }
    return out;
}

} // namespace chitra
