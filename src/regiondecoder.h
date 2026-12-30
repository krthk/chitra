#pragma once

#include <QImage>
#include <QRect>
#include <QSize>
#include <QString>

#include <functional>

namespace chitra::region {

// Formats that can only be decoded whole are refused above this many pixels, so a
// zoomed-in region never costs more than ~96 MB of transient RAM (#10).
constexpr qint64 kMaxWholeDecodePixels = 24'000'000;

using CancelCheck = std::function<bool()>;

// Whether a file that starts so (64 bytes) is one libheif decodes: ISO-BMFF `ftyp` brands. Sniffed here, not with
// heif_check_filetype(), so a JPEG never loads libheif.
bool looksLikeHeif(const QByteArray &head);

// Pixel size of the image as displayed (after EXIF orientation / HEIF irot+imir),
// read from the header only. Invalid when the file can't be read.
QSize orientedSize(const QString &path);

// Decodes `rect`, in displayed-orientation pixels of the file, into an sRGB image that
// fits `maxOut` (aspect kept, never upscaled past the source pixels). Memory stays
// proportional to the output:
//  - HEIF/HEIC: libheif decodes only the grid tiles that overlap, one at a time;
//  - JPEG: libjpeg clip + DCT-scaled decode;
//  - anything else: a whole decode, refused above kMaxWholeDecodePixels.
// Returns a null image on failure, refusal or cancellation.
QImage decodeRegion(const QString &path, const QRect &rect, const QSize &maxOut,
                    const CancelCheck &cancelled = {});

// Output size decodeRegion() produces for `rect` and `maxOut`.
QSize regionOutputSize(const QSize &rect, const QSize &maxOut);

// True when HEIF grids decode tile by tile: built with libheif headers and libheif.so.1
// loads with the tile API. Loads libheif on first call.
bool hasTiledHeif();

// Loads libheif ahead of the first HEIC region decode. Call off the GUI thread when a
// zoom is about to need the original; startup never loads it.
void preloadHeif();

// Whether anything has tried to load libheif yet (tests: a JPEG never does).
bool heifLoadAttempted();

// Drops the open HEIF file and its decoded-tile cache (up to 64 MiB). Cheap; call when
// the zoomed photo changes or the viewer closes.
void releaseCaches();

// Bytes of decoded HEIF tiles held for the open file (tests and diagnostics).
qint64 cachedTileBytes();

} // namespace chitra::region
