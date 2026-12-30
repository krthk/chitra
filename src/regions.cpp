#include "regions.h"

#include <QFile>

#include <algorithm>
#include <cmath>
#include <numeric>

namespace chitra {

namespace {

constexpr double kKmPerDegree = 111.32;
constexpr double kPi = 3.14159265358979323846;

int cellColumn(double lon) {
    return std::clamp(int(std::floor(lon)) + 180, 0, 359);
}
int cellRow(double lat) {
    return std::clamp(int(std::floor(lat)) + 90, 0, 179);
}

// How many degrees of longitude cover km at this latitude; all of them near a pole.
double lonDegrees(double km, double lat) {
    const double cosLat = std::cos(std::min(std::abs(lat), 90.0) * kPi / 180.0);
    return cosLat > 0.01 ? std::min(360.0, km / (kKmPerDegree * cosLat)) : 360.0;
}

} // namespace

Regions::Regions(QString filePath) : m_path(std::move(filePath)) {}

bool Regions::ensureLoaded() {
    std::call_once(m_once, [this] { m_valid = load(); });
    return m_valid;
}

bool Regions::load() {
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly) || file.read(4) != "CRG2")
        return false;
    const QByteArray raw = qUncompress(file.readAll());
    PlaceReader in(raw);

    const auto addRegion = [&](int country) {
        Region region;
        const QStringList names = in.names();
        region.name = names.value(0);
        region.country = country;
        for (const QString &name : names)
            region.searchNames << placeKey(name);
        m_regions.push_back(std::move(region));
    };
    m_countryCount = in.count();
    for (int i = 0; in.ok && i < m_countryCount; ++i)
        addRegion(Region::kNone);
    const int stateCount = in.count();
    for (int i = 0; in.ok && i < stateCount; ++i) {
        const quint32 country = in.varint();
        if (country >= quint32(m_countryCount))
            return false;
        addRegion(int(country));
        for (int rings = in.count(); rings > 0; --rings)
            m_rings.push_back({int(m_regions.size()) - 1});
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
    if (!in.points(&m_points, total) || m_rings.empty())
        return false;
    m_firstGroup = int(m_regions.size());
    const int groupCount = in.count();
    for (int i = 0; in.ok && i < groupCount; ++i) {
        addRegion(Region::kGroup);
        Group group;
        group.lon = double(in.delta()) / kOutlineUnits;
        group.lat = double(in.delta()) / kOutlineUnits;
        group.zoom = in.varint() / 10.0;
        int id = 0;
        for (int members = in.count(); in.ok && members > 0; --members) {
            id += int(in.varint() & 0xFFFF);
            if (id >= m_firstGroup)
                return false;
            group.members << id;
        }
        m_groups.push_back(std::move(group));
    }
    if (!in.ok)
        return false;

    for (int r = 0; r < int(m_rings.size()); ++r) {
        Ring &ring = m_rings[size_t(r)];
        const auto begin = m_points.cbegin() + ring.first, end = m_points.cbegin() + ring.end;
        const auto [west, east] = std::minmax_element(begin, end, [](OutlinePoint a, OutlinePoint b) { return a.x < b.x; });
        const auto [south, north] = std::minmax_element(begin, end, [](OutlinePoint a, OutlinePoint b) { return a.y < b.y; });
        ring.west = west->x;
        ring.east = east->x;
        ring.south = south->y;
        ring.north = north->y;
        const auto degrees = [](int units) { return double(units) / kOutlineUnits; };
        for (int row = cellRow(degrees(ring.south)); row <= cellRow(degrees(ring.north)); ++row) {
            for (int column = cellColumn(degrees(ring.west)); column <= cellColumn(degrees(ring.east)); ++column)
                m_cells.push_back({row * 360 + column, r});
        }
    }
    std::sort(m_cells.begin(), m_cells.end(), [](const CellRing &a, const CellRing &b) {
        return a.cell != b.cell ? a.cell < b.cell : a.ring < b.ring;
    });
    m_cells.shrink_to_fit();
    return true;
}

template <typename Visit> void Regions::visitCell(int cell, Visit visit) const {
    auto it = std::lower_bound(m_cells.cbegin(), m_cells.cend(), cell,
                               [](const CellRing &entry, int key) { return entry.cell < key; });
    for (; it != m_cells.cend() && it->cell == cell; ++it)
        visit(m_rings[size_t(it->ring)]);
}

bool Regions::ringContains(const Ring &ring, double x, double y) const {
    if (x < ring.west || x > ring.east || y < ring.south || y > ring.north)
        return false;
    return ringHolds(m_points, ring.first, ring.end, x, y);
}

int Regions::stateAt(double lat, double lon) const {
    const double x = lon * kOutlineUnits, y = lat * kOutlineUnits;
    int found = -1, state = -1;
    bool inside = false; // of `state`, by the parity of its rings so far
    visitCell(cellRow(lat) * 360 + cellColumn(lon), [&](const Ring &ring) {
        if (found >= 0)
            return;
        if (ring.state != state) {
            if (inside)
                found = state;
            state = ring.state;
            inside = false;
        }
        if (ringContains(ring, x, y))
            inside = !inside;
    });
    return found >= 0 ? found : inside ? state : -1;
}

int Regions::nearestState(double lat, double lon) const {
    const double kmPerUnitY = kKmPerDegree / kOutlineUnits;
    const double kmPerUnitX = kmPerUnitY * std::cos(lat * kPi / 180.0);
    const double dLat = kCoastKm / kKmPerDegree;
    const double dLon = lonDegrees(kCoastKm, std::abs(lat) + dLat);
    double best = kCoastKm * kCoastKm;
    int state = -1;
    for (const double turn : {0.0, -360.0, 360.0}) {
        const double west = lon + turn - dLon, east = lon + turn + dLon;
        if (east < -180.0 || west > 180.0)
            continue;
        const double x = (lon + turn) * kOutlineUnits, y = lat * kOutlineUnits;
        for (int row = cellRow(lat - dLat); row <= cellRow(lat + dLat); ++row) {
            for (int column = cellColumn(west); column <= cellColumn(east); ++column) {
                visitCell(row * 360 + column, [&](const Ring &ring) {
                    const double offX = std::max({0.0, ring.west - x, x - ring.east}) * kmPerUnitX;
                    const double offY = std::max({0.0, ring.south - y, y - ring.north}) * kmPerUnitY;
                    if (offX * offX + offY * offY >= best)
                        return;
                    const OutlinePoint last = m_points[size_t(ring.end) - 1];
                    double ax = (last.x - x) * kmPerUnitX, ay = (last.y - y) * kmPerUnitY;
                    for (int i = ring.first; i < ring.end; ++i) {
                        const OutlinePoint point = m_points[size_t(i)];
                        const double bx = (point.x - x) * kmPerUnitX, by = (point.y - y) * kmPerUnitY;
                        const double sx = bx - ax, sy = by - ay, length = sx * sx + sy * sy;
                        const double t = length > 0 ? std::clamp(-(ax * sx + ay * sy) / length, 0.0, 1.0) : 0.0;
                        const double nx = ax + t * sx, ny = ay + t * sy;
                        if (nx * nx + ny * ny < best) {
                            best = nx * nx + ny * ny;
                            state = ring.state;
                        }
                        ax = bx;
                        ay = by;
                    }
                });
            }
        }
    }
    return state;
}

int Regions::count() {
    return ensureLoaded() ? int(m_regions.size()) : 0;
}

Regions::Region Regions::region(int id) {
    return id >= 0 && id < count() ? m_regions[size_t(id)] : Region();
}

QVector<int> Regions::groups() {
    QVector<int> ids(ensureLoaded() ? qsizetype(m_groups.size()) : 0);
    std::iota(ids.begin(), ids.end(), m_firstGroup);
    return ids;
}

Regions::Group Regions::group(int id) {
    return id < count() && id >= m_firstGroup ? m_groups[size_t(id - m_firstGroup)] : Group();
}

QString Regions::key(int id) {
    const Region place = region(id);
    if (place.name.isEmpty() || !place.isState())
        return place.name;
    return place.name + QLatin1Char('\n') + m_regions[size_t(place.country)].name;
}

int Regions::byKey(const QString &key) {
    const QString name = key.section(QLatin1Char('\n'), 0, 0), country = key.section(QLatin1Char('\n'), 1);
    if (name.isEmpty() || !ensureLoaded())
        return -1;
    for (int id = 0; id < int(m_regions.size()); ++id) {
        const Region &region = m_regions[size_t(id)];
        if (region.name == name && (region.isState() ? m_regions[size_t(region.country)].name == country : country.isEmpty()))
            return id;
    }
    return -1;
}

Regions::Location Regions::at(double lat, double lon) {
    // Written so that NaN fails too.
    if (!(std::abs(lat) <= 90.0) || !(std::abs(lon) <= 180.0) || !ensureLoaded())
        return {};
    int state = stateAt(lat, lon);
    if (state < 0)
        state = nearestState(lat, lon);
    if (state < 0)
        return {};
    const Region &region = m_regions[size_t(state)];
    return {region.country, region.name.isEmpty() ? -1 : state};
}

bool Regions::contains(int id, double lat, double lon) {
    const Location location = at(lat, lon);
    if (id < m_firstGroup || !m_valid)
        return id >= 0 && (location.country == id || location.state == id);
    if (location.country < 0 || id >= int(m_regions.size()))
        return false;
    const QVector<int> &members = m_groups[size_t(id - m_firstGroup)].members;
    return std::binary_search(members.cbegin(), members.cend(), location.country)
        || std::binary_search(members.cbegin(), members.cend(), location.state);
}

QVector<int> Regions::find(const QString &name) {
    const QString wanted = placeKey(name);
    if (wanted.isEmpty() || !ensureLoaded())
        return {};
    // Countries, then groups, then states in file order, which is by size. A display name beats another name.
    const auto matches = [this](const QString &text, int begin, int end) {
        QVector<int> shown, other;
        for (int id = begin; id < end; ++id) {
            const int at = int(m_regions[size_t(id)].searchNames.indexOf(text));
            if (at >= 0)
                (at == 0 ? shown : other) << id;
        }
        return shown + other;
    };
    const QVector<int> found = matches(wanted, 0, m_countryCount) + matches(wanted, m_firstGroup, int(m_regions.size()))
        + matches(wanted, m_countryCount, m_firstGroup);
    const qsizetype comma = wanted.lastIndexOf(QLatin1Char(','));
    if (!found.isEmpty() || comma < 0)
        return found;
    const QVector<int> countries = matches(wanted.mid(comma + 1).trimmed(), 0, m_countryCount);
    QVector<int> states = matches(wanted.left(comma).trimmed(), m_countryCount, m_firstGroup);
    states.removeIf([&](int id) { return !countries.contains(m_regions[size_t(id)].country); });
    return states;
}

QVector<Regions::Box> Regions::boxes(int id) {
    if (id < 0 || id >= count())
        return {};
    // One for each side of Greenwich, so that a country across the antimeridian (Fiji,
    // Russia, the United States) doesn't get a box around the whole world.
    const QVector<int> members = group(id).members;
    const auto isPart = [&](int state) {
        const int country = m_regions[size_t(state)].country;
        return state == id || country == id || std::binary_search(members.cbegin(), members.cend(), state)
            || std::binary_search(members.cbegin(), members.cend(), country);
    };
    QVector<Box> out;
    for (const bool eastern : {false, true}) {
        int west = 180 * kOutlineUnits, south = 90 * kOutlineUnits, east = -west, north = -south;
        for (const Ring &ring : m_rings) {
            if ((ring.west + ring.east >= 0) != eastern || !isPart(ring.state))
                continue;
            west = std::min(west, ring.west);
            south = std::min(south, ring.south);
            east = std::max(east, ring.east);
            north = std::max(north, ring.north);
        }
        if (west > east)
            continue;
        Box box{double(south) / kOutlineUnits, double(west) / kOutlineUnits,
                double(north) / kOutlineUnits, double(east) / kOutlineUnits};
        const double dLat = kCoastKm / kKmPerDegree;
        box.south -= dLat;
        box.north += dLat;
        const double dLon = lonDegrees(kCoastKm, std::max(std::abs(box.south), std::abs(box.north)));
        box.west -= dLon;
        box.east += dLon;
        if (box.west < -180.0 || box.east > 180.0) { // the coast margin comes out on the other side
            box.west = -180.0;
            box.east = 180.0;
        }
        out << box;
    }
    return out;
}

} // namespace chitra
