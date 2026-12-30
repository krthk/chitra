// What the map, Regions and Places share: how a place's name is compared, how far apart two
// points are, and how the outline files are read.

#pragma once

#include <QString>
#include <QStringList>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <vector>

#include "namefold.h"

namespace chitra {

constexpr double kEarthRadiusKm = 6371.0;

inline double haversineKm(double lat1, double lon1, double lat2, double lon2) {
    constexpr double rad = 3.14159265358979323846 / 180.0;
    const double a = std::pow(std::sin((lat2 - lat1) * rad / 2), 2)
        + std::cos(lat1 * rad) * std::cos(lat2 * rad) * std::pow(std::sin((lon2 - lon1) * rad / 2), 2);
    return 2 * kEarthRadiusKm * std::asin(std::min(1.0, std::sqrt(a)));
}

// A town of the offline map: its point, and how far it reaches from there, to its edge.
struct MapTown {
    QString name;
    double lat = 0;
    double lon = 0;
    double reachKm = 0;

    // How far a place is from its edge; less than 0 inside.
    double kmTo(double toLat, double toLon) const { return haversineKm(lat, lon, toLat, toLon) - reachKm; }
    bool operator==(const MapTown &o) const { return lat == o.lat && lon == o.lon && name == o.name; }
};

// How a typed name can match a place's. Never as letters inside it: "LA" isn't Laos.
enum class PlaceMatch {
    Whole,
    Beginning, // its first word or more, the last of them perhaps unfinished: "Rio", "United Sta"
};

// Both are placeKey()s.
inline bool matchesPlace(const QString &name, const QString &wanted, PlaceMatch match) {
    if (match == PlaceMatch::Whole)
        return !wanted.isEmpty() && name == wanted;
    if (wanted.size() < 3 || name.size() <= wanted.size() || !name.startsWith(wanted))
        return false;
    const auto endsWord = [](QChar ch) { return !ch.isLetterOrNumber(); };
    return endsWord(name.at(wanted.size())) || std::any_of(wanted.cbegin(), wanted.cend(), endsWord);
}

// Outlines are in 1/1000 degree.
constexpr int kOutlineUnits = 1000;
struct OutlinePoint {
    qint32 x = 0, y = 0;
};

// The ring of points first..end-1, which isn't closed.
struct OutlineRing {
    int first = 0, end = 0;
    int west = 0, south = 0, east = 0, north = 0;

    bool holds(const std::vector<OutlinePoint> &points, double x, double y) const;
};

inline bool OutlineRing::holds(const std::vector<OutlinePoint> &points, double x, double y) const {
    if (x < west || x > east || y < south || y > north)
        return false;
    bool inside = false;
    OutlinePoint a = points[size_t(end) - 1];
    for (int i = first; i < end; ++i) {
        const OutlinePoint b = points[size_t(i)];
        // Half-open, and computed the same way in both directions, so that a point on a
        // border two states share is in exactly one of them.
        if ((a.y > y) != (b.y > y)) {
            const OutlinePoint low = a.y < b.y ? a : b, high = a.y < b.y ? b : a;
            if (x < low.x + (y - low.y) * (high.x - low.x) / double(high.y - low.y))
                inside = !inside;
        }
        a = b;
    }
    return inside;
}

// Bounds-checked reader: any overrun clears ok and yields zeros.
struct PlaceReader {
    const uchar *p;
    const uchar *end;
    bool ok = true;

    explicit PlaceReader(const QByteArray &raw)
        : p(reinterpret_cast<const uchar *>(raw.constData())), end(p + raw.size()) {}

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
    // Every x, then every y, each a delta from the one before, in steps of so many units.
    bool points(std::vector<OutlinePoint> *out, size_t total, int step = 1) {
        if (!ok || total > size_t(end - p))
            return false;
        out->resize(total);
        const auto axis = [&](qint32 OutlinePoint::*member, int degrees) {
            qint64 at = 0;
            for (OutlinePoint &point : *out) {
                at += qint64(delta()) * step;
                if (std::abs(at) > degrees * kOutlineUnits)
                    return false;
                point.*member = qint32(at);
            }
            return true;
        };
        return axis(&OutlinePoint::x, 180) && axis(&OutlinePoint::y, 90) && ok;
    }
    // How many points each ring has, then those points.
    template <typename Ring> bool rings(std::vector<Ring> *rings, std::vector<OutlinePoint> *out, int step = 1) {
        size_t total = 0;
        for (Ring &ring : *rings) {
            ring.first = int(total);
            const int size = count();
            if (size < 3)
                return false;
            total += size_t(size);
            ring.end = int(total);
        }
        if (rings->empty() || !points(out, total, step))
            return false;
        for (Ring &ring : *rings) {
            const auto begin = out->cbegin() + ring.first, end = out->cbegin() + ring.end;
            const auto [west, east] = std::minmax_element(begin, end, [](OutlinePoint a, OutlinePoint b) { return a.x < b.x; });
            const auto [south, north] = std::minmax_element(begin, end, [](OutlinePoint a, OutlinePoint b) { return a.y < b.y; });
            ring.west = west->x;
            ring.east = east->x;
            ring.south = south->y;
            ring.north = north->y;
        }
        return true;
    }
};

} // namespace chitra
