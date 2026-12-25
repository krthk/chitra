#include "places.h"

#include <QFile>

#include <algorithm>
#include <cmath>

namespace chitra {

namespace {

constexpr int kOutlineStep = kOutlineUnits / 200; // the file has outlines in 1/200 degree

template <typename Entries> int findNamed(const Entries &entries, const QString &name, PlaceMatch match) {
    const QString wanted = placeKey(name);
    const auto it = std::find_if(entries.cbegin(), entries.cend(), [&](const auto &entry) {
        return std::any_of(entry.keys.cbegin(), entry.keys.cend(),
                           [&](const QString &key) { return matchesPlace(key, wanted, match); });
    });
    return it == entries.cend() ? -1 : int(it - entries.cbegin());
}

} // namespace

Places::Places(QString filePath) : m_path(std::move(filePath)) {}

bool Places::ensureLoaded() {
    if (!m_tried) {
        m_tried = true;
        m_valid = load();
    }
    return m_valid;
}

bool Places::load() {
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly) || file.read(4) != "CPL1")
        return false;
    const QByteArray raw = qUncompress(file.readAll());
    PlaceReader in(raw);

    const auto readNames = [&in](Named *entry) {
        const QStringList names = in.names();
        entry->name = names.value(0);
        for (const QString &name : names)
            entry->keys << placeKey(name);
    };
    m_kinds = in.names();
    const int cityCount = in.count();
    for (int i = 0; in.ok && i < cityCount; ++i) {
        CityEntry city;
        readNames(&city);
        city.x = in.delta();
        city.y = in.delta();
        m_cities.push_back(std::move(city));
    }
    const int featureCount = in.count();
    for (int i = 0; in.ok && i < featureCount; ++i) {
        FeatureEntry feature;
        feature.kind = int(in.varint());
        if (feature.kind < 0 || feature.kind >= m_kinds.size())
            return false;
        readNames(&feature);
        feature.firstRing = int(m_rings.size());
        m_rings.resize(m_rings.size() + size_t(in.count()));
        feature.endRing = int(m_rings.size());
        m_features.push_back(std::move(feature));
    }
    size_t total = 0;
    for (Ring &ring : m_rings) {
        ring.first = int(total);
        const int points = in.count();
        if (points < 3)
            return false;
        total += size_t(points);
        ring.end = int(total);
    }
    if (m_features.empty() || !in.points(&m_points, total, kOutlineStep))
        return false;
    for (Ring &ring : m_rings) {
        ring.west = ring.south = 180 * kOutlineUnits;
        ring.east = ring.north = -180 * kOutlineUnits;
        for (int i = ring.first; i < ring.end; ++i) {
            const OutlinePoint point = m_points[size_t(i)];
            ring.west = std::min(ring.west, point.x);
            ring.east = std::max(ring.east, point.x);
            ring.south = std::min(ring.south, point.y);
            ring.north = std::max(ring.north, point.y);
        }
    }
    return true;
}

std::optional<Places::City> Places::findCity(const QString &name, PlaceMatch match) {
    const int at = ensureLoaded() ? findNamed(m_cities, name, match) : -1;
    if (at < 0)
        return {};
    const CityEntry &city = m_cities[size_t(at)];
    return City{city.name, double(city.y) / kOutlineUnits, double(city.x) / kOutlineUnits};
}

int Places::findFeature(const QString &name, PlaceMatch match) {
    return ensureLoaded() ? findNamed(m_features, name, match) : -1;
}

Places::Feature Places::feature(int id) {
    if (!ensureLoaded() || id < 0 || id >= int(m_features.size()))
        return {};
    const FeatureEntry &entry = m_features[size_t(id)];
    return {m_kinds.at(entry.kind), entry.name};
}

bool Places::contains(int id, double lat, double lon) {
    if (!ensureLoaded() || id < 0 || id >= int(m_features.size()))
        return false;
    const FeatureEntry &entry = m_features[size_t(id)];
    const double x = lon * kOutlineUnits, y = lat * kOutlineUnits;
    return std::any_of(m_rings.cbegin() + entry.firstRing, m_rings.cbegin() + entry.endRing, [&](const Ring &ring) {
        return x >= ring.west && x <= ring.east && y >= ring.south && y <= ring.north
            && ringHolds(m_points, ring.first, ring.end, x, y);
    });
}

QVector<Regions::Box> Places::boxes(int id) {
    QVector<Regions::Box> out;
    if (!ensureLoaded() || id < 0 || id >= int(m_features.size()))
        return out;
    // One for each side of Greenwich, as Regions::boxes().
    const FeatureEntry &entry = m_features[size_t(id)];
    for (const bool eastern : {false, true}) {
        std::optional<Regions::Box> box;
        for (int r = entry.firstRing; r < entry.endRing; ++r) {
            const Ring &ring = m_rings[size_t(r)];
            if ((ring.west + ring.east >= 0) != eastern)
                continue;
            const auto degrees = [](qint32 units) { return double(units) / kOutlineUnits; };
            const Regions::Box own{degrees(ring.south), degrees(ring.west), degrees(ring.north), degrees(ring.east)};
            box = !box ? own
                       : Regions::Box{std::min(box->south, own.south), std::min(box->west, own.west),
                                      std::max(box->north, own.north), std::max(box->east, own.east)};
        }
        if (box)
            out << *box;
    }
    return out;
}

} // namespace chitra
