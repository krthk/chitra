#include "basemap.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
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

constexpr quint16 kSupportedVersion = 2;
constexpr int kMaxLabelZoom = 15;
constexpr double kWorldScale = 4294967296.0; // 2^32
constexpr double kPi = 3.14159265358979323846;

struct Palette {
    QColor ocean;       // shallow coastal shelf
    QColor bathy200;    // 200 m
    QColor bathy2000;   // 2000 m
    QColor bathy4000;   // 4000 m abyss
    QColor land;
    QColor glacier;
    QColor coastline;
    QColor urban;
    QColor lake;
    QColor lakeStroke;
    QColor river;
    QColor roadMajor;
    QColor roadMinor;
    QColor stateBorder;
    QColor countryBorder;
    double reliefStrength = 0.0;
};

Palette paletteForStyle(const QString &style) {
    if (style == QLatin1String("light")) {
        return Palette{
            QColor(QStringLiteral("#D4E3F0")), // ocean shelf
            QColor(QStringLiteral("#CBDCED")), // 200 m
            QColor(QStringLiteral("#C2D6E8")), // 2000 m
            QColor(QStringLiteral("#B9CFE3")), // 4000 m
            QColor(QStringLiteral("#F2F0EB")), // land
            QColor(QStringLiteral("#F9FBFD")), // glacier
            QColor(QStringLiteral("#AEC0D1")), // coastline
            QColor(QStringLiteral("#E5E2DA")), // urban
            QColor(QStringLiteral("#CCDCEA")), // lake
            QColor(QStringLiteral("#AEC0D1")), // lakeStroke
            QColor(QStringLiteral("#AECBE3")), // river
            QColor(QStringLiteral("#D2C9BB")), // roadMajor
            QColor(QStringLiteral("#E0DACE")), // roadMinor
            QColor(QStringLiteral("#C5CDD6")), // stateBorder
            QColor(QStringLiteral("#92A0AF")), // countryBorder
            0.30,                              // reliefStrength
        };
    }
    // Refined dark cartography: clear continent-vs-ocean separation (dL* ~9)
    // with subtle bathymetry depth and subdued state lines.
    return Palette{
        QColor(QStringLiteral("#132030")), // ocean shelf
        QColor(QStringLiteral("#101B29")), // 200 m
        QColor(QStringLiteral("#0D1622")), // 2000 m
        QColor(QStringLiteral("#0A121C")), // 4000 m
        QColor(QStringLiteral("#232A32")), // land
        QColor(QStringLiteral("#2E3742")), // glacier
        QColor(QStringLiteral("#3B4A5B")), // coastline
        QColor(QStringLiteral("#2C3540")), // urban
        QColor(QStringLiteral("#111D2B")), // lake
        QColor(QStringLiteral("#303F50")), // lakeStroke
        QColor(QStringLiteral("#1D354C")), // river
        QColor(QStringLiteral("#425162")), // roadMajor
        QColor(QStringLiteral("#33404F")), // roadMinor
        QColor(QStringLiteral("#374555")), // stateBorder
        QColor(QStringLiteral("#596E84")), // countryBorder
        0.24,                              // reliefStrength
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

double worldXToLon(double wx) {
    double r = std::fmod(wx, 1.0);
    if (r < 0.0)
        r += 1.0;
    return r * 360.0 - 180.0;
}

double worldYToLat(double wy) {
    const double clamped = std::clamp(wy, 0.0, 1.0);
    const double n = kPi * (1.0 - 2.0 * clamped);
    return std::atan(std::sinh(n)) * 180.0 / kPi;
}

double lonToWorldX(double lon) {
    double r = std::fmod(lon + 180.0, 360.0);
    if (r < 0.0)
        r += 360.0;
    return r / 360.0;
}

double latToWorldY(double lat) {
    const double clamped = std::clamp(lat, -85.05112878, 85.05112878);
    const double s = std::sin(clamped * kPi / 180.0);
    return 0.5 - std::log((1.0 + s) / (1.0 - s)) / (4.0 * kPi);
}

// Converts a grayscale relief image (centered at 128) into a transparent
// highlight/shadow overlay where 128 is fully transparent (preserving flat land color).
QImage reliefToShadingOverlay(const QImage &grayImg) {
    const QImage src = (grayImg.format() == QImage::Format_Grayscale8)
        ? grayImg
        : grayImg.convertToFormat(QImage::Format_Grayscale8);
    QImage out(src.size(), QImage::Format_ARGB32_Premultiplied);
    const int w = src.width();
    const int h = src.height();
    for (int y = 0; y < h; ++y) {
        const uchar *sp = src.constScanLine(y);
        auto *dp = reinterpret_cast<QRgb *>(out.scanLine(y));
        for (int x = 0; x < w; ++x) {
            const int d = int(sp[x]) - 128;
            if (std::abs(d) <= 4) {
                dp[x] = 0;
            } else if (d > 0) {
                const int a = std::min(255, (d - 4) * 2);
                dp[x] = qRgba(a, a, a, a); // premultiplied white highlight
            } else {
                const int a = std::min(255, (-d - 4) * 2);
                dp[x] = qRgba(0, 0, 0, a); // premultiplied black shadow
            }
        }
    }
    return out;
}

} // namespace

Basemap::Basemap(QString filePath)
    : m_configuredPath(std::move(filePath)),
      m_tileCache(kDecodedTileCacheBytes),
      m_reliefCache(kReliefTileCacheBytes) {}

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
    if (!baseDir.isEmpty()) {
        const QDir app(baseDir);
        for (const char *path : {"../share/chitra/basemap/world.cbm",
                                 "../stage/share/chitra/basemap/world.cbm"}) {
            const QFileInfo info(app, QLatin1String(path));
            if (info.isFile())
                return QDir::cleanPath(info.absoluteFilePath());
        }
        QString dir = QDir::cleanPath(app.absolutePath());
        while (!dir.isEmpty()) {
            const QFileInfo info(QDir(dir), QStringLiteral("share/basemap/world.cbm"));
            if (info.isFile())
                return QDir::cleanPath(info.absoluteFilePath());
            const QString parent = QFileInfo(dir).path();
            if (parent == dir)
                break;
            dir = parent;
        }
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
        m_reliefLevels.clear();
        m_labels.clear();
    }
    return m_valid;
}

void Basemap::setWholeFills(bool whole) {
    QMutexLocker locker(&m_mutex);
    m_wholeFills.store(whole);
    m_tileCache.clear();
}

void Basemap::unload() {
    QMutexLocker locker(&m_mutex);
    m_tileCache.clear();
    m_reliefCache.clear();
    m_levels.clear();
    m_levels.squeeze();
    m_reliefLevels.clear();
    m_reliefLevels.squeeze();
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
    if (fileSize < 18)
        return false;

    const QByteArray fixedHdr = f.read(9);
    if (fixedHdr.size() != 9 || std::memcmp(fixedHdr.constData(), "CBM2", 4) != 0)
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

    const QByteArray levelsAndLabels = f.read(qint64(levelCount) + 9);
    if (levelsAndLabels.size() != qint64(levelCount) + 9)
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

    const quint8 reliefLevelCount = lp[levelCount + 8];
    if (reliefLevelCount > 12)
        return false;

    m_reliefLevels.clear();
    if (reliefLevelCount > 0) {
        const QByteArray rLevels = f.read(reliefLevelCount);
        if (rLevels.size() != reliefLevelCount)
            return false;
        m_reliefLevels.resize(reliefLevelCount);
        int prevRZ = -1;
        for (int i = 0; i < reliefLevelCount; ++i) {
            const int rz = uchar(rLevels.at(i));
            if (rz <= prevRZ || rz > 14)
                return false;
            prevRZ = rz;
            m_reliefLevels[i].zoom = rz;
        }
    }

    auto readIndexList = [&](QVector<LevelIndex> &list) -> bool {
        for (int i = 0; i < list.size(); ++i) {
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

            auto &tiles = list[i].tiles;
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
        return true;
    };

    if (!readIndexList(m_levels) || !readIndexList(m_reliefLevels))
        return false;

    m_labels.clear();
    m_labelsDigest.clear();
    if (labelLength > 0) {
        if (!f.seek(labelOffset))
            return false;
        const QByteArray compressed = f.read(labelLength);
        if (compressed.size() != qint64(labelLength))
            return false;
        m_labelsDigest = QCryptographicHash::hash(compressed, QCryptographicHash::Sha256).toHex();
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

std::shared_ptr<Basemap::DecodedTile> Basemap::decodeTileBlob(const QByteArray &raw, bool pieces) {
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

        // A layer's polygons come as one feature: all the land of a tile, say. Drawn as one path, each
        // island costs as much as the whole coast, so a polygon feature is split into pieces that are
        // drawn alone: a ring with the rings inside its bounds. A polygon's holes follow its outer
        // ring in the file; a ring of another polygon that lies inside may share the path too, since
        // the fill is odd-even. Each piece has its own bounds, so a tile skips those outside it.
        // Lines stay whole: where two ends meet, a see-through pen would draw twice.
        const bool polygon = pieces && feat.layer <= LayerLake;
        Feature piece = feat;
        qint16 outerMinX = 0, outerMinY = 0, outerMaxX = 0, outerMaxY = 0;
        const auto finishPiece = [&] {
            if (piece.parts.isEmpty())
                return;
            bytes += sizeof(Feature);
            tile->features.push_back(std::move(piece));
            piece = feat;
        };

        for (quint64 pi = 0; pi < partCount; ++pi) {
            quint64 ptCount = 0;
            if (!readVarint(p, end, ptCount) || ptCount > 500000ULL)
                return nullptr;
            QVector<QPointF> pts;
            pts.reserve(int(ptCount));
            qint64 cx = 0;
            qint64 cy = 0;
            qint16 minX = 32767, minY = 32767, maxX = -32768, maxY = -32768;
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
                pts.push_back(QPointF(double(cx), double(cy)));
            }
            if (pts.isEmpty())
                continue;
            const bool inside = polygon && !piece.parts.isEmpty() && minX >= outerMinX && maxX <= outerMaxX
                && minY >= outerMinY && maxY <= outerMaxY;
            if (piece.parts.isEmpty() || (polygon && !inside)) {
                finishPiece();
                piece.minX = outerMinX = minX;
                piece.minY = outerMinY = minY;
                piece.maxX = outerMaxX = maxX;
                piece.maxY = outerMaxY = maxY;
            } else {
                piece.minX = std::min(piece.minX, minX);
                piece.minY = std::min(piece.minY, minY);
                piece.maxX = std::max(piece.maxX, maxX);
                piece.maxY = std::max(piece.maxY, maxY);
            }
            bytes += qint64(pts.size()) * sizeof(QPointF) + 32;
            piece.parts.push_back(std::move(pts));
        }
        finishPiece();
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
            return nullptr;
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

    std::shared_ptr<const DecodedTile> decoded = decodeTileBlob(raw, !m_wholeFills.load());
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

std::shared_ptr<const QImage> Basemap::loadReliefTile(int reliefLevelIdx, int rx, int ry) {
    const quint32 tileKey = quint32(rx) | (quint32(ry) << 16);
    const quint64 cacheKey = (quint64(reliefLevelIdx) << 32) | quint64(tileKey);

    TileEntry entry{};
    QString path;
    {
        QMutexLocker locker(&m_mutex);
        if (!m_valid || reliefLevelIdx < 0 || reliefLevelIdx >= m_reliefLevels.size())
            return nullptr;
        if (const auto *cached = m_reliefCache.object(cacheKey))
            return *cached;

        const auto &tiles = m_reliefLevels.at(reliefLevelIdx).tiles;
        auto it = std::lower_bound(tiles.begin(), tiles.end(), tileKey,
                                   [](const TileEntry &e, quint32 k) { return e.key < k; });
        if (it == tiles.end() || it->key != tileKey)
            return nullptr;
        entry = *it;
        path = m_filePath;
    }

    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || !f.seek(entry.offset))
        return nullptr;
    const QByteArray jpegBytes = f.read(entry.length);
    if (jpegBytes.size() != qint64(entry.length))
        return nullptr;

    QImage gray;
    if (!gray.loadFromData(jpegBytes, "JPG") || gray.isNull())
        return nullptr;

    auto overlay = std::make_shared<const QImage>(reliefToShadingOverlay(gray));
    {
        QMutexLocker locker(&m_mutex);
        if (m_valid) {
            const int cost = int(std::min<qint64>(overlay->sizeInBytes(), kReliefTileCacheBytes));
            m_reliefCache.insert(cacheKey, new std::shared_ptr<const QImage>(overlay), std::max(1, cost));
        }
    }
    return overlay;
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
    int reliefIdx = -1;
    int reliefZ = 0;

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

        // Fade shaded relief smoothly out by z=8 (resolution is 1:50m)
        if (z <= 7 && !m_reliefLevels.isEmpty()) {
            reliefIdx = 0;
            for (int i = 0; i < m_reliefLevels.size(); ++i) {
                if (m_reliefLevels.at(i).zoom <= z)
                    reliefIdx = i;
            }
            reliefZ = m_reliefLevels.at(reliefIdx).zoom;
        }
    }

    const int dz = std::max(0, z - srcZ);
    const int srcX = x >> dz;
    const int srcY = y >> dz;
    const std::shared_ptr<const DecodedTile> srcTile = loadSourceTile(levelIdx, srcX, srcY);

    std::shared_ptr<const QImage> reliefTile;
    int rdz = 0;
    int rx = 0;
    int ry = 0;
    if (reliefIdx >= 0) {
        rdz = std::max(0, z - reliefZ);
        rx = x >> rdz;
        ry = y >> rdz;
        reliefTile = loadReliefTile(reliefIdx, rx, ry);
    }

    const Palette pal = paletteForStyle(style);
    double reliefOpacity = 0.0;
    if (reliefTile && !reliefTile->isNull())
        reliefOpacity = pal.reliefStrength * (z == 6 ? 0.65 : (z == 7 ? 0.30 : 1.0));
    QImage img(pixelSize, pixelSize, QImage::Format_RGB32);
    img.fill(pal.ocean);

    QPainter painter(&img);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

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

        // The coastline is one path with tens of thousands of vertices. Qt strokes pens up
        // to 1 device px with its hairline rasterizer; anything wider goes through the
        // general stroker, which is two orders of magnitude slower here and made
        // zoomed-out tiles visibly pop in.
        QPen coastPen = makePen(pal.coastline, z >= 5 ? 0.95 : 0.8);
        coastPen.setWidthF(std::min(coastPen.widthF(), 1.0));
        const QPen lakePen = makePen(pal.lakeStroke, 0.7);
        const QPen riverPen = makePen(pal.river, z >= 7 ? 1.05 : 0.75);
        const QPen roadMajorPen = makePen(pal.roadMajor, z >= 9 ? 1.35 : (z >= 7 ? 1.0 : 0.75));
        const QPen roadMinorPen = makePen(pal.roadMinor, z >= 9 ? 0.85 : 0.65);
        // State borders: faint solid below z5, subtle dashed z5+ (clamped to z >= 4 / 3.5+)
        QPen statePen = makePen(pal.stateBorder, z >= 6 ? 0.8 : 0.65);
        if (z >= 5)
            statePen.setDashPattern({3.0, 3.0});
        const QPen countryPen = makePen(pal.countryBorder, z >= 5 ? 1.25 : 0.95);
        QPen countryDisputedPen = makePen(pal.countryBorder, z >= 5 ? 1.05 : 0.8);
        countryDisputedPen.setDashPattern({4.0, 3.0});

        auto buildPath = [](const Feature &feat, bool isPolygon) {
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
            return path;
        };

        // Qt's antialiased fill starts over, on the whole outline, each time a band of rows holds
        // more edges than its small pool: a long coast is walked many times. A big polygon is
        // therefore cut into bands of rows first, each drawn alone. The cuts are on whole rows of the
        // picture, where a row is covered by one band or the other, so they leave no seam.
        constexpr int kBandRows = 32;
        constexpr int kBandMinPoints = 256;
        const int bandCount = (pixelSize + kBandRows - 1) / kBandRows;
        const double bandSpan = double(kBandRows) / scale;
        QVector<QVector<QPointF>> bandPts(bandCount);
        // Adds the polygon's paths to `out`: its outline, or one path per band it reaches. Says which.
        const bool wholeFills = m_wholeFills.load();
        auto bandPaths = [&](const Feature &feat, QVector<QPainterPath> &out) {
            int points = 0;
            for (const auto &pts : feat.parts)
                points += int(pts.size());
            if (wholeFills || points < kBandMinPoints) {
                QPainterPath path = buildPath(feat, true);
                if (!path.isEmpty())
                    out.push_back(std::move(path));
                return false;
            }
            // What lies above or below the picture goes to its first or last band.
            const auto bandOf = [&](double ty) {
                return std::clamp(int(std::floor((ty - subY0) / bandSpan)), 0, bandCount - 1);
            };
            QVector<QPainterPath> paths(bandCount);
            for (const auto &pts : feat.parts) {
                if (pts.size() < 3)
                    continue;
                QPointF prev = pts.last();
                int prevBand = bandOf(prev.y());
                for (const QPointF &pt : pts) {
                    const int band = bandOf(pt.y());
                    while (prevBand != band) {
                        const int next = prevBand + (band > prevBand ? 1 : -1);
                        const double cutY = subY0 + double(std::max(prevBand, next)) * bandSpan;
                        const QPointF cut(prev.x() + (pt.x() - prev.x()) * (cutY - prev.y()) / (pt.y() - prev.y()),
                                          cutY);
                        bandPts[prevBand].push_back(cut);
                        bandPts[next].push_back(cut);
                        prevBand = next;
                    }
                    bandPts[band].push_back(pt);
                    prev = pt;
                }
                for (int b = 0; b < bandCount; ++b) {
                    QVector<QPointF> &ring = bandPts[b];
                    if (ring.size() >= 3) {
                        paths[b].moveTo(ring.at(0));
                        for (int i = 1; i < ring.size(); ++i)
                            paths[b].lineTo(ring.at(i));
                        paths[b].closeSubpath();
                    }
                    ring.clear();
                }
            }
            for (QPainterPath &path : paths) {
                if (!path.isEmpty()) {
                    path.setFillRule(Qt::OddEvenFill);
                    out.push_back(std::move(path));
                }
            }
            return true;
        };

        // Pass 1: Ocean bathymetry bands (0, 1, 2). Their colors are a few levels apart, so
        // smoothing their edges shows nothing, and the fill without it is several times cheaper.
        painter.setRenderHint(QPainter::Antialiasing, false);
        for (const Feature &feat : srcTile->features) {
            if (feat.layer > LayerBathy4000)
                break;
            if (feat.maxX < cullMinX || feat.minX > cullMaxX
                || feat.maxY < cullMinY || feat.minY > cullMaxY)
                continue;
            const QPainterPath path = buildPath(feat, true);
            if (path.isEmpty())
                continue;
            painter.setPen(Qt::NoPen);
            if (feat.layer == LayerBathy200)
                painter.setBrush(pal.bathy200);
            else if (feat.layer == LayerBathy2000)
                painter.setBrush(pal.bathy2000);
            else
                painter.setBrush(pal.bathy4000);
            painter.drawPath(path);
        }
        painter.setRenderHint(QPainter::Antialiasing, true);

        // Pass 2: Land fill
        QVector<QPainterPath> landPaths;
        QVector<QPainterPath> coastPaths;
        painter.setPen(Qt::NoPen);
        painter.setBrush(pal.land);
        for (const Feature &feat : srcTile->features) {
            if (feat.layer != LayerLand)
                continue;
            if (int(feat.minZoomTenths) > maxMzTenths)
                continue;
            if (feat.maxX < cullMinX || feat.minX > cullMaxX
                || feat.maxY < cullMinY || feat.minY > cullMaxY)
                continue;
            const int first = int(landPaths.size());
            const bool banded = bandPaths(feat, landPaths);
            for (int i = first; i < landPaths.size(); ++i)
                painter.drawPath(landPaths.at(i));
            // The coast is the land's own outline, not that of its bands.
            if (banded)
                coastPaths.push_back(buildPath(feat, true));
            else if (first < landPaths.size())
                coastPaths.push_back(landPaths.at(first));
        }

        // Pass 2a: Subtle shaded relief, clipped strictly inside the land. One clip per path the
        // land was filled with: a clip of all of it at once is the whole coast as one path again.
        if (reliefOpacity > 0.01) {
            const double rSpan = double(reliefTile->width()) / double(1 << rdz);
            const QRectF srcRect(double(x - (rx << rdz)) * rSpan, double(y - (ry << rdz)) * rSpan, rSpan, rSpan);
            for (const QPainterPath &path : std::as_const(landPaths)) {
                painter.save();
                painter.setClipPath(path);
                painter.resetTransform();
                painter.setOpacity(reliefOpacity);
                painter.drawImage(QRectF(0, 0, pixelSize, pixelSize), *reliefTile, srcRect);
                painter.restore();
            }
        }

        // Pass 2b: Crisp coastline stroke over land + relief
        painter.setPen(coastPen);
        painter.setBrush(Qt::NoBrush);
        for (const QPainterPath &path : std::as_const(coastPaths))
            painter.drawPath(path);

        // Pass 3: Glaciers, urban areas, lakes, rivers, roads, state & country borders
        for (const Feature &feat : srcTile->features) {
            if (feat.layer <= LayerLand)
                continue;
            if (int(feat.minZoomTenths) > maxMzTenths)
                continue;
            if (feat.maxX < cullMinX || feat.minX > cullMaxX
                || feat.maxY < cullMinY || feat.minY > cullMaxY)
                continue;

            const bool isPolygon = (feat.layer == LayerGlacier || feat.layer == LayerUrban || feat.layer == LayerLake);
            const QPainterPath path = buildPath(feat, isPolygon);
            if (path.isEmpty())
                continue;

            switch (feat.layer) {
            case LayerGlacier:
                painter.setPen(Qt::NoPen);
                painter.setBrush(pal.glacier);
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

    painter.end();
    return img;
}

QVector<Basemap::LabelItem> Basemap::visibleLabels(double centerWorldX, double centerWorldY,
                                                   double zoom, double viewportWidth,
                                                   double viewportHeight) {
    QVector<LabelItem> out;
    if (viewportWidth <= 0.0 || viewportHeight <= 0.0 || !ensureLoaded())
        return out;

    const int labelZ = std::clamp(int(std::floor(zoom + 0.5)), 0, kMaxLabelZoom);
    const quint16 zoomBit = quint16(1U << labelZ);
    const double worldPx = 256.0 * std::pow(2.0, zoom);
    const double halfW = (viewportWidth * 0.5 + 180.0) / worldPx;
    const double halfH = (viewportHeight * 0.5 + 64.0) / worldPx;

    const double wyMin = std::max(0.0, centerWorldY - halfH);
    const double wyMax = std::min(1.0, centerWorldY + halfH);
    const quint32 yLo = quint32(std::clamp(std::floor(wyMin * kWorldScale), 0.0, kWorldScale - 1.0));
    const quint32 yHi = quint32(std::clamp(std::ceil(wyMax * kWorldScale), 0.0, kWorldScale - 1.0));

    QMutexLocker locker(&m_mutex);
    if (!m_valid || m_labels.isEmpty())
        return out;

    auto collect = [&](double lo, double hi) {
        const quint32 uLo = quint32(std::clamp(std::floor(lo * kWorldScale), 0.0, kWorldScale - 1.0));
        const quint32 uHi = quint32(std::clamp(std::ceil(hi * kWorldScale), 0.0, kWorldScale - 1.0));
        auto it = std::lower_bound(m_labels.begin(), m_labels.end(), uLo,
                                   [](const Label &l, quint32 wx) { return l.worldX < wx; });
        for (; it != m_labels.end() && it->worldX <= uHi; ++it) {
            if ((it->zoomMask & zoomBit) && it->worldY >= yLo && it->worldY <= yHi) {
                out.push_back(LabelItem{
                    it->kind,
                    it->sizeClass,
                    double(it->worldX) / kWorldScale,
                    double(it->worldY) / kWorldScale,
                    it->name,
                });
            }
        }
    };

    if (halfW >= 0.5) {
        collect(0.0, 1.0);
    } else {
        const double wxMin = centerWorldX - halfW;
        const double wxMax = centerWorldX + halfW;
        if (wxMin < 0.0) {
            collect(0.0, std::min(1.0, wxMax));
            collect(std::max(0.0, wxMin + 1.0), 1.0);
        } else if (wxMax > 1.0) {
            collect(std::max(0.0, wxMin), 1.0);
            collect(0.0, std::min(1.0, wxMax - 1.0));
        } else {
            collect(wxMin, wxMax);
        }
    }

    return out;
}

QString Basemap::nearestPlaceName(double lat, double lon, double maxKm) {
    return nearestName(lat, lon, maxKm, true);
}

QString Basemap::nearestTownName(double lat, double lon, double maxKm) {
    return nearestName(lat, lon, maxKm, false);
}

QByteArray Basemap::labelsDigest() {
    if (!ensureLoaded())
        return {};
    QMutexLocker locker(&m_mutex);
    return m_labelsDigest;
}

QString Basemap::nearestName(double lat, double lon, double maxKm, bool regions) {
    if (!ensureLoaded())
        return QString();

    const double qx = lonToWorldX(lon);
    const double qy = latToWorldY(lat);
    const double cosLat = std::max(0.15, std::cos(lat * kPi / 180.0));
    const double degLonSearch = (maxKm / (111.32 * cosLat)) * 1.4;
    const double halfWX = std::min(0.5, degLonSearch / 360.0);
    // How far apart on the map two points can be that are within km, with room for the scale to
    // change on the way: most labels in the strip are farther, and need no exact distance.
    const auto halfWY = [lat](double km) {
        return std::min(0.06, 1.4 * km / (360.0 * 111.32 * std::max(0.01, std::cos(lat * kPi / 180.0))));
    };
    const double cityWY = halfWY(maxKm), regionWY = halfWY(maxKm * 3.0);

    QMutexLocker locker(&m_mutex);
    if (!m_valid || m_labels.isEmpty())
        return QString();

    QString bestCity;
    double bestCityScore = 1e18;
    QString bestRegion;
    double bestRegionKm = maxKm * 3.0;

    auto scanRange = [&](double lo, double hi) {
        const quint32 uLo = quint32(std::clamp(std::floor(lo * kWorldScale), 0.0, kWorldScale - 1.0));
        const quint32 uHi = quint32(std::clamp(std::ceil(hi * kWorldScale), 0.0, kWorldScale - 1.0));
        auto it = std::lower_bound(m_labels.begin(), m_labels.end(), uLo,
                                   [](const Label &l, quint32 wx) { return l.worldX < wx; });
        for (; it != m_labels.end() && it->worldX <= uHi; ++it) {
            if (it->kind != LabelCity && (!regions || (it->kind != LabelState && it->kind != LabelCountry)))
                continue;
            const double ly = double(it->worldY) / kWorldScale;
            if (std::abs(ly - qy) > (it->kind == LabelCity ? cityWY : regionWY))
                continue;
            const double lLat = worldYToLat(ly);
            const double lLon = worldXToLon(double(it->worldX) / kWorldScale);
            const double km = haversineKm(lat, lon, lLat, lLon);
            if (it->kind == LabelCity) {
                if (km <= maxKm) {
                    // Gently prefer major cities when equidistant within metro areas.
                    const double rankBias = 1.0 + double(it->sizeClass) * 0.12;
                    const double score = km * rankBias;
                    if (score < bestCityScore) {
                        bestCityScore = score;
                        bestCity = it->name;
                    }
                }
            } else if (km < bestRegionKm) {
                bestRegionKm = km;
                bestRegion = it->name;
            }
        }
    };

    const double wxMin = qx - halfWX;
    const double wxMax = qx + halfWX;
    if (wxMin < 0.0) {
        scanRange(0.0, std::min(1.0, wxMax));
        scanRange(std::max(0.0, wxMin + 1.0), 1.0);
    } else if (wxMax > 1.0) {
        scanRange(std::max(0.0, wxMin), 1.0);
        scanRange(0.0, std::min(1.0, wxMax - 1.0));
    } else {
        scanRange(wxMin, wxMax);
    }

    return !bestCity.isEmpty() || !regions ? bestCity : bestRegion;
}

QVariantList Basemap::searchPlaces(const QString &query, int limit) {
    const QString q = query.trimmed().toLower();
    if (q.size() < 2)
        return {};
    return rankedPlaces(limit, [&q](const QString &name) {
        const QString lower = name.toLower();
        if (lower == q)
            return 0;
        if (lower.startsWith(q))
            return 1;
        return lower.contains(q) ? 2 : -1;
    });
}

QVariantMap Basemap::findPlace(const QString &name, PlaceMatch match) {
    const QString wanted = placeKey(name);
    return rankedPlaces(1, [&](const QString &label) {
        return matchesPlace(placeKey(label), wanted, match) ? 0 : -1;
    }).value(0).toMap();
}

QVariantList Basemap::rankedPlaces(int limit, const std::function<int(const QString &)> &scoreOf) {
    QVariantList results;
    if (limit <= 0 || !ensureLoaded())
        return results;

    struct Match {
        int score = 0;
        int kindRank = 0;
        int sizeClass = 0;
        const Label *lbl = nullptr;
    };

    QMutexLocker locker(&m_mutex);
    if (!m_valid || m_labels.isEmpty())
        return results;

    QVector<Match> matches;
    matches.reserve(64);
    for (const Label &lbl : m_labels) {
        if (lbl.kind == LabelMarine || lbl.kind == LabelLandform)
            continue;
        const int score = scoreOf(lbl.name);
        if (score < 0)
            continue;
        // Prefer countries & major cities over tiny towns
        int kindRank = 0;
        if (lbl.kind == LabelCountry)
            kindRank = 0;
        else if (lbl.kind == LabelCity && lbl.sizeClass <= 1)
            kindRank = 1;
        else if (lbl.kind == LabelState)
            kindRank = 2;
        else
            kindRank = 3 + lbl.sizeClass;
        matches.push_back(Match{score, kindRank, lbl.sizeClass, &lbl});
    }

    std::sort(matches.begin(), matches.end(), [](const Match &a, const Match &b) {
        if (a.score != b.score)
            return a.score < b.score;
        if (a.kindRank != b.kindRank)
            return a.kindRank < b.kindRank;
        if (a.sizeClass != b.sizeClass)
            return a.sizeClass < b.sizeClass;
        return a.lbl->name.size() < b.lbl->name.size();
    });

    const int n = std::min(limit, int(matches.size()));
    results.reserve(n);
    for (int i = 0; i < n; ++i) {
        const Label &lbl = *matches.at(i).lbl;
        const double lat = worldYToLat(double(lbl.worldY) / kWorldScale);
        const double lon = worldXToLon(double(lbl.worldX) / kWorldScale);
        double suggestedZoom = 8.0;
        QString kindTag = QStringLiteral("city");
        if (lbl.kind == LabelCountry) {
            suggestedZoom = lbl.sizeClass == 0 ? 4.2 : 5.5;
            kindTag = QStringLiteral("country");
        } else if (lbl.kind == LabelState) {
            suggestedZoom = 6.2;
            kindTag = QStringLiteral("state");
        } else {
            suggestedZoom = lbl.sizeClass == 0 ? 8.5 : (lbl.sizeClass == 1 ? 9.5 : 10.5);
        }
        results.push_back(QVariantMap{
            {QStringLiteral("name"), lbl.name},
            {QStringLiteral("kind"), kindTag},
            {QStringLiteral("lat"), lat},
            {QStringLiteral("lon"), lon},
            {QStringLiteral("zoom"), suggestedZoom},
        });
    }
    return results;
}

} // namespace chitra
