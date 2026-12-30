// What the Info panel (InfoPanel) reads of a photo or a selection: from the catalog, on a connection of its
// own, so that no read of it holds up the GUI thread; from the image index (IndexReader), opened for each photo and
// closed again, as an open one would keep a running build from emptying its WAL; and from the EXIF of a cached
// file. One thread at a time.

#pragma once

#include <QRectF>
#include <QString>
#include <QVector>

#include <functional>
#include <memory>
#include <optional>

#include "catalogdb.h"
#include "catalogsnapshot.h"
#include "exifreader.h"
#include "types.h"

namespace chitra {

class InfoReader {
public:
    // The people, albums and cameras of a selection are only counted for up to this many photos: 75 ms or so. The whole of a
    // library of 300,000 would take two seconds.
    static constexpr int kSummaryMost = 10000;
    static constexpr int kSummaryRows = 5; // of each

    InfoReader(const QString &dataDir, const QString &cacheDir);
    ~InfoReader();

    // Asked now and then during every read; what was being read then comes back cut short, for nobody to use.
    void setStop(std::function<bool()> stop);
    // The names in the catalog may be others now.
    void forgetPeople() { m_people.reset(); }

    struct Person {
        QString id;
        QString name;
        QString face; // image://face URL, or empty
        QRectF box;   // of their face, in shares of the picture; null when it isn't known where in the picture shown it is
    };
    struct Album {
        QString sourceId;
        QString id;
        QString title;
        QString cover; // image://chitra URL of a picture that is on this computer, or empty
        int count = 0; // iCloud's, of the whole album
    };
    struct Photo {
        std::optional<double> latitude, longitude; // both or none
        // The rest only when asked for.
        std::optional<double> direction; // the camera faced: degrees clockwise from north
        QString town;                    // the one photos here are found by (asset_towns), or empty
        int thatDay = 0;                 // photos of the library in that town on the same day, this one included
        QVector<CatalogDb::Contributor> addedBy; // to a Shared Library, by those whose name is known
        QVector<Album> albums;           // by title
        QVector<Person> people;          // those with a name, from left to right
        double boxAspect = 0;            // width by height of the picture their boxes are of
        QString text;                    // that the index read in it
        ExifInfo exif;
        bool hadThumbnail = false;
        QString problem; // why the index couldn't be read, in English, other than that there is none of use
    };
    // full: all of it, and not just where it was taken, which the viewer's header shows.
    Photo photo(const LightAsset &asset, Library library, bool full);

    struct Years {
        qint64 revision = 0; // of the catalog they were read from
        QVector<int> years;  // with photos of the library in the town, the oldest first
    };
    // `known` again if nothing changed since. Up to 100,000 photos to go through in the town somebody lives in: about 40 ms.
    // None when it was stopped or failed.
    std::optional<Years> years(const QString &town, Library library, const Years &known);

    struct Count {
        QString id;
        QString sourceId; // of an album
        QString name;
        QString picture; // face or cover, as above
        int photos = 0;
    };
    struct Summary {
        QVector<Count> places; // the most common first, as all of these
        QVector<Count> people, albums, cameras; // of a selection of up to kSummaryMost
    };
    // placeOf: the name of the place at a latitude and longitude, for the photos no town is known of yet.
    Summary summary(const GridPhotos &photos, const std::function<QString(double, double)> &placeOf);

private:
    bool open();
    const QVector<NamedPerson> &people();
    void forgetPeopleCutShort();
    int personAt(const QString &id); // in people(), after merges; -1: nobody with a name, or a pet
    QString coverUrl(const QString &sourceId, const QString &assetId, const QString &checksum) const;
    QString cachedFile(const QString &key, CacheTier tier) const;

    const QString m_dataDir;
    const QString m_cacheDir;
    std::unique_ptr<CatalogDb> m_db; // kept open: opening reads the schema's files. No read transaction outlives a call
    std::function<bool()> m_stop;
    struct People {
        QVector<NamedPerson> all;
        QHash<QString, int> places; // in `all`, also of those merged into them
        bool cutShort = false;      // stopped before all were read: not for the next one
    };
    std::optional<People> m_people; // read once they are needed
};

} // namespace chitra
