#include "regions.h"

#include <QFile>

#include <algorithm>
#include <cmath>

namespace chitra {

namespace {

constexpr int kUnitsPerDegree = 1000;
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

QString folded(const QString &name) {
    const QString decomposed = name.simplified().normalized(QString::NormalizationForm_KD);
    QString out;
    out.reserve(decomposed.size());
    for (const QChar ch : decomposed) {
        if (!ch.isMark())
            out += ch;
    }
    return out.toCaseFolded();
}

// Bounds-checked reader: any overrun clears ok and yields zeros.
struct Reader {
    const uchar *p;
    const uchar *end;
    bool ok = true;

    quint32 varint() {
        quint32 value = 0;
        for (int shift = 0; shift < 32; shift += 7) {
            if (p == end)
                break;
            const uchar byte = *p++;
            value |= quint32(byte & 0x7F) << shift;
            if (!(byte & 0x80))
                return value;
        }
        ok = false;
        return 0;
    }
    // A count of items that take at least a byte each.
    int count() {
        const quint32 n = varint();
        ok = ok && n <= quint32(end - p);
        return ok ? int(n) : 0;
    }
    qint32 delta() {
        const quint32 v = varint();
        return qint32(v >> 1) ^ -qint32(v & 1);
    }
    QStringList names() {
        QStringList out;
        for (int n = count(); ok && n > 0; --n) {
            const int size = count();
            out << QString::fromUtf8(reinterpret_cast<const char *>(p), size);
            p += size;
        }
        ok = ok && !out.isEmpty();
        return out;
    }
};

} // namespace

Regions::Regions(QString filePath) : m_path(std::move(filePath)) {}

bool Regions::ensureLoaded() {
    std::call_once(m_once, [this] { m_valid = load(); });
    return m_valid;
}

bool Regions::load() {
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly) || file.read(4) != "CRG1")
        return false;
    const QByteArray raw = qUncompress(file.readAll());
    Reader in{reinterpret_cast<const uchar *>(raw.constData()),
              reinterpret_cast<const uchar *>(raw.constData()) + raw.size()};

    const auto addRegion = [&](int country) {
        Region region;
        const QStringList names = in.names();
        region.name = names.value(0);
        region.country = country;
        for (const QString &name : names)
            region.searchNames << folded(name);
        m_regions.push_back(std::move(region));
    };
    m_countryCount = in.count();
    for (int i = 0; in.ok && i < m_countryCount; ++i)
        addRegion(-1);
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
    if (!in.ok || total > size_t(in.end - in.p))
        return false;

    m_points.resize(total);
    qint64 at = 0;
    for (Point &point : m_points) {
        at += in.delta();
        if (std::abs(at) > 180 * kUnitsPerDegree)
            return false;
        point.x = qint32(at);
    }
    at = 0;
    for (Point &point : m_points) {
        at += in.delta();
        if (std::abs(at) > 90 * kUnitsPerDegree)
            return false;
        point.y = qint32(at);
    }
    if (!in.ok || m_rings.empty())
        return false;

    for (int r = 0; r < int(m_rings.size()); ++r) {
        Ring &ring = m_rings[size_t(r)];
        const auto begin = m_points.cbegin() + ring.first, end = m_points.cbegin() + ring.end;
        const auto [west, east] = std::minmax_element(begin, end, [](Point a, Point b) { return a.x < b.x; });
        const auto [south, north] = std::minmax_element(begin, end, [](Point a, Point b) { return a.y < b.y; });
        ring.west = west->x;
        ring.east = east->x;
        ring.south = south->y;
        ring.north = north->y;
        const auto degrees = [](int units) { return double(units) / kUnitsPerDegree; };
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
    bool inside = false;
    Point a = m_points[size_t(ring.end) - 1];
    for (int i = ring.first; i < ring.end; ++i) {
        const Point b = m_points[size_t(i)];
        // Half-open, and computed the same way in both directions, so that a point on a
        // border two states share is in exactly one of them.
        if ((a.y > y) != (b.y > y)) {
            const Point low = a.y < b.y ? a : b, high = a.y < b.y ? b : a;
            if (x < low.x + (y - low.y) * (high.x - low.x) / double(high.y - low.y))
                inside = !inside;
        }
        a = b;
    }
    return inside;
}

int Regions::stateAt(double lat, double lon) const {
    const double x = lon * kUnitsPerDegree, y = lat * kUnitsPerDegree;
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
    const double kmPerUnitY = kKmPerDegree / kUnitsPerDegree;
    const double kmPerUnitX = kmPerUnitY * std::cos(lat * kPi / 180.0);
    const double dLat = kCoastKm / kKmPerDegree;
    const double dLon = lonDegrees(kCoastKm, std::abs(lat) + dLat);
    double best = kCoastKm * kCoastKm;
    int state = -1;
    for (const double turn : {0.0, -360.0, 360.0}) {
        const double west = lon + turn - dLon, east = lon + turn + dLon;
        if (east < -180.0 || west > 180.0)
            continue;
        const double x = (lon + turn) * kUnitsPerDegree, y = lat * kUnitsPerDegree;
        for (int row = cellRow(lat - dLat); row <= cellRow(lat + dLat); ++row) {
            for (int column = cellColumn(west); column <= cellColumn(east); ++column) {
                visitCell(row * 360 + column, [&](const Ring &ring) {
                    const double offX = std::max({0.0, ring.west - x, x - ring.east}) * kmPerUnitX;
                    const double offY = std::max({0.0, ring.south - y, y - ring.north}) * kmPerUnitY;
                    if (offX * offX + offY * offY >= best)
                        return;
                    const Point last = m_points[size_t(ring.end) - 1];
                    double ax = (last.x - x) * kmPerUnitX, ay = (last.y - y) * kmPerUnitY;
                    for (int i = ring.first; i < ring.end; ++i) {
                        const Point point = m_points[size_t(i)];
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
    return id >= 0 && (location.country == id || location.state == id);
}

QVector<int> Regions::find(const QString &name) {
    const QString wanted = folded(name);
    if (wanted.isEmpty() || !ensureLoaded())
        return {};
    // In file order: countries, then states by size. A display name beats another name.
    const auto matches = [this](const QString &text, int begin, int end) {
        QVector<int> shown, other;
        for (int id = begin; id < end; ++id) {
            const int at = int(m_regions[size_t(id)].searchNames.indexOf(text));
            if (at >= 0)
                (at == 0 ? shown : other) << id;
        }
        return shown + other;
    };
    const int all = int(m_regions.size());
    const QVector<int> found = matches(wanted, 0, m_countryCount) + matches(wanted, m_countryCount, all);
    const qsizetype comma = wanted.lastIndexOf(QLatin1Char(','));
    if (!found.isEmpty() || comma < 0)
        return found;
    const QVector<int> countries = matches(wanted.mid(comma + 1).trimmed(), 0, m_countryCount);
    QVector<int> states = matches(wanted.left(comma).trimmed(), m_countryCount, all);
    states.removeIf([&](int id) { return !countries.contains(m_regions[size_t(id)].country); });
    return states;
}

QVector<Regions::Box> Regions::boxes(int id) {
    if (id < 0 || id >= count())
        return {};
    // One for each side of Greenwich, so that a country across the antimeridian (Fiji,
    // Russia, the United States) doesn't get a box around the whole world.
    QVector<Box> out;
    for (const bool eastern : {false, true}) {
        int west = 180 * kUnitsPerDegree, south = 90 * kUnitsPerDegree, east = -west, north = -south;
        for (const Ring &ring : m_rings) {
            if ((ring.state != id && m_regions[size_t(ring.state)].country != id)
                || (ring.west + ring.east >= 0) != eastern)
                continue;
            west = std::min(west, ring.west);
            south = std::min(south, ring.south);
            east = std::max(east, ring.east);
            north = std::max(north, ring.north);
        }
        if (west > east)
            continue;
        Box box{double(south) / kUnitsPerDegree, double(west) / kUnitsPerDegree,
                double(north) / kUnitsPerDegree, double(east) / kUnitsPerDegree};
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
