// Read-only catalog queries for the command line (#18): search, info, albums, people and stats,
// each returned as JSON. Hidden and deleted photos are never returned. Nothing here
// writes. The search field (SearchController) uses people() and match(), off the GUI thread.

#pragma once

#include <QByteArray>
#include <QDate>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>
#include <optional>

#include "types.h"

namespace chitra {

class Basemap;
class CatalogDb;
class Regions;

namespace query {

constexpr int kDefaultLimit = 50;
constexpr int kMaxLimit = 500;
constexpr double kDefaultRadiusKm = 25.0;

struct LatLon {
    double lat = 0;
    double lon = 0;
};

struct Filters {
    QDate from; // invalid: open-ended; both compare the photo's local day
    QDate to;
    QString album;  // title or id; empty: the whole library
    QString kind;   // "photo" or a media kind (parseKind); empty: any
    bool favorite = false;
    QString camera; // case-insensitive substring of "make model"
    QString lens;
    QString place;  // a country or state (all of it), else a city (within radiusKm); excludes `near`
    std::optional<LatLon> near;
    double radiusKm = kDefaultRadiusKm; // for a city and near
    Library library = Library::Both;
};

struct Page {
    int limit = kDefaultLimit;
    int offset = 0;
    bool withGps = false;
};

// The photos the image index found, for a search by content (#435), by the text in them (#445) or by
// who is in them (#446).
struct Ranking {
    // [{"source", "id", "score", "ocr", "person"}]: best first, or in any order with byDate. "ocr" is
    // the text that matched and "person" how alike the face is, when those were asked for.
    QByteArray json;
    bool byDate = false; // newest first instead of in the order of json
    qint64 asked = 0; // how many the index was asked for; as many in json: it may hold more
    std::optional<double> minScore;
    QString withoutId; // the photo others were compared with; empty: none
};

// The photos in a ranking that the filters allow, in the ranking's order (or by date).
struct Matches {
    struct Match {
        qint64 rowid = 0; // in assets, only for as long as the read it came from
        QString source;
        QString id;
        std::optional<double> score;
        std::optional<QString> ocr;
        std::optional<double> person;
    };
    QVector<Match> photos; // all of them, or the page that was asked for
    qsizetype total = 0;   // how many matched
    bool capped = false;   // photos ranked below the list could match too
    QJsonObject area;    // what place or near turned out to mean
};

enum class StatsBy { Camera, Lens, Year, Kind, Country };

// "photo", or a media kind by its singular name or its view key ("panorama"/"panoramas").
bool isKnownKind(const QString &kind);
// The names isKnownKind() accepts, singular, for help and errors.
QStringList kindNames();

// One photo and the file `chitra export` can copy for it.
struct CachedFile {
    QString id;
    QString source; // empty: not a photo that may leave the app (CatalogDb::mayLeaveApp)
    QString filename;
    qint64 captureEpochMs = 0;
    int tzOffsetSec = 0;
    QString path; // empty: none of the tiers asked for is cached
    CacheTier tier = CacheTier::Thumb;
    bool hasOriginal = false; // iCloud listed the original file itself
    bool isVideo = false;
};

class Catalog {
public:
    Catalog(const QString &dataDir, const QString &cacheDir);
    ~Catalog();

    // False, with a message, when the catalog is missing or not at this build's schema.
    bool open(QString *error);

    // These return an empty value and set *error when they can't answer (an unknown
    // album or place, or a failed query).
    QJsonObject search(const Filters &filters, const Page &page, QString *error);
    // Among the photos in the ranking, with their "score", "ocr" and "person".
    QJsonObject search(const Filters &filters, const Page &page, const Ranking &ranking, QString *error);
    // All of them, without reading more about each photo.
    Matches match(const Filters &filters, const Ranking &ranking, QString *error);
    QJsonObject stats(StatsBy by, const Filters &filters, QString *error);
    QJsonArray albums(QString *error);
    // {"people": [...]}: the people iCloud names, or with `unnamed` everyone, by name. One
    // merged into another isn't listed; their face crops count for the other.
    QJsonObject people(bool unnamed, QString *error);
    // {"assets": [...]} in the order asked; an unknown id (also: hidden or deleted) is
    // {"id", "found": false}.
    QJsonObject info(const QStringList &ids, bool withGps, QString *error);
    // The first of `tiers` that is cached. No tiers: only whether the photo exists.
    CachedFile find(const QString &id, const QVector<CacheTier> &tiers, QString *error);

private:
    struct Scope;
    // ranked: over the CTE `ranked` (source_id, asset_id) instead of the whole library.
    bool resolve(const Filters &filters, Scope *scope, QString *error, bool ranked = false);
    // With a page, only its photos are kept; the others are counted.
    Matches matchInRead(const Filters &filters, const Ranking &ranking, QString *error, const Page *page = nullptr);
    bool listAlbums(QVector<AlbumInfo> *albums, QString *error);
    bool resolvePlace(const QString &name, std::optional<LatLon> *center, int *region, QJsonObject *area);
    Basemap &basemap();
    // What the app itself would find in its cache; empty when there is nothing.
    QString cachedPath(const LightAsset &asset, CacheTier tier, QString *error) const;

    std::unique_ptr<CatalogDb> m_db;
    QString m_cacheDir;
    std::unique_ptr<Basemap> m_basemap; // loaded only for place names
    std::unique_ptr<Regions> m_regions; // loads itself for the first photo with a location
};

} // namespace query
} // namespace chitra
