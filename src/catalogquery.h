// Read-only catalog queries for the command line (#18): search, info, albums, people and stats,
// each returned as JSON. Hidden and deleted photos are never returned. Nothing here
// writes. The search field (SearchController) uses people() and match(), its shelf (SearchSuggestions) shelf(), and People
// countPhotos(), off the GUI thread.

#pragma once

#include <QByteArray>
#include <QDate>
#include <QHash>
#include <QSet>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <map>
#include <memory>
#include <functional>
#include <optional>

#include "bestmatches.h"
#include "indexreader.h"
#include "placedata.h"
#include "types.h"

namespace chitra {

class Basemap;
class CatalogDb;
class Places;
class Regions;

namespace query {

constexpr int kDefaultLimit = 50;
constexpr int kMaxLimit = 500;
constexpr double kDefaultRadiusKm = 25.0;
// A photo is near a town within this distance of its edge (#894), so that a large city doesn't use it up on itself.
constexpr double kNearbyKm = 25.0;
// The least a photo must score for a description to count as found: a floor on the cosine similarity,
// measured in #475, and again for the current model (SigLIP 2 base, 384 px) in #596, where it stayed.
// To be measured again if the model changes. Below it is mostly noise; above it is no proof of a match.
// Not for scores of other things (faces, text in photos). The search field shows nothing below it; `chitra
// search` has no floor unless asked, and goes by this one to say what its filters leave out.
constexpr double kMinDescriptionScore = chitra::kDescriptionFloor;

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
    // A photo with any of these file names (#929), in any case and with or without its ending: "IMG_1234" also finds
    // IMG_1234(1).JPG, as a name may go on with anything but a letter or digit.
    QStringList fileNames;
    // A photo in any of these (#788): a country or state (all of it), a town photos are named after (those
    // photos), a park, island, lake or coast (all of it), else a city (within radiusKm); excludes `near`
    QStringList places;
    std::optional<LatLon> near;
    double radiusKm = kDefaultRadiusKm; // for a city and near
    bool noLocation = false; // only photos without one, which `place` and `near` never find
    Library library = Library::Both;
    // What the search field reads (#566): not looked up by name again, and every entry must match.
    QVector<int> regions;        // Regions ids: a photo in any one of them (#697)
    QStringList towns;           // or one the info panel names after any of these towns (#744)
    QVector<MapTown> around;     // or one near any of these (kNearbyKm, #894)
    QStringList notTowns;        // and none that it names after any of these
    QVector<QStringList> albums; // ids in the library; a photo is in any one of those that share a title
    QVector<int> mediaKinds;     // MediaKind bits
    QStringList cameras;         // the whole "make model", as Names::Camera has it
    qint64 aroundMs = 0;         // capture_epoch_ms center for temporal neighborhood (--around)
    qint64 windowMs = 0;         // +/- window in ms around aroundMs (0: inactive)
    QString excludeId;           // asset_id omitted (the reference photo of --around)
};

// What a word typed in the search field can be the name of (#566).
struct Names {
    struct Place {
        int region = -1;
        QString key;       // Regions::key(), which a later build of the regions file keeps
        QString label;     // with its country where another place here has that name
        QStringList names;
        QVector<int> members{}; // of a group (Regions::Group)
    };
    struct Album {
        QString id;
        QString title;
    };
    struct Camera {
        QString make;
        QString model;
    };
    struct Town {
        QString name;  // as asset_towns has it
        QString label; // with its state or country where a place here has its name: "Tokyo, Japan"
    };
    // A town with photos near it (kNearbyKm) that none is named after (#894).
    struct NearTown {
        MapTown town;
        QString where; // its state or country, where another town or a place here has its name
    };
    QStringList people;      // without pets, which nobody finds by their face
    QVector<Place> places;   // groups, countries and states with photos, in this order
    QVector<Town> towns;     // the towns photos are named after (asset_towns)
    QVector<NearTown> near;  // tens of thousands in a library of many trips
    QVector<Album> albums;   // not Shared Albums, whose photos no search covers
    QVector<Camera> cameras; // that took a photo
};

struct Page {
    int limit = kDefaultLimit;
    int offset = 0;
    bool withGps = false;
    bool oldestFirst = false; // the date order reversed, so photos without a date come first
};

// What to find in the image index (IndexReader) among the photos the filters allow (#435, #445, #446): those
// with the people and the words in them, ranked by how much they look like the vector. Without one, newest
// first, or those most surely of the people.
struct IndexSearch {
    QString words;     // empty: photos without them too
    QByteArray vector; // of a description or another photo; empty: by date
    std::optional<double> minScore;
    QString withoutId; // the photo others are compared with; empty: none
    QVector<QStringList> people{}; // all of these: for each, the names or ids of whom it may be
    std::optional<double> minPerson{}; // how alike a face must be; the usual if not given
    bool surestFirst = false;        // without a vector: by how alike the faces are, and not by date
    bool bestTextFirst = false;      // without a vector or surestFirst: by FTS5 bm25() relevance, ties newest first
    QString description{}; // the vector is of this: its words count in the text of photos too, and a photo
                           // comes later for each better one of the same moment
    IndexReader::TextPart part = IndexReader::TextPart::Exact; // which of the photos that match the words
};

// The photos the index found that the filters allow, in the order asked for.
struct Matches {
    struct Match {
        qint64 rowid = 0; // in assets, only for as long as the read it came from
        QString source;
        QString id;
        std::optional<double> score;
        std::optional<QString> ocr;
        std::optional<double> person; // how alike the face is, to 6 decimals
        qint64 textRow = 0; // of the words in it, for IndexReader::textAround()
        bool partial = false; // not of IndexReader::TextPart::Exact
        std::optional<bool> confirmed{}; // the reader says that it fits the description (#994), or not. None: it didn't look

        QString key() const { return source + QLatin1Char(':') + id; } // as the image index worker takes it
    };
    QVector<Match> photos; // all of them, or the page that was asked for
    qsizetype total = 0;      // how many matched
    qsizetype aboveFloor = 0; // of those: scoring at least kMinDescriptionScore (description searches)
    QJsonArray area;     // what each place, or near, turned out to mean
    QStringList weakPeople; // the names of whom all matches are doubtful
};

// What a search finds: the photos of its filters, and for towns also those taken around them (#894).
struct Found {
    Matches photos;
    // Those of the same filters that match the words only in part (#992): with every word but not the phrases, then with
    // every word but one, each in the same kind of order.
    Matches partial;
    // The photos of the other filters near a town of the search, without `photos`: those named after the closest town
    // first and newest first in each town, or by the description.
    Matches nearby;
};

// What the search field's shelf offers (#697), among the photos of a search: how many each day, country or
// state, and person has, and the best photo of each for its picture (coverScore()).
struct Shelf {
    struct Group {
        qint64 photos = 0;
        QString cover; // as "source|id"; none for people
        int score = 0; // the cover's
        qint8 focusX = -1; // and where its faces are, as PhotoLook has it
        qint8 focusY = -1;
        // The photos of a later day too, whose cover this takes if it is as good.
        void add(const Group &later);
    };
    qint64 total = 0;
    Group best; // of all these photos: the best day's cover
    std::map<int, Group> days;    // by local_day, 0: no date
    QHash<int, Group> regions;    // Regions ids: countries, and states but those with all of their country's photos;
                                  // only when asked for
    QHash<int, int> allInState;   // such a state, and the country
    Group photosOf(const QVector<int> &regions) const; // of countries, or of states
    QHash<QString, Group> towns;  // by the name asset_towns has for them (#744); only when asked for, and then alone:
                                  // `total` and `days` are of the photos with a town
    QVector<Group> near;          // for each of Filters::around, the photos near it (#894); only when asked for
    QHash<QString, Group> people; // by name, as stats() groups them; only with the index. A photo counts for each in it.
                                  // Everyone the index can count is in it, 0 when in none: one missing can't be counted
};

// What else Catalog::shelf() counts: the places, or only the towns (#744), which can be thousands: the shelf counts
// them once something is typed. Or the photos near each of a few towns (Filters::around, at most kMaxNear).
enum class ShelfPlaces { None, Regions, Towns, Near };
constexpr int kMaxNear = 8;

enum class StatsBy { Camera, Lens, Year, Month, Day, Kind, Country, State, Place, Person };
constexpr const char *kStatsByNames[] = {"camera", "lens", "year", "month", "day", "kind", "country", "state", "place", "person"};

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

    // WhenAlone is for the commands and MCP only (#704): an older catalog is upgraded unless something
    // else uses the library (CatalogDb::upgradeAndOpenReadOnly). The app's readers never upgrade.
    enum class Upgrade { Never, WhenAlone };
    // False, with a message, when the catalog is missing or not at this build's schema (after
    // upgrading, if asked).
    bool open(QString *error, Upgrade upgrade = Upgrade::Never);

    // When a sync last read all that iCloud had changed; nullopt: never. Costs one row.
    std::optional<qint64> lastSyncMs();
    // About how many photos have no vector in the index: those its last build left, and those added since. -1: not known,
    // as with an index that wasn't built since it records that. Reads only the new ones.
    qint64 notIndexed(IndexReader &index);

    // These return an empty value and set *error when they can't answer (an unknown
    // album or place, or a failed query).
    QJsonObject search(const Filters &filters, const Page &page, QString *error);
    // Those of the index search, with their "score", "ocr" and "person", and "person_weak": the names of whom
    // all matches are doubtful. Then come those of Found::partial, each "partial"; "total" counts them too, and
    // "partial_total" alone. The first page for a description also says what a place and the dates left out
    // ("no_location", "without_place_and_dates"). When it is the index that can't answer, its failure() says why.
    // checked: how likely each of the first kCheckedPhotos that match() found fits the description, by Match::key().
    // The confirmed ones then come first (bestmatches.h), before the page is cut, and each that was looked at is "confirmed" or not.
    // "checked_total" counts those, and "confirmed_total" the confirmed, of all pages and as the catalog is now. Null: not asked for.
    QJsonObject search(const Filters &filters, const Page &page, IndexReader &index, const IndexSearch &wanted, QString *error,
                       const QHash<QString, Likely> *checked = nullptr);
    // Without reading more about each photo, nor the text around the words: at most the first `most`, or all.
    Matches match(const Filters &filters, IndexReader &index, const IndexSearch &wanted, int most, QString *error);
    // The country, the group of countries or states, or the major city that is called so, as it is shown, if no photo
    // is there, nor near the city (#914). "": none. Loads the map for a city.
    QString absentPlaceCalled(const QString &name, QString *error);
    // Whether these people (IndexSearch.people) can be looked for, which takes no time. As above when not.
    bool canFind(const QVector<QStringList> &people, IndexReader &index, QString *error);
    // In how many photos of the library each person with a name is, and in how many faces were looked for.
    IndexReader::PeopleCounts countPhotos(Library library, IndexReader &index, QString *error);
    // All that the filters allow, newest first. Whoever no longer wants them gets some of them.
    Matches match(const Filters &filters, const std::function<bool()> &stopped, QString *error);
    // One of these two, with the index for what is wanted of it (null: nothing is), the photos that match its words
    // only in part, and for places that are all towns the photos around them. `most` is of each part.
    Found find(const Filters &filters, IndexReader *index, const IndexSearch &wanted, int most,
               const std::function<bool()> &stopped, QString *error);
    Names names(QString *error);
    // Only the photos with all of `people` (as in IndexSearch), if any. That and StatsBy::Person need the index,
    // whose failure() says why when it is the one that can't answer. "person_weak" as in search().
    QJsonObject stats(StatsBy by, const Filters &filters, QString *error, IndexReader *index = nullptr,
                      const QVector<QStringList> &people = {});
    // The shelf of the photos that the filters, and wanted.people and wanted.words, allow, in one read of each: their
    // places and people only when asked for. The people and those of `wanted` need the index, whose failure() says
    // why when it is the one that can't answer. Given one for neither, it only says which photos look best.
    // People are counted in the other photos that find() shows too: around towns, and partial matches.
    // Whoever no longer wants it gets nothing.
    Shelf shelf(const Filters &filters, IndexReader *index, const IndexSearch &wanted, ShelfPlaces places, bool people,
                const std::function<bool()> &stopped, QString *error);
    QJsonArray albums(QString *error);
    // The album or Shared Album with that id, else that title; an error when there is none, or several.
    bool findAlbum(const QString &wanted, AlbumInfo *album, QString *error);
    // {"people": [...]}: the people iCloud names, or with `unnamed` everyone, by name. One
    // merged into another isn't listed; their face crops count for the other.
    QJsonObject people(bool unnamed, QString *error);
    // {"assets": [...]} in the order asked; an unknown id (also: hidden or deleted) is
    // {"id", "found": false}.
    QJsonObject info(const QStringList &ids, bool withGps, QString *error);
    // Adds matched named people (with scores) from the face index to each found photo in `result`.
    // Leaves `result` untouched when the index has no faces yet.
    bool addInfoPeople(QJsonObject *result, IndexReader &index, QString *error);
    // Which of these photos, as "source|id", are neither hidden nor deleted, in that library.
    QSet<QString> visible(const QStringList &keys, Library library, QString *error);
    // The first of `tiers` that is cached. No tiers: only whether the photo exists.
    CachedFile find(const QString &id, const QVector<CacheTier> &tiers, QString *error);

private:
    struct Scope;
    // Which photos the filters are applied to.
    enum class Among {
        Library,
        Indexed, // the library, for a search in the image index
        Ranked,  // those in the CTE `ranked` (source_id, asset_id), which the index found
    };
    bool resolve(const Filters &filters, Scope *scope, QString *error, Among among = Among::Library);
    struct Person;
    enum class Crops { No, Yes };
    bool readPeople(QHash<QString, Person> *people, Crops crops, QString *error); // merges followed
    bool readFaces(const QVector<QStringList> &names, IndexReader &index, IndexReader::People *people, QString *error);
    Matches matchByDate(const Filters &filters, const std::function<bool()> &stopped, QString *error);
    // Only the photos of the page are kept; the others are counted.
    Matches matchInRead(const Filters &filters, IndexReader &index, const IndexSearch &wanted, const Page &page, QString *error);
    // The parts of Found::partial one after the other, as one list.
    Matches partialInRead(const Filters &filters, IndexReader &index, const IndexSearch &wanted, const Page &page, QString *error);
    QJsonObject pageOf(const Matches &matches, const Page &page, bool byDate, QString *error);
    bool listAlbums(QVector<AlbumInfo> *albums, QString *error);
    struct ResolvedPlace { // one of
        std::optional<LatLon> center;
        int region = -1;  // in Regions
        int feature = -1; // in Places
    };
    bool resolvePlace(const QString &name, ResolvedPlace *place, QJsonObject *area);
    // What a region is in `area`, and those of `others` that are states, as "also": they can be meant with their country.
    QJsonObject areaOf(int region, const QVector<int> &others);
    void mentionStates(const QVector<int> &others, QJsonObject *area);
    // The towns of the library's photos of that name, as asset_towns has them (#744); none when it names none.
    bool townsCalled(const QString &name, QStringList *towns, QString *error);
    // The filters of the photos around these towns, with nothing in `around` when there are none. `own`, all the photos
    // of these filters, is asked for only when the library has photos of several towns of one name.
    Filters nearbyOf(const Filters &filters, const std::function<Matches()> &own, QString *error);
    // The towns of the map that these photos are named after, of those of that name; when none of them is, those that
    // any photo of the library is named after.
    bool townsOf(const QString &name, const std::function<Matches()> &own, Library library, QVector<MapTown> *towns, QString *error);
    // Those named after the town closest to any of these first; the order within a town stays.
    bool orderByTown(const QVector<MapTown> &around, QVector<Matches::Match> *photos, const std::function<bool()> &stopped, QString *error);
    struct Occupied;
    bool nameNearTowns(const Occupied &occupied, Names *names, QString *error);
    // Its state, or its country where the state has its name too; empty when in neither.
    QString whereIs(const QString &name, double lat, double lon);
    Basemap &basemap();
    // What the app itself would find in its cache; empty when there is nothing.
    QString cachedPath(const LightAsset &asset, CacheTier tier, QString *error) const;

    std::unique_ptr<CatalogDb> m_db;
    QString m_cacheDir;
    std::unique_ptr<Basemap> m_basemap; // loaded only for place names
    std::unique_ptr<Regions> m_regions; // loads itself for the first photo with a location
    std::unique_ptr<Places> m_places;   // loads itself for a name that the two above can't settle
};

} // namespace query
} // namespace chitra
