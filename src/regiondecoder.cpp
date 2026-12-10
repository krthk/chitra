#include "regiondecoder.h"

#include <QColorSpace>
#include <QFile>
#include <QImageIOHandler>
#include <QImageReader>
#include <QPainter>
#include <QScopeGuard>

#include <cmath>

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

#ifdef CHITRA_HAVE_LIBHEIF

bool looksLikeHeif(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray head = f.read(64);
    if (head.size() < 12)
        return false;
    const heif_filetype_result r = heif_check_filetype(
        reinterpret_cast<const uint8_t *>(head.constData()), int(head.size()));
    return r == heif_filetype_yes_supported;
}

struct HeifFile {
    heif_context *ctx = nullptr;
    heif_image_handle *handle = nullptr;
    heif_image_tiling tiling{};

    ~HeifFile() {
        if (handle)
            heif_image_handle_release(handle);
        if (ctx)
            heif_context_free(ctx);
    }

    bool open(const QString &path) {
        ctx = heif_context_alloc();
        if (!ctx)
            return false;
        const QByteArray native = QFile::encodeName(path);
        if (heif_context_read_from_file(ctx, native.constData(), nullptr).code != heif_error_Ok)
            return false;
        if (heif_context_get_primary_image_handle(ctx, &handle).code != heif_error_Ok)
            return false;
        // With transformations applied, sizes and tile positions are in displayed orientation.
        tiling.version = 1;
        if (heif_image_handle_get_image_tiling(handle, 1, &tiling).code != heif_error_Ok)
            return false;
        return tiling.image_width > 0 && tiling.image_height > 0
            && tiling.tile_width > 0 && tiling.tile_height > 0;
    }

    QColorSpace colorSpace() const {
        switch (heif_image_handle_get_color_profile_type(handle)) {
        case heif_color_profile_type_prof:
        case heif_color_profile_type_rICC: {
            QByteArray icc(int(heif_image_handle_get_raw_color_profile_size(handle)), Qt::Uninitialized);
            if (!icc.isEmpty()
                && heif_image_handle_get_raw_color_profile(handle, icc.data()).code == heif_error_Ok)
                return QColorSpace::fromIccProfile(icc);
            return {};
        }
        case heif_color_profile_type_nclx: {
            heif_color_profile_nclx *nclx = nullptr;
            if (heif_image_handle_get_nclx_color_profile(handle, &nclx).code != heif_error_Ok || !nclx)
                return {};
            QColorSpace cs;
            if (nclx->color_primaries == heif_color_primaries_SMPTE_EG_432_1)
                cs = QColorSpace(QColorSpace::DisplayP3);
            heif_nclx_color_profile_free(nclx);
            return cs;
        }
        default:
            return {};
        }
    }
};

QImage decodeHeifRegion(const QString &path, const QRect &req, const QSize &maxOut,
                        const CancelCheck &cancelled, bool *handled) {
    HeifFile file;
    if (!file.open(path))
        return {};
    *handled = true;
    const heif_image_tiling &t = file.tiling;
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
    const bool alpha = heif_image_handle_has_alpha_channel(file.handle) != 0;
    QImage canvas(out, QImage::Format_ARGB32_Premultiplied);
    canvas.fill(alpha ? Qt::transparent : Qt::black);

    heif_decoding_options *opts = heif_decoding_options_alloc();
    const auto freeOpts = qScopeGuard([opts] { heif_decoding_options_free(opts); });
    QPainter painter(&canvas);

    const int tw = int(t.tile_width), th = int(t.tile_height);
    const int left = int(t.left_offset), top = int(t.top_offset);
    const int c0 = qMax(0, (rect.left() + left) / tw);
    const int c1 = qMin(int(t.num_columns) - 1, (rect.right() + left) / tw);
    const int r0 = qMax(0, (rect.top() + top) / th);
    const int r1 = qMin(int(t.num_rows) - 1, (rect.bottom() + top) / th);
    // Shared integer edges between neighbouring tiles keep the output seamless.
    const auto mapX = [&](int px) { return int(std::floor((px - rect.left()) * sx + 0.5)); };
    const auto mapY = [&](int py) { return int(std::floor((py - rect.top()) * sy + 0.5)); };

    for (int row = r0; row <= r1; ++row) {
        for (int col = c0; col <= c1; ++col) {
            if (cancelled && cancelled())
                return {};
            heif_image *img = nullptr;
            const heif_error err = heif_image_handle_decode_image_tile(
                file.handle, &img, heif_colorspace_RGB,
                alpha ? heif_chroma_interleaved_RGBA : heif_chroma_interleaved_RGB,
                opts, uint32_t(col), uint32_t(row));
            if (err.code != heif_error_Ok || !img)
                return {};
            const auto freeImg = qScopeGuard([img] { heif_image_release(img); });
            size_t stride = 0;
            const uint8_t *data = heif_image_get_plane_readonly2(img, heif_channel_interleaved, &stride);
            const int iw = heif_image_get_width(img, heif_channel_interleaved);
            const int ih = heif_image_get_height(img, heif_channel_interleaved);
            if (!data || iw <= 0 || ih <= 0)
                return {};
            const QImage tile(data, iw, ih, qsizetype(stride),
                              alpha ? QImage::Format_RGBA8888 : QImage::Format_RGB888);
            const QRect tileRect(col * tw - left, row * th - top, iw, ih);
            const QRect part = tileRect.intersected(rect);
            if (part.isEmpty())
                continue;
            const QRect target(QPoint(mapX(part.left()), mapY(part.top())),
                               QPoint(mapX(part.left() + part.width()) - 1,
                                      mapY(part.top() + part.height()) - 1));
            if (target.isEmpty())
                continue;
            const QImage crop = tile.copy(part.translated(-tileRect.topLeft()));
            painter.drawImage(target.topLeft(),
                              crop.size() == target.size()
                                  ? crop
                                  : crop.scaled(target.size(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
        }
    }
    painter.end();
    canvas.setColorSpace(file.colorSpace());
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
    return true;
#else
    return false;
#endif
}

QSize orientedSize(const QString &path) {
#ifdef CHITRA_HAVE_LIBHEIF
    if (looksLikeHeif(path)) {
        HeifFile file;
        if (file.open(path))
            return {int(file.tiling.image_width), int(file.tiling.image_height)};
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
        bool handled = false;
        QImage img = decodeHeifRegion(path, rect, maxOut, cancelled, &handled);
        if (handled)
            return img;
    }
#endif
    if (cancelled && cancelled())
        return {};
    return decodeWithReader(path, rect, maxOut);
}

} // namespace chitra::region
