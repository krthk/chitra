// Other names of the offline map's cities (Bombay, NYC), and parks, islands, lakes and coasts
// by outline.
//
// Reads share/places/world.cpl (embedded as :/places/world.cpl; format in
// tools/places/build_places.py) on the first question, which costs nothing until then. The
// names are English, or as Natural Earth has them.

#pragma once

#include <QString>
#include <QStringList>

#include <optional>
#include <vector>

#include "placedata.h"
#include "regions.h"

namespace chitra {

class Places {
public:
    struct City {
        QString name; // as on the map
        double lat = 0, lon = 0;
    };
    struct Feature {
        QString kind; // "park", "island", "lake", "coast", "mountains", "desert", "peninsula" or "area"
        QString name;
    };

    explicit Places(QString filePath = QStringLiteral(":/places/world.cpl"));

    // Every query below loads the file; without a valid one they find nothing.
    bool ensureLoaded();
    bool isLoaded() const { return m_valid; }

    // The best known of that name, ignoring case and accents.
    std::optional<City> findCity(const QString &name, PlaceMatch match);
    int findFeature(const QString &name, PlaceMatch match); // an id; -1: none

    Feature feature(int id);
    bool contains(int id, double lat, double lon);
    // Boxes that hold every point contains() accepts. None crosses the antimeridian.
    QVector<Regions::Box> boxes(int id);

private:
    struct Named {
        QString name;
        QStringList keys;
    };
    struct CityEntry : Named {
        qint32 x = 0, y = 0;
    };
    struct FeatureEntry : Named {
        int kind = 0;
        int firstRing = 0, endRing = 0;
    };
    struct Ring {
        int first = 0, end = 0; // into m_points
        qint32 west = 0, south = 0, east = 0, north = 0;
    };

    bool load();

    QString m_path;
    bool m_tried = false;
    bool m_valid = false;
    QStringList m_kinds;
    std::vector<CityEntry> m_cities;     // best known first, as in the file
    std::vector<FeatureEntry> m_features; // the same
    std::vector<Ring> m_rings;
    std::vector<OutlinePoint> m_points;
};

} // namespace chitra
