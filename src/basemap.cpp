#include "basemap.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontMetricsF>
#include <QPainter>
#include <QPainterPath>
#include <QPen>
#include <QStandardPaths>
#include <QTransform>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace chitra {

namespace {

constexpr quint16 kSupportedVersion = 1;
constexpr int kMaxLabelZoom = 15;
constexpr double kWorldScale = 4294967296.0; // 2^32

struct Palette {
    QColor ocean;
    QColor land;
    QColor coastline;
    QColor urban;
    QColor lake;
    QColor lakeStroke;
    QColor river;
    QColor roadMajor;
    QColor roadMinor;
    QColor stateBorder;
    QColor countryBorder;
    QColor countryLabel;
    QColor stateLabel;
    QColor cityMajorLabel;
    QColor cityMinorLabel;
    QColor cityDot;
    QColor cityDotRing;
    QColor labelHalo;
};

Palette paletteForStyle(const QString &style) {
    if (style == QLatin1String("light")) {
        return Palette{
            QColor(QStringLiteral("#D8E5F0")), // ocean (matches MapView.qml)
            QColor(QStringLiteral("#F2F0EB")), // land
            QColor(QStringLiteral("#B6C7D6")), // coastline
            QColor(QStringLiteral("#E5E2DA")), // urban
            QColor(QStringLiteral("#D8E5F0")), // lake
            QColor(QStringLiteral("#B6C7D6")), // lakeStroke
            QColor(QStringLiteral("#B7D1E6")), // river
            QColor(QStringLiteral("#CEC6B8")), // roadMajor
            QColor(QStringLiteral("#DDD7CC")), // roadMinor
            QColor(QStringLiteral("#CBD1D8")), // stateBorder
            QColor(QStringLiteral("#9AA7B5")), // countryBorder
            QColor(QStringLiteral("#4F5D6B")), // countryLabel
            QColor(QStringLiteral("#6E7B88")), // stateLabel
            QColor(QStringLiteral("#252F3A")), // cityMajorLabel
            QColor(QStringLiteral("#48535F")), // cityMinorLabel
            QColor(QStringLiteral("#465361")), // cityDot
            QColor(QStringLiteral("#F2F0EB")), // cityDotRing
            QColor(242, 240, 235, 224),        // labelHalo
        };
    }
    return Palette{
        QColor(QStringLiteral("#121C26")), // ocean (matches MapView.qml)
        QColor(QStringLiteral("#1E252D")), // land
        QColor(QStringLiteral("#2E3B49")), // coastline
        QColor(QStringLiteral("#26303B")), // urban
        QColor(QStringLiteral("#14212D")), // lake
        QColor(QStringLiteral("#293746")), // lakeStroke
        QColor(QStringLiteral("#1B3145")), // river
        QColor(QStringLiteral("#3D4B5B")), // roadMajor
        QColor(QStringLiteral("#2F3B48")), // roadMinor
        QColor(QStringLiteral("#334150")), // stateBorder
        QColor(QStringLiteral("#4F6277")), // countryBorder
        QColor(QStringLiteral("#96AABB")), // countryLabel
        QColor(QStringLiteral("#728598")), // stateLabel
        QColor(QStringLiteral("#CDD9E5")), // cityMajorLabel
        QColor(QStringLiteral("#9DB0C3")), // cityMinorLabel
        QColor(QStringLiteral("#A6BCD1")), // cityDot
        QColor(QStringLiteral("#1E252D")), // cityDotRing
        QColor(30, 37, 45, 224),           // labelHalo
    };
}

quint16 readU16LE(const uchar *p) {
    return quint16(p[0]) | (quint16(p[1]) << 8);
}

quint32 readU32LE(const uchar *p) {
    return quint32(p[0])
        | (quint32(p[1]) << 8)
        | (quint32(p[2]) << 16)
        | (quint32(p[3]) << 24);
}

bool readVarint(const uchar *&p, const uchar *end, quint64 &out) {
    out = 0;
    unsigned shift = 0;
    while (p < end && shift < 64) {
        const quint8 b = *p++;
        out |= quint64(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0)
            return true;
        shift += 7;
    }
    return false;
}

qint64 unzigzag(quint64 v) {
    return qint64((v >> 1) ^ (~(v & 1ULL) + 1ULL));
}

int labelFontPx(quint8 kind, quint8 sizeClass) {
    switch (kind) {
    case Basemap::LabelCountry:
        return sizeClass == 0 ? 13 : (sizeClass == 1 ? 12 : 11);
    case Basemap::LabelState:
        return 11;
    case Basemap::LabelCity:
        return sizeClass == 0 ? 13 : (sizeClass == 1 ? 12 : 11);
    default:
        return 11;
    }
}

void drawHaloText(QPainter &painter, const QFont &font, const QPointF &baselinePos,
                  const QString &text, const QColor &fill, const QColor &halo) {
    QPainterPath path;
    path.addText(baselinePos, font, text);
    QPen haloPen(halo, 3.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
    painter.setPen(haloPen);
    painter.setBrush(Qt::NoBrush);
    painter.drawPath(path);
    painter.setPen(Qt::NoPen);
    painter.setBrush(fill);
    painter.drawPath(path);
}

} // namespace

Basemap::Basemap(QString filePath)
    : m_configuredPath(std::move(filePath)),
      m_tileCache(kDecodedTileCacheBytes) {}

Basemap::~Basemap() = default;

QString Basemap::filePath() const {
    QMutexLocker locker(&m_mutex);
    return !m_filePath.isEmpty() ? m_filePath : m_configuredPath;
}

QString Basemap::findBasemapFile(const QString &appDir) {
    if (qEnvironmentVariableIsSet("CHITRA_BASEMAP_PATH")) {
        const QString envPath = qEnvironmentVariable("CHITRA_BASEMAP_PATH").trimmed();
        if (envPath.isEmpty())
            return QString();
        const QFileInfo info(envPath);
        return info.isFile() ? info.absoluteFilePath() : QString();
    }

    const QString baseDir = !appDir.isEmpty() ? appDir : QCoreApplication::applicationDirPath();
    QStringList candidates;
    if (!baseDir.isEmpty()) {
        candidates << QDir(baseDir).filePath(QStringLiteral("../share/chitra/basemap/world.cbm"))
                   << QDir(baseDir).filePath(QStringLiteral("../stage/share/chitra/basemap/world.cbm"))
                   << QDir(baseDir).filePath(QStringLiteral("../share/basemap/world.cbm"))
                   << QDir(baseDir).filePath(QStringLiteral("../../share/basemap/world.cbm"))
                   << QDir(baseDir).filePath(QStringLiteral("share/basemap/world.cbm"));
    }
    for (const QString &path : candidates) {
        const QFileInfo info(path);
        if (info.isFile())
            return info.absoluteFilePath();
    }

    const QString stdPath = QStandardPaths::locate(
        QStandardPaths::GenericDataLocation, QStringLiteral("chitra/basemap/world.cbm"));
    if (!stdPath.isEmpty())
        return stdPath;

    const QFileInfo usrInfo(QStringLiteral("/usr/share/chitra/basemap/world.cbm"));
    if (usrInfo.isFile())
        return usrInfo.absoluteFilePath();

    const QString embedded = QStringLiteral(":/basemap/world.cbm");
    if (QFile::exists(embedded))
        return embedded;

    return QString();
}

bool Basemap::isValid() const {
    QMutexLocker locker(&m_mutex);
    return m_valid;
}

bool Basemap::ensureLoaded() {
    QMutexLocker locker(&m_mutex);
    if (m_loadAttempted)
        return m_valid;
    m_loadAttempted = true;
    m_valid = loadLocked();
    if (!m_valid) {
        m_levels.clear();
        m_labels.clear();
    }
    return m_valid;
}

void Basemap::clearCache() {
    QMutexLocker locker(&m_mutex);
    m_tileCache.clear();
}

void Basemap::unload() {
    QMutexLocker locker(&m_mutex);
    m_tileCache.clear();
    m_levels.clear();
    m_levels.squeeze();
    m_labels.clear();
    m_labels.squeeze();
    m_loadAttempted = false;
    m_valid = false;
}

bool Basemap::loadLocked() {
    m_filePath = !m_configuredPath.isEmpty() ? m_configuredPath : findBasemapFile();
    if (m_filePath.isEmpty())
        return false;

    QFile f(m_filePath);
    if (!f.open(QIODevice::ReadOnly))
        return false;

    const qint64 fileSize = f.size();
    if (fileSize < 17)
        return false;

    const QByteArray fixedHdr = f.read(9);
    if (fixedHdr.size() != 9 || std::memcmp(fixedHdr.constData(), "CBM1", 4) != 0)
        return false;

    const auto *h = reinterpret_cast<const uchar *>(fixedHdr.constData());
    const quint16 version = readU16LE(h + 4);
    const quint8 extentShift = h[6];
    const quint8 bufferShift = h[7];
    const quint8 levelCount = h[8];

    if (version != kSupportedVersion || extentShift < 8 || extentShift > 15
        || bufferShift > extentShift || levelCount == 0 || levelCount > 16)
        return false;

    m_extent = 1 << extentShift;
    m_buffer = 1 << bufferShift;

    const QByteArray levelsAndLabels = f.read(qint64(levelCount) + 8);
    if (levelsAndLabels.size() != qint64(levelCount) + 8)
        return false;

    const auto *lp = reinterpret_cast<const uchar *>(levelsAndLabels.constData());
    m_levels.clear();
    m_levels.resize(levelCount);
    int prevZoom = -1;
    for (int i = 0; i < levelCount; ++i) {
        const int z = lp[i];
        if (z <= prevZoom || z > 18)
            return false;
        prevZoom = z;
        m_levels[i].zoom = z;
    }

    const quint32 labelOffset = readU32LE(lp + levelCount);
    const quint32 labelLength = readU32LE(lp + levelCount + 4);
    if (quint64(labelOffset) + quint64(labelLength) > quint64(fileSize))
        return false;

    for (int i = 0; i < levelCount; ++i) {
        uchar countBuf[4];
        if (f.read(reinterpret_cast<char *>(countBuf), 4) != 4)
            return false;
        const quint32 tileCount = readU32LE(countBuf);
        if (tileCount > 200000U)
            return false;
        const qint64 bytesNeeded = qint64(tileCount) * 12;
        if (f.pos() + bytesNeeded > fileSize)
            return false;
        const QByteArray idxBuf = f.read(bytesNeeded);
        if (idxBuf.size() != bytesNeeded)
            return false;

        auto &tiles = m_levels[i].tiles;
        tiles.resize(int(tileCount));
        const auto *tp = reinterpret_cast<const uchar *>(idxBuf.constData());
        quint32 prevKey = 0;
        for (quint32 j = 0; j < tileCount; ++j) {
            const quint32 key = readU32LE(tp + j * 12);
            const quint32 off = readU32LE(tp + j * 12 + 4);
            const quint32 len = readU32LE(tp + j * 12 + 8);
            if ((j > 0 && key <= prevKey) || quint64(off) + quint64(len) > quint64(fileSize))
                return false;
            prevKey = key;
            tiles[int(j)] = TileEntry{key, off, len};
        }
    }

    m_labels.clear();
    if (labelLength > 0) {
        if (!f.seek(labelOffset))
            return false;
        const QByteArray compressed = f.read(labelLength);
        if (compressed.size() != qint64(labelLength))
            return false;
        const QByteArray raw = qUncompress(compressed);
        if (raw.isEmpty())
            return false;

        const auto *p = reinterpret_cast<const uchar *>(raw.constData());
        const auto *end = p + raw.size();
        while (p < end) {
            if (end - p < 13)
                return false;
            Label lbl;
            lbl.kind = p[0];
            lbl.sizeClass = p[1];
            lbl.zoomMask = readU16LE(p + 2);
            lbl.worldX = readU32LE(p + 4);
            lbl.worldY = readU32LE(p + 8);
            const quint8 nameLen = p[12];
            p += 13;
            if (end - p < nameLen)
                return false;
            lbl.name = QString::fromUtf8(reinterpret_cast<const char *>(p), nameLen);
            p += nameLen;
            m_labels.push_back(std::move(lbl));
        }

        std::sort(m_labels.begin(), m_labels.end(), [](const Label &a, const Label &b) {
            return a.worldX < b.worldX;
        });
    }

    return true;
}

std::shared_ptr<Basemap::DecodedTile> Basemap::decodeTileBlob(const QByteArray &raw) {
    auto tile = std::make_shared<DecodedTile>();
    const auto *p = reinterpret_cast<const uchar *>(raw.constData());
    const auto *end = p + raw.size();
    qint64 bytes = sizeof(DecodedTile);

    while (p < end) {
        if (end - p < 3)
            return nullptr;
        Feature feat;
        feat.layer = p[0];
        feat.minZoomTenths = p[1];
        feat.kind = p[2];
        p += 3;

        quint64 partCount = 0;
        if (!readVarint(p, end, partCount) || partCount > 100000ULL)
            return nullptr;

        feat.parts.reserve(int(partCount));
        qint16 minX = 32767, minY = 32767, maxX = -32768, maxY = -32768;
        bool hasPts = false;

        for (quint64 pi = 0; pi < partCount; ++pi) {
            quint64 ptCount = 0;
            if (!readVarint(p, end, ptCount) || ptCount > 500000ULL)
                return nullptr;
            QVector<QPointF> pts;
            pts.reserve(int(ptCount));
            qint64 cx = 0;
            qint64 cy = 0;
            for (quint64 qi = 0; qi < ptCount; ++qi) {
                quint64 dx = 0, dy = 0;
                if (!readVarint(p, end, dx) || !readVarint(p, end, dy))
                    return nullptr;
                cx += unzigzag(dx);
                cy += unzigzag(dy);
                const auto ix = qint16(std::clamp<qint64>(cx, -32768, 32767));
                const auto iy = qint16(std::clamp<qint64>(cy, -32768, 32767));
                minX = std::min(minX, ix);
                minY = std::min(minY, iy);
                maxX = std::max(maxX, ix);
                maxY = std::max(maxY, iy);
                hasPts = true;
                pts.push_back(QPointF(double(cx), double(cy)));
            }
            bytes += qint64(pts.size()) * sizeof(QPointF) + 32;
            feat.parts.push_back(std::move(pts));
        }

        if (hasPts) {
            feat.minX = minX;
            feat.minY = minY;
            feat.maxX = maxX;
            feat.maxY = maxY;
            bytes += sizeof(Feature);
            tile->features.push_back(std::move(feat));
        }
    }

    tile->approxBytes = std::max<qint64>(1024, bytes);
    return tile;
}

std::shared_ptr<const Basemap::DecodedTile> Basemap::loadSourceTile(int levelIdx, int srcX, int srcY) {
    const quint32 tileKey = quint32(srcX) | (quint32(srcY) << 16);
    const quint64 cacheKey = (quint64(levelIdx) << 32) | quint64(tileKey);

    TileEntry entry{};
    QString path;
    {
        QMutexLocker locker(&m_mutex);
        if (!m_valid || levelIdx < 0 || levelIdx >= m_levels.size())
            return nullptr;
        if (const auto *cached = m_tileCache.object(cacheKey))
            return *cached;

        const auto &tiles = m_levels.at(levelIdx).tiles;
        auto it = std::lower_bound(tiles.begin(), tiles.end(), tileKey,
                                   [](const TileEntry &e, quint32 k) { return e.key < k; });
        if (it == tiles.end() || it->key != tileKey)
            return nullptr; // Ocean-only tile (valid, just no features)
        entry = *it;
        path = m_filePath;
    }

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || !f.seek(entry.offset))
        return nullptr;
    const QByteArray compressed = f.read(entry.length);
    if (compressed.size() != qint64(entry.length))
        return nullptr;

    const QByteArray raw = qUncompress(compressed);
    if (raw.isEmpty())
        return nullptr;

    std::shared_ptr<const DecodedTile> decoded = decodeTileBlob(raw);
    if (!decoded)
        return nullptr;

    {
        QMutexLocker locker(&m_mutex);
        if (m_valid) {
            const int cost = int(std::min<qint64>(decoded->approxBytes, kDecodedTileCacheBytes));
            m_tileCache.insert(cacheKey, new std::shared_ptr<const DecodedTile>(decoded), cost);
        }
    }
    return decoded;
}

QImage Basemap::renderTile(const QString &style, int z, int x, int y, int pixelSize) {
    if (pixelSize <= 0 || z < 0 || z > 19)
        return QImage();
    const int numTiles = 1 << z;
    if (x < 0 || x >= numTiles || y < 0 || y >= numTiles)
        return QImage();
    if (!ensureLoaded())
        return QImage();

    int levelIdx = 0;
    int srcZ = 0;
    int extent = 4096;
    QVector<Label> visibleLabels;

    {
        QMutexLocker locker(&m_mutex);
        if (!m_valid || m_levels.isEmpty())
            return QImage();

        for (int i = 0; i < m_levels.size(); ++i) {
            if (m_levels.at(i).zoom <= z)
                levelIdx = i;
        }
        srcZ = m_levels.at(levelIdx).zoom;
        extent = m_extent;

        // Collect labels whose bounding box can intersect this tile (including
        // horizontal wrap-around at the antimeridian).
        const int labelBit = std::min(z, kMaxLabelZoom);
        const quint16 zoomBit = quint16(1U << labelBit);
        const double invTiles = 1.0 / double(numTiles);
        const double padWorld = (180.0 / 256.0) * invTiles; // 180 logical px around tile
        const double wyMin = std::max(0.0, y * invTiles - padWorld);
        const double wyMax = std::min(1.0, (y + 1) * invTiles + padWorld);
        const double wxMin = x * invTiles - padWorld;
        const double wxMax = (x + 1) * invTiles + padWorld;

        auto collectRange = [&](double lo, double hi) {
            const quint32 uLo = quint32(std::clamp(std::floor(lo * kWorldScale), 0.0, kWorldScale - 1.0));
            const quint32 uHi = quint32(std::clamp(std::ceil(hi * kWorldScale), 0.0, kWorldScale - 1.0));
            const quint32 yLo = quint32(std::clamp(std::floor(wyMin * kWorldScale), 0.0, kWorldScale - 1.0));
            const quint32 yHi = quint32(std::clamp(std::ceil(wyMax * kWorldScale), 0.0, kWorldScale - 1.0));
            auto it = std::lower_bound(m_labels.begin(), m_labels.end(), uLo,
                                       [](const Label &l, quint32 wx) { return l.worldX < wx; });
            for (; it != m_labels.end() && it->worldX <= uHi; ++it) {
                if ((it->zoomMask & zoomBit) && it->worldY >= yLo && it->worldY <= yHi)
                    visibleLabels.push_back(*it);
            }
        };

        if (wxMin < 0.0) {
            collectRange(0.0, std::min(1.0, wxMax));
            collectRange(std::max(0.0, wxMin + 1.0), 1.0);
        } else if (wxMax > 1.0) {
            collectRange(std::max(0.0, wxMin), 1.0);
            collectRange(0.0, std::min(1.0, wxMax - 1.0));
        } else {
            collectRange(wxMin, wxMax);
        }
    }

    const int dz = std::max(0, z - srcZ);
    const int srcX = x >> dz;
    const int srcY = y >> dz;
    const std::shared_ptr<const DecodedTile> srcTile = loadSourceTile(levelIdx, srcX, srcY);

    const Palette pal = paletteForStyle(style);
    QImage img(pixelSize, pixelSize, QImage::Format_RGB32);
    img.fill(pal.ocean);

    QPainter painter(&img);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);

    const double dpr = double(pixelSize) / 256.0;

    if (srcTile && !srcTile->features.isEmpty()) {
        const double subSpan = double(extent) / double(1 << dz);
        const double subX0 = double(x - (srcX << dz)) * subSpan;
        const double subY0 = double(y - (srcY << dz)) * subSpan;
        const double scale = double(pixelSize) / subSpan;
        const double cullPad = subSpan * 0.08;
        const double cullMinX = subX0 - cullPad;
        const double cullMaxX = subX0 + subSpan + cullPad;
        const double cullMinY = subY0 - cullPad;
        const double cullMaxY = subY0 + subSpan + cullPad;

        QTransform xf;
        xf.scale(scale, scale);
        xf.translate(-subX0, -subY0);
        painter.setTransform(xf);

        const int maxMzTenths = z * 10 + 9;

        auto makePen = [dpr](const QColor &color, double logicalWidth, Qt::PenStyle ps = Qt::SolidLine) {
            QPen pen(color, logicalWidth * dpr, ps, Qt::RoundCap, Qt::RoundJoin);
            pen.setCosmetic(true);
            return pen;
        };

        const QPen coastPen = makePen(pal.coastline, z >= 5 ? 0.9 : 0.7);
        const QPen lakePen = makePen(pal.lakeStroke, 0.7);
        const QPen riverPen = makePen(pal.river, z >= 7 ? 1.1 : 0.75);
        const QPen roadMajorPen = makePen(pal.roadMajor, z >= 9 ? 1.5 : (z >= 7 ? 1.15 : 0.85));
        const QPen roadMinorPen = makePen(pal.roadMinor, z >= 9 ? 1.0 : 0.7);
        QPen statePen = makePen(pal.stateBorder, z >= 6 ? 0.85 : 0.65);
        statePen.setDashPattern({3.0, 3.0});
        const QPen countryPen = makePen(pal.countryBorder, z >= 5 ? 1.25 : 0.9);
        QPen countryDisputedPen = makePen(pal.countryBorder, z >= 5 ? 1.1 : 0.8);
        countryDisputedPen.setDashPattern({4.0, 3.0});

        // Features in each tile are pre-sorted by layer (land, urban, lake, river, road, state, country).
        for (const Feature &feat : srcTile->features) {
            if (int(feat.minZoomTenths) > maxMzTenths)
                continue;
            if (feat.maxX < cullMinX || feat.minX > cullMaxX
                || feat.maxY < cullMinY || feat.minY > cullMaxY)
                continue;

            const bool isPolygon = (feat.layer == LayerLand || feat.layer == LayerUrban || feat.layer == LayerLake);
            QPainterPath path;
            path.setFillRule(Qt::OddEvenFill);
            for (const auto &pts : feat.parts) {
                if (pts.size() < 2)
                    continue;
                path.moveTo(pts.at(0));
                for (int i = 1; i < pts.size(); ++i)
                    path.lineTo(pts.at(i));
                if (isPolygon)
                    path.closeSubpath();
            }
            if (path.isEmpty())
                continue;

            switch (feat.layer) {
            case LayerLand:
                painter.setPen(coastPen);
                painter.setBrush(pal.land);
                painter.drawPath(path);
                break;
            case LayerUrban:
                painter.setPen(Qt::NoPen);
                painter.setBrush(pal.urban);
                painter.drawPath(path);
                break;
            case LayerLake:
                painter.setPen(lakePen);
                painter.setBrush(pal.lake);
                painter.drawPath(path);
                break;
            case LayerRiver:
                painter.setBrush(Qt::NoBrush);
                painter.setPen(riverPen);
                painter.drawPath(path);
                break;
            case LayerRoad:
                painter.setBrush(Qt::NoBrush);
                painter.setPen(feat.kind == 0 ? roadMajorPen : roadMinorPen);
                painter.drawPath(path);
                break;
            case LayerState:
                painter.setBrush(Qt::NoBrush);
                painter.setPen(statePen);
                painter.drawPath(path);
                break;
            case LayerCountry:
                painter.setBrush(Qt::NoBrush);
                painter.setPen(feat.kind == 0 ? countryPen : countryDisputedPen);
                painter.drawPath(path);
                break;
            default:
                break;
            }
        }
    }

    // Draw labels in logical 256x256 tile space scaled by DPR.
    if (!visibleLabels.isEmpty()) {
        painter.resetTransform();
        painter.scale(dpr, dpr);

        const double worldPx = 256.0 * double(numTiles);
        const double tileOriginX = double(x) * 256.0;
        const double tileOriginY = double(y) * 256.0;

        // Draw countries first, then states, then cities on top.
        std::stable_sort(visibleLabels.begin(), visibleLabels.end(),
                         [](const Label &a, const Label &b) { return a.kind < b.kind; });

        for (const Label &lbl : visibleLabels) {
            const double wx = double(lbl.worldX) / kWorldScale;
            const double wy = double(lbl.worldY) / kWorldScale;
            double lx = wx * worldPx - tileOriginX;
            const double ly = wy * worldPx - tileOriginY;

            // Handle antimeridian wrap so labels near +/-180 deg render on both sides.
            if (lx < -200.0)
                lx += worldPx;
            else if (lx > 256.0 + 200.0)
                lx -= worldPx;
            if (lx < -200.0 || lx > 256.0 + 200.0 || ly < -48.0 || ly > 256.0 + 48.0)
                continue;

            QFont font;
            font.setStyleHint(QFont::SansSerif);
            const int px = labelFontPx(lbl.kind, lbl.sizeClass);
            font.setPixelSize(px);

            QString display = lbl.name;
            QColor color = pal.cityMinorLabel;

            if (lbl.kind == LabelCountry) {
                display = display.toUpper();
                font.setWeight(QFont::DemiBold);
                font.setLetterSpacing(QFont::AbsoluteSpacing, 1.0);
                color = pal.countryLabel;
            } else if (lbl.kind == LabelState) {
                display = display.toUpper();
                font.setWeight(QFont::Medium);
                font.setLetterSpacing(QFont::AbsoluteSpacing, 0.7);
                color = pal.stateLabel;
            } else {
                font.setWeight(lbl.sizeClass == 0 ? QFont::DemiBold : QFont::Normal);
                color = (lbl.sizeClass == 0) ? pal.cityMajorLabel : pal.cityMinorLabel;
            }

            const QFontMetricsF fm(font);
            const double textW = fm.horizontalAdvance(display);

            if (lbl.kind == LabelCity) {
                const double r = (lbl.sizeClass == 0) ? 2.4 : 1.8;
                painter.setPen(QPen(pal.cityDotRing, 1.2));
                painter.setBrush(pal.cityDot);
                painter.drawEllipse(QPointF(lx, ly), r, r);

                const QPointF baseline(lx - textW * 0.5, ly - r - 3.5);
                drawHaloText(painter, font, baseline, display, color, pal.labelHalo);
            } else {
                const QPointF baseline(lx - textW * 0.5, ly + fm.ascent() * 0.35);
                drawHaloText(painter, font, baseline, display, color, pal.labelHalo);
            }
        }
    }

    painter.end();
    return img;
}

} // namespace chitra
