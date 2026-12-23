// Read-only catalog queries for the command line (#18): search, info, albums and stats,
// each returned as JSON. Hidden and deleted photos are never returned. Nothing here
// writes, and nothing runs in the GUI process.

#pragma once

#include <QDate>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <memory>
#include <optional>

#include "types.h"

namespace chitra {

class Basemap;
class CatalogDb;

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
    QString place;  // resolved against the offline basemap; excludes `near`
    std::optional<LatLon> near;
    double radiusKm = kDefaultRadiusKm; // for place and near
    Library library = Library::Both;
};

struct Page {
    int limit = kDefaultLimit;
    int offset = 0;
    bool withGps = false;
};

enum class StatsBy { Camera, Lens, Year, Kind };

// "photo", or a media kind by its singular name or its view key ("panorama"/"panoramas").
bool isKnownKind(const QString &kind);
// The names isKnownKind() accepts, singular, for help and errors.
QStringList kindNames();

class Catalog {
public:
    Catalog(const QString &dataDir, const QString &cacheDir);
    ~Catalog();

    // False, with a message, when the catalog is missing or not at this build's schema.
    bool open(QString *error);

    // These return an empty value and set *error when they can't answer (an unknown
    // album or place, or a failed query).
    QJsonObject search(const Filters &filters, const Page &page, QString *error);
    QJsonObject stats(StatsBy by, const Filters &filters, QString *error);
    QJsonArray albums(QString *error);
    // {"assets": [...]} in the order asked; an unknown id (also: hidden or deleted) is
    // {"id", "found": false}.
    QJsonObject info(const QStringList &ids, bool withGps, QString *error);

private:
    struct Scope;
    bool resolve(const Filters &filters, Scope *scope, QString *error);
    Basemap &basemap();

    std::unique_ptr<CatalogDb> m_db;
    QString m_cacheDir;
    std::unique_ptr<Basemap> m_basemap; // loaded only for place names
};

} // namespace query
} // namespace chitra
