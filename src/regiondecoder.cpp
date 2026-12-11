#include "regiondecoder.h"

#include <QColorSpace>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QImageIOHandler>
#include <QImageReader>
#include <QLibrary>
#include <QMutex>
#include <QPainter>
#include <QScopeGuard>
#include <QtEndian>

#include <atomic>
#include <cmath>
#include <memory>

#ifdef CHITRA_HAVE_LIBHEIF
#include <libheif/heif.h>
#endif

namespace chitra::region {

namespace {

// Inverse of Qt's qt_imageTransform: flips, then a 90-degree clockwise rotation,
// except Rotate270 which is a 270-degree clockwise rotation on its own. `oriented` is
// the displayed size. Cropping commutes with these, so decoding the mapped rect and
// letting the reader orient it yields the requested displayed region.
QPoint displayedToStored(int dx, int dy, int storedW, int storedH, QImageIOHandler::Transformations t) {
    if (t == QImageIOHandler::TransformationRotate270)
        return {storedW - 1 - dy, dx};
    int fx = dx;
    int fy = dy;
    if (t & QImageIOHandler::TransformationRotate90) {
        fx = dy;
        fy = storedH - 1 - dx;
    }
    return {(t & QImageIOHandler::TransformationMirror) ? storedW - 1 - fx : fx,
            (t & QImageIOHandler::TransformationFlip) ? storedH - 1 - fy : fy};
}

QPoint storedToDisplayed(int sx, int sy, int storedW, int storedH, QImageIOHandler::Transformations t) {
    if (t == QImageIOHandler::TransformationRotate270)
        return {sy, storedW - 1 - sx};
    int x = sx;
    int y = sy;
    if (t & QImageIOHandler::TransformationMirror)
        x = storedW - 1 - x;
    if (t & QImageIOHandler::TransformationFlip)
        y = storedH - 1 - y;
    if (t & QImageIOHandler::TransformationRotate90)
        return {storedH - 1 - y, x};
    return {x, y};
}

QRect mapStoredRect(const QRect &storedRect, int storedW, int storedH, QImageIOHandler::Transformations t) {
    const QPoint corners[] = {
        storedToDisplayed(storedRect.left(), storedRect.top(), storedW, storedH, t),
        storedToDisplayed(storedRect.right(), storedRect.top(), storedW, storedH, t),
        storedToDisplayed(storedRect.left(), storedRect.bottom(), storedW, storedH, t),
        storedToDisplayed(storedRect.right(), storedRect.bottom(), storedW, storedH, t),
    };
    int minX = corners[0].x(), maxX = minX, minY = corners[0].y(), maxY = minY;
    for (const QPoint &p : corners) {
        minX = qMin(minX, p.x());
        maxX = qMax(maxX, p.x());
        minY = qMin(minY, p.y());
        maxY = qMax(maxY, p.y());
    }
    return QRect(QPoint(minX, minY), QPoint(maxX, maxY));
}

// libjpeg only DCT-scales a clip whose edges are multiples of the scale denominator.
// Expand to an 8-pixel grid so a 2/4/8 scale can engage, then crop back.
QRect alignStoredClip(const QRect &r, const QSize &stored) {
    constexpr int kAlign = 8;
    const int x0 = qMax(0, r.left() / kAlign * kAlign);
    const int y0 = qMax(0, r.top() / kAlign * kAlign);
    const int x1 = qMin(stored.width(), ((r.right() + kAlign) / kAlign) * kAlign);
    const int y1 = qMin(stored.height(), ((r.bottom() + kAlign) / kAlign) * kAlign);
    if (x1 <= x0 || y1 <= y0)
        return r;
    return QRect(QPoint(x0, y0), QPoint(x1 - 1, y1 - 1));
}

QRect orientedToStored(const QRect &r, const QSize &oriented, QImageIOHandler::Transformations t) {
    const bool rot = t & QImageIOHandler::TransformationRotate90;
    const int storedW = rot ? oriented.height() : oriented.width();
    const int storedH = rot ? oriented.width() : oriented.height();
    const QPoint corners[] = {
        displayedToStored(r.left(), r.top(), storedW, storedH, t),
        displayedToStored(r.right(), r.top(), storedW, storedH, t),
        displayedToStored(r.left(), r.bottom(), storedW, storedH, t),
        displayedToStored(r.right(), r.bottom(), storedW, storedH, t),
    };
    int minX = corners[0].x(), maxX = minX, minY = corners[0].y(), maxY = minY;
    for (const QPoint &p : corners) {
        minX = qMin(minX, p.x());
        maxX = qMax(maxX, p.x());
        minY = qMin(minY, p.y());
        maxY = qMax(maxY, p.y());
    }
    return QRect(QPoint(minX, minY), QPoint(maxX, maxY));
}

QImage toSrgb(QImage img) {
    if (!img.isNull() && img.colorSpace().isValid() && img.colorSpace() != QColorSpace::SRgb)
        img.convertToColorSpace(QColorSpace::SRgb);
    return img;
}

std::atomic<bool> g_heifLoadAttempted{false};

#ifdef CHITRA_HAVE_LIBHEIF

// ISO-BMFF `ftyp` brands libheif decodes. Sniffed here, not with heif_check_filetype(),
// so a JPEG never loads libheif.
bool looksLikeHeif(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray head = f.read(64);
    if (head.size() < 12 || head.mid(4, 4) != "ftyp")
        return false;
    static const QByteArray brands[] = {"heic", "heix", "hevc", "hevx", "heim", "heis", "hevm",
                                        "hevs", "mif1", "msf1", "avif", "avis"};
    const auto known = [](const QByteArray &b) {
        for (const QByteArray &k : brands) {
            if (b == k)
                return true;
        }
        return false;
    };
    if (known(head.mid(8, 4)))
        return true;
    // Compatible brands follow the major brand and its minor version.
    const quint32 boxSize = qFromBigEndian<quint32>(head.constData());
    const qsizetype end = (boxSize >= 16 && boxSize < quint32(head.size())) ? qsizetype(boxSize) : head.size();
    for (qsizetype off = 16; off + 4 <= end; off += 4) {
        if (known(head.mid(off, 4)))
            return true;
    }
    return false;
}

// libheif and the codecs it pulls in (libde265, x265, aom, ...) cost ~6 MB RSS and 8
// shared objects, but only a zoomed HEIC original needs them. The headers are used at
// build time; the library is opened on the first HEIF decode (or a warm-up) instead of
// at startup.
#define CHITRA_HEIF_FUNCTIONS(X)                                                          \
    X(heif_context_alloc)                                                                 \
    X(heif_context_free)                                                                  \
    X(heif_context_read_from_file)                                                        \
    X(heif_context_get_primary_image_handle)                                              \
    X(heif_image_handle_release)                                                          \
    X(heif_image_handle_get_image_tiling)                                                 \
    X(heif_image_handle_has_alpha_channel)                                                \
    X(heif_image_handle_get_color_profile_type)                                           \
    X(heif_image_handle_get_raw_color_profile_size)                                       \
    X(heif_image_handle_get_raw_color_profile)                                            \
    X(heif_image_handle_get_nclx_color_profile)                                           \
    X(heif_nclx_color_profile_free)                                                       \
    X(heif_decoding_options_alloc)                                                        \
    X(heif_decoding_options_free)                                                         \
    X(heif_image_handle_decode_image_tile)                                                \
    X(heif_image_release)                                                                 \
    X(heif_image_get_plane_readonly2)                                                     \
    X(heif_image_get_width)                                                               \
    X(heif_image_get_height)

struct HeifApi {
#define CHITRA_HEIF_MEMBER(fn) decltype(&::fn) fn = nullptr;
    CHITRA_HEIF_FUNCTIONS(CHITRA_HEIF_MEMBER)
#undef CHITRA_HEIF_MEMBER
    bool ok = false;
};

const HeifApi &heif() {
    // Thread-safe one-time load; a missing or too-old libheif leaves ok false and HEICs
    // fall back to the capped whole-image decode.
    static const HeifApi api = [] {
        g_heifLoadAttempted.store(true, std::memory_order_relaxed);
        HeifApi a;
        QLibrary lib(QStringLiteral("heif"), 1);
        if (!lib.load())
            return a;
        // QLibrary's destructor does not unload; the library stays for the process.
        bool ok = true;
#define CHITRA_HEIF_RESOLVE(fn)                                                \
    a.fn = reinterpret_cast<decltype(&::fn)>(lib.resolve(#fn));                \
    ok = ok && a.fn;
        CHITRA_HEIF_FUNCTIONS(CHITRA_HEIF_RESOLVE)
#undef CHITRA_HEIF_RESOLVE
        a.ok = ok;
        return a;
    }();
    return api;
}

// Decoded tiles of the open file, pre-scaled to a power-of-two level of the zoom, so a
// pan only decodes the tiles that newly come into view. Bounded, and dropped with the
// file when another photo is zoomed or the viewer closes (releaseCaches()).
constexpr qint64 kTileCacheBytes = 64LL * 1024 * 1024;
constexpr int kMaxLevel = 8;

struct HeifFile {
    QString path;
    qint64 fileSize = -1;
    qint64 mtimeMs = 0;
    heif_context *ctx = nullptr;
    heif_image_handle *handle = nullptr;
    heif_image_tiling tiling{};
    bool alpha = false;
    QColorSpace colorSpace;

    // Guards the handle while decoding and the tile cache.
    QMutex mutex;
    struct Tile {
        QImage image;  // the tile at 2^-level scale, ready to paint
        QSize full;    // its size at full resolution
        quint64 used = 0;
    };
    QHash<quint64, Tile> tiles;
    qint64 tileBytes = 0;
    quint64 clock = 0;

    HeifFile() = default;
    HeifFile(const HeifFile &) = delete;
    HeifFile &operator=(const HeifFile &) = delete;

    ~HeifFile() {
        const HeifApi &api = heif();
        if (handle)
            api.heif_image_handle_release(handle);
        if (ctx)
            api.heif_context_free(ctx);
    }

    bool open(const QString &filePath) {
        const HeifApi &api = heif();
        path = filePath;
        ctx = api.heif_context_alloc();
        if (!ctx)
            return false;
        const QByteArray native = QFile::encodeName(path);
        if (api.heif_context_read_from_file(ctx, native.constData(), nullptr).code != heif_error_Ok)
            return false;
        if (api.heif_context_get_primary_image_handle(ctx, &handle).code != heif_error_Ok)
            return false;
        // With transformations applied, sizes and tile positions are in displayed orientation.
        tiling.version = 1;
        if (api.heif_image_handle_get_image_tiling(handle, 1, &tiling).code != heif_error_Ok)
            return false;
        if (tiling.image_width == 0 || tiling.image_height == 0 || tiling.tile_width == 0
            || tiling.tile_height == 0)
            return false;
        alpha = api.heif_image_handle_has_alpha_channel(handle) != 0;
        colorSpace = readColorSpace();
        return true;
    }

    QColorSpace readColorSpace() const {
        const HeifApi &api = heif();
        switch (api.heif_image_handle_get_color_profile_type(handle)) {
        case heif_color_profile_type_prof:
        case heif_color_profile_type_rICC: {
            QByteArray icc(int(api.heif_image_handle_get_raw_color_profile_size(handle)), Qt::Uninitialized);
            if (!icc.isEmpty()
                && api.heif_image_handle_get_raw_color_profile(handle, icc.data()).code == heif_error_Ok)
                return QColorSpace::fromIccProfile(icc);
            return {};
        }
        case heif_color_profile_type_nclx: {
            heif_color_profile_nclx *nclx = nullptr;
            if (api.heif_image_handle_get_nclx_color_profile(handle, &nclx).code != heif_error_Ok || !nclx)
                return {};
            QColorSpace cs;
            if (nclx->color_primaries == heif_color_primaries_SMPTE_EG_432_1)
                cs = QColorSpace(QColorSpace::DisplayP3);
            api.heif_nclx_color_profile_free(nclx);
            return cs;
        }
        default:
            return {};
        }
    }

    // Caller holds `mutex`. Null on a decode error.
    const Tile *tile(int col, int row, int level, heif_decoding_options *opts) {
        const quint64 key = (quint64(level) << 56) | (quint64(row) << 28) | quint64(col);
        auto it = tiles.find(key);
        if (it != tiles.end()) {
            it->used = ++clock;
            return &it.value();
        }
        const HeifApi &api = heif();
        heif_image *img = nullptr;
        const heif_error err = api.heif_image_handle_decode_image_tile(
            handle, &img, heif_colorspace_RGB,
            alpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB, opts,
            uint32_t(col), uint32_t(row));
        if (err.code != heif_error_Ok || !img)
            return nullptr;
        const auto freeImg = qScopeGuard([&api, img] { api.heif_image_release(img); });
        size_t stride = 0;
        const uint8_t *data = api.heif_image_get_plane_readonly2(img, heif_channel_interleaved, &stride);
        const int iw = api.heif_image_get_width(img, heif_channel_interleaved);
        const int ih = api.heif_image_get_height(img, heif_channel_interleaved);
        if (!data || iw <= 0 || ih <= 0)
            return nullptr;
        const QImage raw(data, iw, ih, qsizetype(stride),
                         alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888);
        const QImage::Format paintFormat = alpha ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32;
        QImage scaled = level == 0
            ? raw.convertToFormat(paintFormat)
            : raw.scaled(qMax(1, (iw + (1 << level) - 1) >> level), qMax(1, (ih + (1 << level) - 1) >> level),
                         Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                  .convertToFormat(paintFormat);
        if (scaled.isNull())
            return nullptr;

        const qint64 bytes = scaled.sizeInBytes();
        while (!tiles.isEmpty() && tileBytes + bytes > kTileCacheBytes) {
            auto oldest = tiles.begin();
            for (auto i = tiles.begin(); i != tiles.end(); ++i) {
                if (i->used < oldest->used)
                    oldest = i;
            }
            tileBytes -= oldest->image.sizeInBytes();
            tiles.erase(oldest);
        }
        tileBytes += bytes;
        Tile t;
        t.image = std::move(scaled);
        t.full = QSize(iw, ih);
        t.used = ++clock;
        return &tiles.insert(key, std::move(t)).value();
    }
};

// One open HEIF at a time: the photo being zoomed. Size probes and every region decode
// of it share the parsed file and its tiles.
QMutex g_fileMutex;
std::shared_ptr<HeifFile> g_file;

std::shared_ptr<HeifFile> openHeif(const QString &path) {
    if (!heif().ok)
        return {};
    const QFileInfo fi(path);
    if (!fi.exists())
        return {};
    const qint64 size = fi.size();
    const qint64 mtime = fi.lastModified().toMSecsSinceEpoch();
    const auto same = [&](const std::shared_ptr<HeifFile> &f) {
        return f && f->path == path && f->fileSize == size && f->mtimeMs == mtime;
    };
    {
        QMutexLocker lock(&g_fileMutex);
        if (same(g_file))
            return g_file;
    }
    // Parse outside the lock so releaseCaches() on the GUI thread never waits on disk.
    auto file = std::make_shared<HeifFile>();
    if (!file->open(path))
        return {};
    file->fileSize = size;
    file->mtimeMs = mtime;
    std::shared_ptr<HeifFile> replaced;
    QMutexLocker lock(&g_fileMutex);
    if (same(g_file))
        return g_file;
    replaced = std::move(g_file);
    g_file = file;
    lock.unlock();
    return file;
}

QImage decodeHeifRegion(const std::shared_ptr<HeifFile> &file, const QRect &req, const QSize &maxOut,
                        const CancelCheck &cancelled) {
    const heif_image_tiling &t = file->tiling;
    const QRect bounds(0, 0, int(t.image_width), int(t.image_height));
    const QRect rect = req.intersected(bounds);
    if (rect.isEmpty())
        return {};

    // An image reported as a single tile can only be decoded whole.
    if (t.num_columns * t.num_rows <= 1
        && qint64(t.image_width) * t.image_height > kMaxWholeDecodePixels)
        return {};

    const QSize out = regionOutputSize(rect.size(), maxOut);
    const double sx = double(out.width()) / rect.width();
    const double sy = double(out.height()) / rect.height();
    // The coarsest power-of-two level that still has at least the output's pixels.
    const double s = qMin(sx, sy);
    int level = 0;
    while (level < kMaxLevel && double(1 << (level + 1)) * s <= 1.0)
        ++level;

    QImage canvas(out, QImage::Format_ARGB32_Premultiplied);
    canvas.fill(file->alpha ? Qt::transparent : Qt::black);

    const HeifApi &api = heif();
    heif_decoding_options *opts = api.heif_decoding_options_alloc();
    const auto freeOpts = qScopeGuard([&api, opts] { api.heif_decoding_options_free(opts); });
    QPainter painter(&canvas);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);

    const int tw = int(t.tile_width), th = int(t.tile_height);
    // A rotated or mirrored grid moves the right/bottom padding of its last tiles to the
    // left/top, so the first tile starts that far before the image. libheif (1.23) flags
    // this with left/top_offset, but reports the tile's visible remainder there, not the
    // shift its own tile decodes use; the padding is the shift that lines them up.
    const int left = t.left_offset ? int(t.num_columns) * tw - int(t.image_width) : 0;
    const int top = t.top_offset ? int(t.num_rows) * th - int(t.image_height) : 0;
    const int c0 = qMax(0, (rect.left() + left) / tw);
    const int c1 = qMin(int(t.num_columns) - 1, (rect.right() + left) / tw);
    const int r0 = qMax(0, (rect.top() + top) / th);
    const int r1 = qMin(int(t.num_rows) - 1, (rect.bottom() + top) / th);
    // Shared integer edges between neighbouring tiles keep the output seamless.
    const auto mapX = [&](int px) { return int(std::floor((px - rect.left()) * sx + 0.5)); };
    const auto mapY = [&](int py) { return int(std::floor((py - rect.top()) * sy + 0.5)); };

    QMutexLocker lock(&file->mutex);
    for (int row = r0; row <= r1; ++row) {
        for (int col = c0; col <= c1; ++col) {
            if (cancelled && cancelled())
                return {};
            const HeifFile::Tile *tile = file->tile(col, row, level, opts);
            if (!tile)
                return {};
            const QRect tileRect(col * tw - left, row * th - top, tile->full.width(), tile->full.height());
            const QRect part = tileRect.intersected(rect);
            if (part.isEmpty())
                continue;
            const QRect target(QPoint(mapX(part.left()), mapY(part.top())),
                               QPoint(mapX(part.left() + part.width()) - 1,
                                      mapY(part.top() + part.height()) - 1));
            if (target.isEmpty())
                continue;
            const double fx = double(tile->image.width()) / tile->full.width();
            const double fy = double(tile->image.height()) / tile->full.height();
            const QRectF source((part.left() - tileRect.left()) * fx, (part.top() - tileRect.top()) * fy,
                                part.width() * fx, part.height() * fy);
            if (level == 0 && source.size() == QSizeF(target.size()))
                painter.drawImage(target.topLeft(), tile->image, source.toRect());
            else
                painter.drawImage(QRectF(target), tile->image, source);
        }
    }
    lock.unlock();
    painter.end();
    canvas.setColorSpace(file->colorSpace);
    return toSrgb(std::move(canvas));
}

#endif // CHITRA_HAVE_LIBHEIF

QImage decodeWithReader(const QString &path, const QRect &req, const QSize &maxOut) {
    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QSize stored = reader.size();
    if (!stored.isValid() || stored.isEmpty())
        return {};
    const QImageIOHandler::Transformations t = reader.transformation();
    const QSize oriented = (t & QImageIOHandler::TransformationRotate90) ? stored.transposed() : stored;
    const QRect rect = req.intersected(QRect(QPoint(0, 0), oriented));
    if (rect.isEmpty())
        return {};

    const bool canClip = reader.supportsOption(QImageIOHandler::ClipRect);
    if (!canClip && qint64(stored.width()) * stored.height() > kMaxWholeDecodePixels)
        return {};

    const QSize out = regionOutputSize(rect.size(), maxOut);
    const QRect storedRect = orientedToStored(rect, oriented, t);
    QRect clip = storedRect;
    QSize scaledStored = (t & QImageIOHandler::TransformationRotate90) ? out.transposed() : out;
    const bool jpeg = reader.format() == QByteArrayLiteral("jpeg");
    if (canClip && jpeg && (out.width() < rect.width() || out.height() < rect.height())) {
        clip = alignStoredClip(storedRect, stored);
        const QSize preOut = (t & QImageIOHandler::TransformationRotate90) ? out.transposed() : out;
        const double fx = double(preOut.width()) / qMax(1, storedRect.width());
        const double fy = double(preOut.height()) / qMax(1, storedRect.height());
        scaledStored = QSize(qMax(1, int(std::lround(clip.width() * fx))),
                             qMax(1, int(std::lround(clip.height() * fy))));
        int denom = qMin(clip.width() / scaledStored.width(), clip.height() / scaledStored.height());
        if (denom >= 8)
            denom = 8;
        else if (denom >= 4)
            denom = 4;
        else if (denom >= 2)
            denom = 2;
        else
            denom = 1;
        const qint64 alloc = (qint64(clip.width()) / denom) * (qint64(clip.height()) / denom);
        const int copies = t == QImageIOHandler::TransformationNone ? 1 : 2;
        if (alloc * copies > kMaxWholeDecodePixels)
            return {};
    }

    reader.setClipRect(clip);
    if (scaledStored != clip.size())
        reader.setScaledSize(scaledStored);
    QImage img = reader.read();
    if (img.isNull())
        return {};
    // A handler that ignored the clip returns the whole oriented image.
    if (img.size() == oriented)
        img = img.copy(rect);
    else if (clip != storedRect) {
        const QRect alignedShown = mapStoredRect(clip, stored.width(), stored.height(), t);
        const QRect exactShown = mapStoredRect(storedRect, stored.width(), stored.height(), t);
        if (alignedShown.width() > 0 && alignedShown.height() > 0 && img.width() > 0) {
            const double sx = double(img.width()) / alignedShown.width();
            const double sy = double(img.height()) / alignedShown.height();
            const QRect crop(int(std::floor((exactShown.left() - alignedShown.left()) * sx)),
                             int(std::floor((exactShown.top() - alignedShown.top()) * sy)),
                             qMax(1, int(std::lround(exactShown.width() * sx))),
                             qMax(1, int(std::lround(exactShown.height() * sy))));
            img = img.copy(crop.intersected(img.rect()));
        }
    }
    if (img.size() != out)
        img = img.scaled(out, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    return toSrgb(std::move(img));
}

} // namespace

QSize regionOutputSize(const QSize &rect, const QSize &maxOut) {
    if (rect.isEmpty())
        return {};
    double s = 1.0;
    if (maxOut.width() > 0 && maxOut.height() > 0)
        s = qMin(1.0, qMin(double(maxOut.width()) / rect.width(), double(maxOut.height()) / rect.height()));
    return {qMax(1, int(std::lround(rect.width() * s))), qMax(1, int(std::lround(rect.height() * s)))};
}

bool hasTiledHeif() {
#ifdef CHITRA_HAVE_LIBHEIF
    return heif().ok;
#else
    return false;
#endif
}

void preloadHeif() {
#ifdef CHITRA_HAVE_LIBHEIF
    (void)heif();
#endif
}

bool heifLoadAttempted() {
    return g_heifLoadAttempted.load(std::memory_order_relaxed);
}

void releaseCaches() {
#ifdef CHITRA_HAVE_LIBHEIF
    std::shared_ptr<HeifFile> dropped;
    {
        QMutexLocker lock(&g_fileMutex);
        dropped = std::move(g_file);
    }
#endif
}

qint64 cachedTileBytes() {
#ifdef CHITRA_HAVE_LIBHEIF
    std::shared_ptr<HeifFile> file;
    {
        QMutexLocker lock(&g_fileMutex);
        file = g_file;
    }
    if (!file)
        return 0;
    QMutexLocker lock(&file->mutex);
    return file->tileBytes;
#else
    return 0;
#endif
}

QSize orientedSize(const QString &path) {
#ifdef CHITRA_HAVE_LIBHEIF
    if (looksLikeHeif(path)) {
        if (const auto file = openHeif(path))
            return {int(file->tiling.image_width), int(file->tiling.image_height)};
    }
#endif
    QImageReader reader(path);
    reader.setAutoTransform(true);
    QSize s = reader.size();
    if (s.isValid() && (reader.transformation() & QImageIOHandler::TransformationRotate90))
        s.transpose();
    return s;
}

QImage decodeRegion(const QString &path, const QRect &rect, const QSize &maxOut,
                    const CancelCheck &cancelled) {
    if (rect.isEmpty())
        return {};
#ifdef CHITRA_HAVE_LIBHEIF
    if (looksLikeHeif(path)) {
        if (const auto file = openHeif(path))
            return decodeHeifRegion(file, rect, maxOut, cancelled);
    }
#endif
    if (cancelled && cancelled())
        return {};
    return decodeWithReader(path, rect, maxOut);
}

} // namespace chitra::region
