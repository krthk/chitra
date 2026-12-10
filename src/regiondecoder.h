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

// True when this build decodes HEIF grids tile by tile (libheif linked).
bool hasTiledHeif();

} // namespace chitra::region
