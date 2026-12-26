// Offline country and state/province outlines: which region a point is in.
//
// Reads share/regions/world.crg (embedded as :/regions/world.crg; format in
// tools/regions/build_regions.py) on first use, which costs nothing until then. The names
// are English only. Every method can be called from any thread.

#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

#include <atomic>
#include <mutex>
#include <vector>

#include "placedata.h"

namespace chitra {

class Regions {
public:
    // Coastlines are simplified and GPS drifts, so a photo from a beach, a pier or a boat
    // can be outside every outline. It belongs to the nearest one within this distance.
    static constexpr double kCoastKm = 15.0;

    struct Region {
        QString name;     // empty: a part of the country in no known state
        int country = -1; // the region a state belongs to; -1 for a country
        QStringList searchNames; // folded, the display name first
        bool isCountry() const { return country < 0; }
    };
    struct Location {
        int country = -1; // region ids; -1: none
        int state = -1;
    };
    struct Box {
        double south = 0, west = 0, north = 0, east = 0;
    };

    explicit Regions(QString filePath = QStringLiteral(":/regions/world.crg"));

    // Every query below loads the file; without a valid one they find nothing.
    bool ensureLoaded();
    bool isLoaded() const { return m_valid; }

    int count();
    Region region(int id);
    // A name for a region that stays when the file is built again, as its id may not (states go by size): its name,
    // and a state's country's after a line break ("Ontario\nCanada"). "" for a nameless one.
    QString key(int id);
    int byKey(const QString &key); // -1: none
    Location at(double lat, double lon);
    bool contains(int id, double lat, double lon);
    // Regions with this name, ignoring case and accents: countries, then states, largest
    // first. "Punjab, India" names a state and its country.
    QVector<int> find(const QString &name);
    // Boxes that hold every point contains() accepts. None crosses the antimeridian.
    QVector<Box> boxes(int id);

private:
    struct Ring {
        int state = 0;
        int first = 0, end = 0; // into m_points
        int west = 0, south = 0, east = 0, north = 0;
    };
    struct CellRing {
        int cell = 0;
        int ring = 0;
    };

    bool load();
    bool ringContains(const Ring &ring, double x, double y) const;
    int stateAt(double lat, double lon) const;
    int nearestState(double lat, double lon) const;
    template <typename Visit> void visitCell(int cell, Visit visit) const;

    QString m_path;
    std::once_flag m_once;
    std::atomic<bool> m_valid{false};
    int m_countryCount = 0;
    std::vector<Region> m_regions; // countries, then states; a state's index is its id
    std::vector<Ring> m_rings;     // in state order
    std::vector<OutlinePoint> m_points;
    std::vector<CellRing> m_cells; // by 1-degree cell, then ring: the rings that reach it
};

} // namespace chitra
