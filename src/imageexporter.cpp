#include "imageexporter.h"

#include <QBuffer>
#include <QColorSpace>
#include <QDateTime>
#include <QFile>
#include <QFileInfo>
#include <QImageReader>
#include <QImageWriter>
#include <QLibrary>
#include <QLocale>
#include <QMutex>
#include <QPainter>
#include <QTimeZone>
#include <QtEndian>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>

#include "backend.h"
#include "dragout.h"
#include "regiondecoder.h"

#ifdef CHITRA_HAVE_LIBHEIF_META
#include <libheif/heif.h>
#endif

namespace chitra::exporting {

namespace {

constexpr QByteArrayView kPngSig("\x89PNG\r\n\x1A\n");
constexpr qsizetype kMaxExifPayloadBytes = 4 * 1024 * 1024;
constexpr qsizetype kMaxJpegApp1TiffBytes = 0xFFFF - 8; // 65527 bytes (2-byte len + 6-byte "Exif\0\0")

// --- Byte-order helpers for TIFF/EXIF ---

quint16 readU16(const uchar *p, bool le) {
    return le ? qFromLittleEndian<quint16>(p) : qFromBigEndian<quint16>(p);
}

quint32 readU32(const uchar *p, bool le) {
    return le ? qFromLittleEndian<quint32>(p) : qFromBigEndian<quint32>(p);
}

template <typename Number> void writeNumber(uchar *p, Number v, bool le) {
    if (le)
        qToLittleEndian(v, p);
    else
        qToBigEndian(v, p);
}

quint32 tiffTypeSize(quint16 type) {
    switch (type) {
    case 1: case 2: case 6: case 7: return 1; // BYTE, ASCII, SBYTE, UNDEFINED
    case 3: case 8: return 2;                 // SHORT, SSHORT
    case 4: case 9: case 11: case 13: return 4; // LONG, SLONG, FLOAT, IFD
    case 5: case 10: case 12: return 8;       // RATIONAL, SRATIONAL, DOUBLE
    default: return 0;
    }
}

// IEEE 802.3 CRC32 for PNG chunks.
quint32 pngCrc32(const uchar *data, qsizetype len, quint32 crc = 0xFFFFFFFFu) {
    static const auto table = [] {
        std::array<quint32, 256> t{};
        for (quint32 i = 0; i < 256; ++i) {
            quint32 c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    for (qsizetype i = 0; i < len; ++i)
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    return crc;
}

QByteArray convertTiffValues(quint16 type, quint32 n, const uchar *srcBytes, bool srcLe, bool dstLe) {
    const qsizetype total = qsizetype(n) * tiffTypeSize(type);
    QByteArray out(reinterpret_cast<const char *>(srcBytes), total);
    if (srcLe == dstLe)
        return out;
    const qsizetype size = type == 5 || type == 10 ? 4 : tiffTypeSize(type); // a RATIONAL is two numbers
    for (qsizetype at = 0; size > 1 && at < total; at += size)
        std::reverse(out.data() + at, out.data() + at + size);
    return out;
}

// Random-access byte source so TIFF metadata parsing works identically on in-memory EXIF blobs
// AND large on-disk TIFF files without reading pixel strips.
struct ByteReader {
    const QByteArray *mem = nullptr;
    QFile *file = nullptr;
    qint64 totalSize = 0;

    QByteArray readAt(quint64 off, quint64 len) const {
        if (off > quint64(totalSize) || len > quint64(totalSize) - off || len > quint64(kMaxExifPayloadBytes))
            return {};
        if (mem)
            return mem->mid(qsizetype(off), qsizetype(len));
        if (!file || !file->seek(qint64(off)))
            return {};
        QByteArray out = file->read(qint64(len));
        return quint64(out.size()) == len ? out : QByteArray();
    }
};

bool parseTiffHeader(const ByteReader &reader, bool *leOut, quint32 *firstIfdOut) {
    const QByteArray hdr = reader.readAt(0, 8);
    if (hdr.size() != 8)
        return false;
    if (std::memcmp(hdr.constData(), "II*\0", 4) == 0)
        *leOut = true;
    else if (std::memcmp(hdr.constData(), "MM\0*", 4) == 0)
        *leOut = false;
    else
        return false;
    *firstIfdOut = readU32(reinterpret_cast<const uchar *>(hdr.constData()) + 4, *leOut);
    return *firstIfdOut >= 8;
}

constexpr quint16 kTagImageDescription = 0x010E;
constexpr quint16 kTagMake = 0x010F;
constexpr quint16 kTagDateTimeOriginal = 0x9003;
constexpr quint16 kTagImageWidth = 0x0100;
constexpr quint16 kTagImageLength = 0x0101;
constexpr quint16 kTagOrientation = 0x0112;
constexpr quint16 kTagExifIfd = 0x8769;
constexpr quint16 kTagGpsIfd = 0x8825;
constexpr quint16 kTagMakerNote = 0x927C;
constexpr quint16 kTagPixelXDimension = 0xA002;
constexpr quint16 kTagPixelYDimension = 0xA003;
constexpr quint16 kTagInteropIfd = 0xA005;
constexpr quint32 kMaxTagBytes = 65536;

struct IfdEntry {
    quint16 type = 0;
    quint32 count = 0;
    QByteArray value; // in the byte order of the TIFF being written
};
using Ifd = std::map<quint16, IfdEntry>; // TIFF wants entries sorted by tag

IfdEntry longEntry(quint32 v, bool le) {
    QByteArray value(4, '\0');
    writeNumber(reinterpret_cast<uchar *>(value.data()), v, le);
    return {4 /* LONG */, 1, value};
}

// The offset an entry like the above has; 0 for another.
quint32 longValue(const IfdEntry &entry, bool le) {
    return entry.value.size() == 4 ? readU32(reinterpret_cast<const uchar *>(entry.value.constData()), le) : 0;
}

// Writes an entry's twelve bytes to `p`. A value too long for them goes to the end of `values`, which starts at `valuesAt`.
void writeEntry(uchar *p, quint16 tag, const IfdEntry &entry, QByteArray &values, quint32 valuesAt, bool le) {
    writeNumber(p, tag, le);
    writeNumber(p + 2, entry.type, le);
    writeNumber(p + 4, entry.count, le);
    if (entry.value.size() <= 4) {
        std::memcpy(p + 8, entry.value.constData(), size_t(entry.value.size()));
        return;
    }
    if (values.size() & 1)
        values.append('\0');
    writeNumber(p + 8, valuesAt + quint32(values.size()), le);
    values.append(entry.value);
}

// Reads the entries of the IFD at `off` whose tag `keep` accepts, converted to `dstLe` byte order.
// Skips malformed entries and those over `maxTagBytes`; empty if the IFD can't be read.
template <typename Keep>
Ifd readIfd(const ByteReader &reader, quint32 off, bool srcLe, bool dstLe, quint32 maxTagBytes, Keep keep) {
    Ifd ifd;
    const QByteArray countBytes = off < 8 ? QByteArray() : reader.readAt(off, 2);
    if (countBytes.size() != 2)
        return ifd;
    const quint16 count = readU16(reinterpret_cast<const uchar *>(countBytes.constData()), srcLe);
    if (count == 0 || count > 512)
        return ifd;
    const QByteArray table = reader.readAt(quint64(off) + 2, quint64(count) * 12);
    if (table.size() != qsizetype(count) * 12)
        return ifd;
    for (quint16 i = 0; i < count; ++i) {
        const uchar *e = reinterpret_cast<const uchar *>(table.constData()) + i * 12;
        const quint16 tag = readU16(e, srcLe);
        const quint16 type = readU16(e + 2, srcLe);
        const quint32 n = readU32(e + 4, srcLe);
        const quint64 bytes = quint64(n) * tiffTypeSize(type);
        if (!keep(tag) || bytes == 0 || bytes > maxTagBytes)
            continue;
        const uchar *src = e + 8;
        QByteArray outOfLine;
        if (bytes > 4) {
            outOfLine = reader.readAt(readU32(e + 8, srcLe), bytes);
            if (quint64(outOfLine.size()) != bytes)
                continue;
            src = reinterpret_cast<const uchar *>(outOfLine.constData());
        }
        ifd[tag] = {type, n, convertTiffValues(type, n, src, srcLe, dstLe)};
    }
    return ifd;
}

// Appends `ifd` and its out-of-line values to `out`; returns the IFD's offset. No IFD follows it.
quint32 appendIfd(QByteArray &out, const Ifd &ifd, bool le) {
    if (out.size() & 1)
        out.append('\0');
    const quint32 off = quint32(out.size());
    QByteArray table(qsizetype(2 + ifd.size() * 12 + 4), '\0');
    auto *p = reinterpret_cast<uchar *>(table.data());
    writeNumber(p, quint16(ifd.size()), le);
    p += 2;
    QByteArray values;
    for (const auto &[tag, entry] : ifd) {
        writeEntry(p, tag, entry, values, off + quint32(table.size()), le);
        p += 12;
    }
    out.append(table);
    out.append(values);
    return off;
}

void updateDimension(Ifd &ifd, quint16 tag, int px, bool le) {
    if (auto it = ifd.find(tag); it != ifd.end() && px > 0)
        it->second = longEntry(quint32(px), le);
}

// Everything the Exif IFD holds, except what only makes sense at its old place in the file: the
// Interop IFD pointer, and the MakerNote with its own offsets (and, at times, location).
bool keepExifTag(quint16 tag) {
    return tag != kTagInteropIfd && tag != kTagMakerNote;
}

// The Exif tags with a fixed meaning that has nothing to do with place. Without location only these
// stay: camera apps also write coordinates in UserComment and in tags of their own.
bool isPlacelessExifTag(quint16 tag) {
    switch (tag) {
    case 0x829A: case 0x829D: // ExposureTime, FNumber
    case 0x8822: case 0x8824: case 0x8827: case 0x8828: // ExposureProgram, spectral and ISO ratings, OECF
    case 0x9000: case 0x9003: case 0x9004: // ExifVersion, DateTimeOriginal, DateTimeDigitized
    case 0x9010: case 0x9011: case 0x9012: // the dates' UTC offsets
    case 0x9101: case 0x9102: // components, bits per pixel
    case 0x9290: case 0x9291: case 0x9292: // the dates' fractions of a second
    case 0xA000: case 0xA001: case kTagPixelXDimension: case kTagPixelYDimension: // Flashpix, colour space, size
    case 0xA20B: case 0xA20C: case 0xA20E: case 0xA20F: case 0xA210: case 0xA214: case 0xA215: case 0xA217: // sensor
    case 0xA300: case 0xA301: case 0xA302: // file source, scene type, CFA pattern
    case 0xA420: // ImageUniqueID
    case 0xA500: // Gamma
        return true;
    default:
        return (tag >= 0x8830 && tag <= 0x8835)  // sensitivity
            || (tag >= 0x9201 && tag <= 0x920A)  // shutter speed to focal length
            || tag == 0x9214                     // SubjectArea
            || (tag >= 0xA401 && tag <= 0xA40C)  // rendering, exposure mode, zoom, scene, contrast…
            || (tag >= 0xA430 && tag <= 0xA435); // owner, serial numbers, lens
    }
}

bool isSafeMetadataIfd0Tag(quint16 tag) {
    switch (tag) {
    case kTagImageWidth:
    case kTagImageLength:
    case kTagImageDescription:
    case 0x010F: // Make
    case 0x0110: // Model
    case kTagOrientation:
    case 0x011A: // XResolution
    case 0x011B: // YResolution
    case 0x0128: // ResolutionUnit
    case 0x0131: // Software
    case 0x0132: // DateTime
    case 0x013B: // Artist
    case 0x013E: // WhitePoint
    case 0x013F: // PrimaryChromaticities
    case 0x0213: // YCbCrPositioning
    case 0x8298: // Copyright
        return true;
    default:
        return false;
    }
}

// Writes a new little-endian TIFF block with the metadata of `reader`'s first image and nothing
// else, so what isn't copied here (thumbnails, pixel strips, location) can't be left behind.
QByteArray rebuildCleanMetadataTiff(const ByteReader &reader, bool stripLocation, int newWidth, int newHeight,
                                    quint32 maxTagBytes = kMaxTagBytes) {
    constexpr bool le = true;
    bool srcLe = false;
    quint32 srcIfd0 = 0;
    if (!parseTiffHeader(reader, &srcLe, &srcIfd0))
        return {};
    Ifd ifd0 = readIfd(reader, srcIfd0, srcLe, le, maxTagBytes, [](quint16 tag) {
        return isSafeMetadataIfd0Tag(tag) || tag == kTagExifIfd || tag == kTagGpsIfd;
    });

    QByteArray out("II*\0\0\0\0\0", 8); // the first IFD's offset is filled in below
    const auto copySubIfd = [&](quint16 pointerTag, auto keep) {
        const auto it = ifd0.find(pointerTag);
        if (it == ifd0.end())
            return;
        const quint32 srcOff = longValue(it->second, le);
        ifd0.erase(it);
        Ifd sub = readIfd(reader, srcOff, srcLe, le, maxTagBytes, keep);
        if (sub.empty())
            return;
        updateDimension(sub, kTagPixelXDimension, newWidth, le);
        updateDimension(sub, kTagPixelYDimension, newHeight, le);
        ifd0[pointerTag] = longEntry(appendIfd(out, sub, le), le);
    };
    copySubIfd(kTagExifIfd, stripLocation ? isPlacelessExifTag : keepExifTag);
    if (stripLocation) {
        ifd0.erase(kTagGpsIfd);
        ifd0.erase(kTagImageDescription); // free text
    } else {
        copySubIfd(kTagGpsIfd, [](quint16) { return true; });
    }
    if (ifd0.empty())
        return {};

    updateDimension(ifd0, kTagImageWidth, newWidth, le);
    updateDimension(ifd0, kTagImageLength, newHeight, le);
    if (auto it = ifd0.find(kTagOrientation); it != ifd0.end()) // the exported pixels are upright
        it->second = {3 /* SHORT */, 1, QByteArray("\1\0", 2)};
    const quint32 ifd0Off = appendIfd(out, ifd0, le);
    writeNumber(reinterpret_cast<uchar *>(out.data()) + 4, ifd0Off, le);
    return out;
}

// Whether the block says when or with what the photo was taken, not only how to show it.
bool hasCaptureDetails(const QByteArray &tiff) {
    const ByteReader reader{&tiff, nullptr, tiff.size()};
    bool le = false;
    quint32 ifd0 = 0;
    if (!parseTiffHeader(reader, &le, &ifd0))
        return false;
    const auto has = [&](quint32 ifd, quint16 tag) {
        return !readIfd(reader, ifd, le, le, kMaxTagBytes, [tag](quint16 t) { return t == tag; }).empty();
    };
    if (has(ifd0, kTagMake))
        return true;
    const Ifd exif = readIfd(reader, ifd0, le, le, 4, [](quint16 t) { return t == kTagExifIfd; });
    return !exif.empty() && has(longValue(exif.begin()->second, le), kTagDateTimeOriginal);
}

// Walks the segment headers on disk: a large colour profile may come before the EXIF.
QByteArray extractJpegExif(QFile &f) {
    if (!f.seek(2))
        return {};
    while (true) {
        char c = 0;
        if (!f.getChar(&c) || uchar(c) != 0xFF)
            return {};
        while (uchar(c) == 0xFF) { // fill bytes, then the marker
            if (!f.getChar(&c))
                return {};
        }
        const uchar marker = uchar(c);
        const QByteArray size = f.read(2);
        if (marker == 0xD9 || marker == 0xDA || size.size() != 2) // EOI or SOS
            return {};
        const qint64 len = qFromBigEndian<quint16>(size.constData());
        const qint64 next = f.pos() + len - 2;
        if (len < 2 || next > f.size())
            return {};
        if (marker == 0xE1) {
            const QByteArray payload = f.read(len - 2);
            if (payload.startsWith(QByteArray("Exif\0\0", 6)))
                return payload.mid(6);
        }
        if (!f.seek(next))
            return {};
    }
}

// Walks PNG chunk headers directly on disk, seeking over IDAT and other chunks so PNGs of any
// size (> 8 MiB) still yield their eXIf chunk cleanly.
QByteArray extractPngExif(QFile &f) {
    if (!f.seek(kPngSig.size()))
        return {};
    const qint64 fileSize = f.size();
    while (f.pos() + 12 <= fileSize) {
        const QByteArray hdr = f.read(8);
        if (hdr.size() != 8)
            return {};
        const quint32 len = qFromBigEndian<quint32>(hdr.constData());
        const QByteArray type = hdr.mid(4, 4);
        const qint64 nextChunk = f.pos() + qint64(len) + 4; // payload + CRC
        if (nextChunk > fileSize)
            return {};
        if (type == "eXIf") {
            if (qsizetype(len) > kMaxExifPayloadBytes)
                return {};
            const QByteArray payload = f.read(qint64(len));
            return qsizetype(payload.size()) == qsizetype(len) ? payload : QByteArray();
        }
        if (type == "IEND")
            return {};
        if (!f.seek(nextChunk))
            return {};
    }
    return {};
}

#ifdef CHITRA_HAVE_LIBHEIF_META
// Dynamic libheif loader strictly for EXIF metadata extraction, so startup never maps libheif.
struct HeifMetaApi {
    decltype(&heif_context_alloc) context_alloc = nullptr;
    decltype(&heif_context_free) context_free = nullptr;
    decltype(&heif_context_read_from_file) context_read_from_file = nullptr;
    decltype(&heif_context_get_primary_image_handle) context_get_primary_image_handle = nullptr;
    decltype(&heif_image_handle_release) image_handle_release = nullptr;
    decltype(&heif_image_handle_get_list_of_metadata_block_IDs) get_metadata_ids = nullptr;
    decltype(&heif_image_handle_get_metadata_size) get_metadata_size = nullptr;
    decltype(&heif_image_handle_get_metadata) get_metadata = nullptr;
    bool loaded = false;
};

const HeifMetaApi &heifMetaApi() {
    static const HeifMetaApi api = [] {
        HeifMetaApi found;
        QLibrary lib(QStringLiteral("heif"), 1);
        const auto resolve = [&](auto &function, const char *name) {
            function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(lib.resolve(name));
            return function != nullptr;
        };
        found.loaded = lib.load() && resolve(found.context_alloc, "heif_context_alloc")
            && resolve(found.context_free, "heif_context_free")
            && resolve(found.context_read_from_file, "heif_context_read_from_file")
            && resolve(found.context_get_primary_image_handle, "heif_context_get_primary_image_handle")
            && resolve(found.image_handle_release, "heif_image_handle_release")
            && resolve(found.get_metadata_ids, "heif_image_handle_get_list_of_metadata_block_IDs")
            && resolve(found.get_metadata_size, "heif_image_handle_get_metadata_size")
            && resolve(found.get_metadata, "heif_image_handle_get_metadata");
        return found;
    }();
    return api;
}

QByteArray extractHeifExif(const QString &filePath) {
    const HeifMetaApi &api = heifMetaApi();
    if (!api.loaded)
        return {};
    heif_context *ctx = api.context_alloc();
    if (!ctx)
        return {};
    const QByteArray encoded = QFile::encodeName(filePath);
    QByteArray out;
    if (api.context_read_from_file(ctx, encoded.constData(), nullptr).code == heif_error_Ok) {
        heif_image_handle *handle = nullptr;
        if (api.context_get_primary_image_handle(ctx, &handle).code == heif_error_Ok && handle) {
            heif_item_id blockId = 0;
            if (api.get_metadata_ids(handle, "Exif", &blockId, 1) >= 1) {
                const size_t sz = api.get_metadata_size(handle, blockId);
                if (sz > 12 && qsizetype(sz) <= kMaxExifPayloadBytes) {
                    QByteArray raw(qsizetype(sz), Qt::Uninitialized);
                    if (api.get_metadata(handle, blockId, raw.data()).code == heif_error_Ok) {
                        const quint32 tiffOffset = qFromBigEndian<quint32>(raw.constData());
                        const qsizetype start = 4 + qsizetype(tiffOffset);
                        if (start + 8 <= raw.size())
                            out = raw.mid(start);
                    }
                }
            }
            api.image_handle_release(handle);
        }
    }
    api.context_free(ctx);
    return out;
}
#endif

// Splices an APP1 EXIF segment right after SOI (or JFIF APP0) in a freshly encoded JPEG.
// The caller keeps `exifTiff` within kMaxJpegApp1TiffBytes.
QByteArray spliceJpegExif(QByteArray jpeg, const QByteArray &exifTiff) {
    if (exifTiff.isEmpty() || jpeg.size() < 4 || !jpeg.startsWith("\xFF\xD8"))
        return jpeg;

    qsizetype insertAt = 2;
    if (jpeg.size() >= 6 && uchar(jpeg[2]) == 0xFF && uchar(jpeg[3]) == 0xE0) {
        const qsizetype app0Len = (qsizetype(uchar(jpeg[4])) << 8) | uchar(jpeg[5]);
        if (app0Len >= 2 && 4 + app0Len <= jpeg.size())
            insertAt = 4 + app0Len;
    }

    QByteArray seg;
    seg.reserve(10 + exifTiff.size());
    const quint16 segLen = quint16(2 + 6 + exifTiff.size());
    seg.append('\xFF');
    seg.append('\xE1');
    seg.append(char((segLen >> 8) & 0xFF));
    seg.append(char(segLen & 0xFF));
    seg.append("Exif\0\0", 6);
    seg.append(exifTiff);

    return jpeg.insert(insertAt, seg);
}

// Splices a standard W3C PNG `eXIf` chunk immediately after the `IHDR` chunk.
QByteArray splicePngExif(QByteArray png, const QByteArray &exifTiff) {
    if (exifTiff.isEmpty() || png.size() < 33 || !png.startsWith(kPngSig))
        return png;
    const quint32 ihdrLen = qFromBigEndian<quint32>(png.constData() + 8);
    if (std::memcmp(png.constData() + 12, "IHDR", 4) != 0)
        return png;
    const qsizetype insertAt = 8 + 12 + qsizetype(ihdrLen);
    if (insertAt > png.size())
        return png;

    QByteArray chunk;
    chunk.reserve(12 + exifTiff.size());
    char lenBuf[4];
    qToBigEndian(quint32(exifTiff.size()), lenBuf);
    chunk.append(lenBuf, 4);
    chunk.append("eXIf", 4);
    chunk.append(exifTiff);
    quint32 crc = pngCrc32(reinterpret_cast<const uchar *>(chunk.constData() + 4), 4 + exifTiff.size());
    crc ^= 0xFFFFFFFFu;
    char crcBuf[4];
    qToBigEndian(crc, crcBuf);
    chunk.append(crcBuf, 4);

    return png.insert(insertAt, chunk);
}

// Merges selected IFD0 metadata tags and rebased ExifIFD + GPSIFD from `exifTiff` into a freshly
// written TIFF produced by QImageWriter.
QByteArray spliceTiffExif(QByteArray tiff, const QByteArray &exifTiff) {
    bool dstLe = false, srcLe = false;
    quint32 dstIfd0 = 0, srcIfd0 = 0;
    const ByteReader srcReader{&exifTiff, nullptr, exifTiff.size()};
    if (!parseTiffHeader({&tiff, nullptr, tiff.size()}, &dstLe, &dstIfd0) || !parseTiffHeader(srcReader, &srcLe, &srcIfd0)
        || quint64(dstIfd0) + 2 > quint64(tiff.size()))
        return tiff;

    const auto *dp = reinterpret_cast<const uchar *>(tiff.constData());
    const quint16 dstCount = readU16(dp + dstIfd0, dstLe);
    if (dstCount == 0 || dstCount > 512 || quint64(dstIfd0) + 2 + quint64(dstCount) * 12 + 4 > quint64(tiff.size()))
        return tiff;

    std::map<quint16, QByteArray> merged;
    for (quint16 i = 0; i < dstCount; ++i) {
        const quint32 e = dstIfd0 + 2 + quint32(i) * 12;
        const quint16 tag = readU16(dp + e, dstLe);
        merged[tag] = tiff.mid(int(e), 12);
    }
    const QByteArray nextIfd = tiff.mid(qsizetype(dstIfd0) + 2 + dstCount * 12, 4);

    const Ifd src = readIfd(srcReader, srcIfd0, srcLe, dstLe, kMaxTagBytes, [&](quint16 tag) {
        switch (tag) {
        case 0x010E: case 0x010F: case 0x0110: case 0x0131: case 0x0132: case 0x013B: case 0x8298:
            return merged.count(tag) == 0; // the writer's own tags describe the new pixels
        default:
            return tag == kTagExifIfd || tag == kTagGpsIfd;
        }
    });
    if (src.empty())
        return tiff;
    for (const auto &[tag, value] : src) {
        IfdEntry entry = value;
        if (tag == kTagExifIfd || tag == kTagGpsIfd) {
            const Ifd sub = readIfd(srcReader, longValue(entry, dstLe), srcLe, dstLe, kMaxTagBytes, [](quint16) { return true; });
            if (sub.empty())
                continue;
            entry = longEntry(appendIfd(tiff, sub, dstLe), dstLe);
        }
        QByteArray raw(12, '\0');
        writeEntry(reinterpret_cast<uchar *>(raw.data()), tag, entry, tiff, 0, dstLe);
        merged[tag] = raw;
    }

    if (tiff.size() & 1)
        tiff.append('\0');
    const quint32 newIfd0Off = quint32(tiff.size());
    QByteArray number(2, '\0');
    writeNumber(reinterpret_cast<uchar *>(number.data()), quint16(merged.size()), dstLe);
    tiff.append(number);
    for (const auto &[tag, entry] : merged)
        tiff.append(entry);
    tiff.append(nextIfd);

    writeNumber(reinterpret_cast<uchar *>(tiff.data()) + 4, newIfd0Off, dstLe);
    return tiff;
}

// The same pixels without the text a reader attached (PNG tEXt/iTXt, XMP, comments): Qt's writers
// would put it in the exported file, location included. QImage can blank a text key but not remove it.
QImage withoutText(const QImage &img) {
    if (img.textKeys().isEmpty())
        return img;
    auto *pixels = new QImage(img); // shares the pixels; freed with the last copy of the result
    QImage out(pixels->constBits(), img.width(), img.height(), img.bytesPerLine(), img.format(),
               [](void *p) { delete static_cast<QImage *>(p); }, pixels);
    out.setColorTable(img.colorTable());
    out.setColorSpace(img.colorSpace());
    out.setDotsPerMeterX(img.dotsPerMeterX());
    out.setDotsPerMeterY(img.dotsPerMeterY());
    return out;
}

// Decodes an image for export: auto-orients, drops the text it carries, converts Display P3
// to sRGB, and optionally downscales to fit within maxEdgePx (never upscaling).
// A photo over the usual limit takes `turn`, to keep until its pixels are gone: with the copies
// that converting makes, one takes 1 GB, and exports run side by side.
QImage decodeForExport(const QString &srcPath, int maxEdgePx, std::unique_lock<QMutex> &turn, Result *errorOut) {
    QImageReader reader(srcPath);
    reader.setAutoTransform(true);
    const QByteArray format = reader.format(); // unknown once it is read
    // Smaller already while decoding, where the format can: a 48 MP photo needs 200 MB in full.
    QSize scaled;
    if (const QSize full = reader.size(); maxEdgePx > 0 && qMax(full.width(), full.height()) > maxEdgePx) {
        scaled = full.scaled(maxEdgePx, maxEdgePx, Qt::KeepAspectRatio).expandedTo({1, 1});
        reader.setScaledSize(scaled);
    }
    static QMutex oneLargePhoto;
    if (CacheManager::readBytes(reader, scaled) > CacheManager::kMaxDecodeBytes)
        turn = std::unique_lock(oneLargePhoto);
    QImage img = reader.read();
    if (img.isNull()) {
        if (errorOut)
            *errorOut = Result::failure(ErrorCode::DecodeFailed, reader.errorString());
        return {};
    }
    // Without a plugin for a RAW photo, Qt reads it as the TIFF it is built on: a small preview.
    const QString suffix = QFileInfo(srcPath).suffix().toLower();
    if (format == "tiff" && !suffix.startsWith(QLatin1String("tif")) && !dragout::isWebFriendlyImage(suffix)) {
        if (errorOut)
            *errorOut = Result::failure(ErrorCode::DecodeFailed, QStringLiteral("no reader for .%1 files").arg(suffix));
        return {};
    }
    img = withoutText(img);
    if (img.colorSpace().isValid() && img.colorSpace() != QColorSpace::SRgb)
        img.convertToColorSpace(QColorSpace::SRgb);
    if (maxEdgePx > 0 && (img.width() > maxEdgePx || img.height() > maxEdgePx))
        img = img.scaled(maxEdgePx, maxEdgePx, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    return img;
}

QImage flattenAlphaForOpaque(const QImage &img) {
    if (!img.hasAlphaChannel())
        return img.format() == QImage::Format_RGB888 ? img : img.convertToFormat(QImage::Format_RGB888);
    QImage flat(img.size(), QImage::Format_RGB32);
    flat.fill(Qt::white);
    QPainter p(&flat);
    p.drawImage(0, 0, img);
    p.end();
    return flat.convertToFormat(QImage::Format_RGB888);
}

Result writeAtomically(const QString &destPath, const QByteArray &bytes) {
    QSaveFile out(destPath);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly))
        return Result::failure(ErrorCode::WriteFailed, out.errorString());
    if (out.write(bytes) != bytes.size() || !out.commit())
        return Result::failure(ErrorCode::WriteFailed, out.errorString());
    return Result::success();
}

void applyCaptureTimestamp(const QString &destPath, qint64 captureEpochMs) {
    if (captureEpochMs == 0)
        return;
    QFile f(destPath);
    if (f.open(QIODevice::ReadWrite | QIODevice::ExistingOnly))
        f.setFileTime(QDateTime::fromMSecsSinceEpoch(captureEpochMs, QTimeZone::utc()), QFileDevice::FileModificationTime);
}

// Escapes a string as a PDF UTF-16BE hex string (<FEFF...>) for lossless Unicode in /Info.
QByteArray pdfHexString(const QString &text) {
    QByteArray out("<FEFF");
    const QChar *chars = text.constData();
    const qsizetype len = text.size();
    out.reserve(6 + len * 4);
    static const char kHex[] = "0123456789ABCDEF";
    for (qsizetype i = 0; i < len; ++i) {
        const quint16 u = chars[i].unicode();
        out.append(kHex[(u >> 12) & 0xF]);
        out.append(kHex[(u >> 8) & 0xF]);
        out.append(kHex[(u >> 4) & 0xF]);
        out.append(kHex[u & 0xF]);
    }
    out.append('>');
    return out;
}

QByteArray pdfDateString(qint64 epochMs, int tzOffsetSec) {
    const QDateTime dt = captureTime(epochMs, tzOffsetSec);
    const int absOff = std::abs(tzOffsetSec);
    const int hours = absOff / 3600;
    const int mins = (absOff % 3600) / 60;
    const QChar sign = tzOffsetSec < 0 ? QLatin1Char('-') : QLatin1Char('+');
    return QStringLiteral("(D:%1%2%3'%4')")
        .arg(dt.toString(QStringLiteral("yyyyMMddHHmmss")))
        .arg(sign)
        .arg(hours, 2, 10, QLatin1Char('0'))
        .arg(mins, 2, 10, QLatin1Char('0'))
        .toLatin1();
}

} // namespace

void allowLargePhotos() {
    QImageReader::setAllocationLimit(512);
}

bool canDecode(const QString &filename) {
    static const QList<QByteArray> formats = QImageReader::supportedImageFormats();
    const QString suffix = QFileInfo(filename).suffix().toLower();
    return suffix.isEmpty() || formats.contains(suffix.toLatin1());
}

QString formatId(Format format) {
    switch (format) {
    case Format::Original: return QStringLiteral("original");
    case Format::Jpeg:     return QStringLiteral("jpeg");
    case Format::Png:      return QStringLiteral("png");
    case Format::Tiff:     return QStringLiteral("tiff");
    case Format::Pdf:      return QStringLiteral("pdf");
    }
    return QStringLiteral("jpeg");
}

Format formatFromId(const QString &id) {
    const QString low = id.trimmed().toLower();
    if (low == QLatin1String("original"))
        return Format::Original;
    if (low == QLatin1String("png"))
        return Format::Png;
    if (low == QLatin1String("tiff") || low == QLatin1String("tif"))
        return Format::Tiff;
    if (low == QLatin1String("pdf"))
        return Format::Pdf;
    return Format::Jpeg;
}

QString formatExtension(Format format) {
    return format == Format::Original ? QString() : format == Format::Jpeg ? QStringLiteral("jpg") : formatId(format);
}

QString pdfPageId(PdfPageSize pageSize) {
    switch (pageSize) {
    case PdfPageSize::Fit:    return QStringLiteral("fit");
    case PdfPageSize::Letter: return QStringLiteral("letter");
    case PdfPageSize::A4:     return QStringLiteral("a4");
    }
    return QStringLiteral("fit");
}

PdfPageSize pdfPageFromId(const QString &id) {
    const QString low = id.trimmed().toLower();
    if (low == QLatin1String("letter"))
        return PdfPageSize::Letter;
    if (low == QLatin1String("a4"))
        return PdfPageSize::A4;
    return PdfPageSize::Fit;
}

PdfPageSize defaultStandardPdfPage() {
    return QLocale().measurementSystem() == QLocale::ImperialUSSystem ? PdfPageSize::Letter : PdfPageSize::A4;
}

QString suggestedFilename(const QString &rawFilename, const QString &fallbackAssetId, Format format) {
    const QString base = sanitizeExportFilename(rawFilename, fallbackAssetId);
    if (format == Format::Original)
        return base;
    const QFileInfo fi(base);
    const QString stem = fi.completeBaseName().isEmpty() ? QStringLiteral("photo") : fi.completeBaseName();
    return sanitizeExportFilename(stem + QLatin1Char('.') + formatExtension(format), fallbackAssetId);
}

QString suggestedCombinedPdfFilename(const QString &albumTitle) {
    // A title isn't a path: "Christmas 12/25" keeps its month.
    QString title = albumTitle.trimmed();
    title.replace(QLatin1Char('/'), QLatin1Char('-')).replace(QLatin1Char('\\'), QLatin1Char('-'));
    if (!title.isEmpty()) {
        const QString base = sanitizeExportFilename(title, QStringLiteral("Photos"));
        if (base.endsWith(QLatin1String(".pdf"), Qt::CaseInsensitive))
            return base;
        return sanitizeExportFilename(base + QStringLiteral(".pdf"), QStringLiteral("Photos"));
    }
    return QStringLiteral("Photos.pdf");
}

QByteArray extractExifTiffBlock(const QString &filePath) {
    if (filePath.isEmpty())
        return {};
    QFile f(filePath);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QByteArray head = f.read(64);
    if (head.size() < 8)
        return {};

    // JPEG: APP1 sits at the start of the file.
    if (head.startsWith("\xFF\xD8"))
        return extractJpegExif(f);

    // PNG: chunk-streamed eXIf extraction (works on any PNG size without reading IDAT).
    if (head.startsWith(kPngSig))
        return extractPngExif(f);

    // TIFF: seek directly to IFD0/ExifIFD/GPSIFD without reading pixel strips.
    if (head.startsWith(QByteArrayView("II*\0", 4)) || head.startsWith(QByteArrayView("MM\0*", 4)))
        return rebuildCleanMetadataTiff({nullptr, &f, f.size()}, false, 0, 0);

#ifdef CHITRA_HAVE_LIBHEIF_META
    if (region::looksLikeHeif(head)) {
        f.close();
        return extractHeifExif(filePath);
    }
#endif
    return {};
}

QByteArray sanitizeExifTiff(const QByteArray &tiff, bool stripLocation, int newWidth, int newHeight) {
    return rebuildCleanMetadataTiff({&tiff, nullptr, tiff.size()}, stripLocation, newWidth, newHeight);
}

Result exportSingleImage(const QString &srcPath, const QString &destPath, const Options &options,
                         const PhotoMeta &meta) {
    if (options.format == Format::Original) {
        QString err;
        Backend::copyBytesAtomically(srcPath, destPath, &err);
        return err.isEmpty() ? Result::success() : Result::failure(ErrorCode::CopyFailed, err);
    }

    if (options.format == Format::Pdf) {
        PdfDocumentExporter pdf;
        const QString title = meta.title.isEmpty() ? QFileInfo(destPath).completeBaseName() : meta.title;
        if (const Result r = pdf.begin(destPath, options, title, meta.captureEpochMs, meta.tzOffsetSec); !r.ok)
            return r;
        if (const Result r = pdf.addImagePage(srcPath); !r.ok) {
            pdf.cancel();
            return r;
        }
        return pdf.finish();
    }

    Result decodeErr;
    std::unique_lock<QMutex> turn;
    QImage img = decodeForExport(srcPath, options.maxEdgePx, turn, &decodeErr);
    if (img.isNull())
        return decodeErr;

    // From the exported file itself, or else from the first other cached copy that tells about the
    // shot: a copy that iCloud rendered may have kept nothing but its orientation. Whole blocks,
    // never merged, so what one copy no longer says (a removed location) isn't added from another.
    QByteArray sanitizedExif;
    if (options.includeMetadata) {
        QStringList candidates{srcPath};
        candidates += meta.exifFallbackPaths;
        QByteArray raw;
        for (const QString &path : std::as_const(candidates)) {
            const QByteArray block = extractExifTiffBlock(path);
            if (hasCaptureDetails(block)) {
                raw = block;
                break;
            }
            if (raw.isEmpty() && !sanitizeExifTiff(block, !options.includeLocation, 0, 0).isEmpty())
                raw = block;
        }
        sanitizedExif = sanitizeExifTiff(raw, !options.includeLocation, img.width(), img.height());
        // JPEG has room for 64 KB: leave out the largest values first.
        for (const quint32 maxTagBytes : {8192u, 1024u, 64u}) {
            if (options.format != Format::Jpeg || sanitizedExif.size() <= kMaxJpegApp1TiffBytes)
                break;
            sanitizedExif = rebuildCleanMetadataTiff({&raw, nullptr, raw.size()}, !options.includeLocation,
                                                     img.width(), img.height(), maxTagBytes);
        }
        if (options.format == Format::Jpeg && sanitizedExif.size() > kMaxJpegApp1TiffBytes)
            return Result::failure(ErrorCode::EncodeFailed, QStringLiteral("%1 bytes of EXIF don't fit in a JPEG")
                                                                .arg(sanitizedExif.size()));
    }

    QByteArray encoded;
    QBuffer buf(&encoded);
    if (!buf.open(QIODevice::WriteOnly))
        return Result::failure(ErrorCode::EncodeFailed, buf.errorString());

    QImageWriter writer(&buf, formatId(options.format).toLatin1());
    if (!writer.canWrite())
        return Result::failure(ErrorCode::UnsupportedFormat, formatId(options.format));

    if (options.format == Format::Jpeg) {
        img = flattenAlphaForOpaque(img);
        writer.setQuality(qBound(1, options.jpegQuality, 100));
        writer.setOptimizedWrite(true);
        writer.setProgressiveScanWrite(true);
    } else {
        if (!img.hasAlphaChannel() && img.format() != QImage::Format_RGB888)
            img = img.convertToFormat(QImage::Format_RGB888);
        writer.setCompression(options.format == Format::Png ? 67  // of 100: zlib level 6
                                                            : 1); // LZW lossless compression
    }

    if (!writer.write(img))
        return Result::failure(ErrorCode::EncodeFailed, writer.errorString());
    buf.close();

    if (!sanitizedExif.isEmpty()) {
        if (options.format == Format::Jpeg) {
            encoded = spliceJpegExif(std::move(encoded), sanitizedExif);
        } else if (options.format == Format::Png) {
            encoded = splicePngExif(std::move(encoded), sanitizedExif);
        } else {
            encoded = spliceTiffExif(std::move(encoded), sanitizedExif);
        }
    }

    const Result writeRes = writeAtomically(destPath, encoded);
    if (writeRes.ok && options.includeMetadata)
        applyCaptureTimestamp(destPath, meta.captureEpochMs);
    return writeRes;
}

// --- Streaming multi-page PDF exporter ---

PdfDocumentExporter::~PdfDocumentExporter() {
    cancel();
}

Result PdfDocumentExporter::begin(const QString &destPath, const Options &options, const QString &title,
                                  qint64 creationEpochMs, int tzOffsetSec) {
    cancel();
    m_options = options;
    m_destPath = destPath;
    m_title = title;
    m_creationEpochMs = creationEpochMs;
    m_tzOffsetSec = tzOffsetSec;
    m_nextObjId = 1;
    m_pageObjIds.clear();
    m_offsets.clear();
    m_pos = 0;

    m_file.setFileName(destPath);
    m_file.setDirectWriteFallback(false);
    if (!m_file.open(QIODevice::WriteOnly))
        return Result::failure(ErrorCode::WriteFailed, m_file.errorString());
    m_active = true;

    m_written = Result::success();
    write("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");
    m_catalogId = allocObjId();
    m_pagesId = allocObjId();
    return m_written;
}

void PdfDocumentExporter::write(QByteArrayView data) {
    if (m_written.ok && m_file.write(data.data(), data.size()) != data.size())
        m_written = Result::failure(ErrorCode::WriteFailed, m_file.errorString());
    m_pos += data.size();
}

void PdfDocumentExporter::writeObject(int objId, std::initializer_list<QByteArrayView> parts) {
    if (m_written.ok && m_pos > 9'999'999'999) // the cross-reference table has ten digits for it
        m_written = Result::failure(ErrorCode::WriteFailed, QStringLiteral("PDF over 10 GB"));
    if (m_offsets.size() < objId)
        m_offsets.resize(objId); // new ones are 0
    m_offsets[objId - 1] = m_pos;
    write(QByteArray::number(objId) + " 0 obj\n");
    for (const QByteArrayView part : parts)
        write(part);
    write("\nendobj\n");
}

Result PdfDocumentExporter::addImagePage(const QString &srcPath) {
    if (!m_active)
        return Result::failure(ErrorCode::WriteFailed, QStringLiteral("PDF writer not open"));

    Result decodeErr;
    std::unique_lock<QMutex> turn;
    QImage img = decodeForExport(srcPath, m_options.maxEdgePx, turn, &decodeErr);
    if (img.isNull())
        return decodeErr;
    img = flattenAlphaForOpaque(img);

    const int imgW = img.width();
    const int imgH = img.height();

    // Baseline (non-progressive) JPEG stream for universal PDF /DCTDecode compatibility.
    QByteArray jpegBytes;
    {
        QBuffer buf(&jpegBytes);
        if (!buf.open(QIODevice::WriteOnly))
            return Result::failure(ErrorCode::EncodeFailed, buf.errorString());
        QImageWriter writer(&buf, "jpeg");
        writer.setQuality(qBound(1, m_options.jpegQuality, 100));
        writer.setOptimizedWrite(true);
        writer.setProgressiveScanWrite(false);
        if (!writer.write(img))
            return Result::failure(ErrorCode::EncodeFailed, writer.errorString());
    }
    img = QImage(); // free decoded pixel buffer immediately

    const QSizeF size(imgW, imgH);
    QSizeF page = size * (792.0 / qMax(imgW, imgH)), drawn = page;
    if (m_options.pdfPageSize != PdfPageSize::Fit) {
        page = m_options.pdfPageSize == PdfPageSize::A4 ? QSizeF(595.28, 841.89) : QSizeF(612.0, 792.0);
        if (imgW > imgH)
            page.transpose(); // auto-orient landscape
        constexpr double kMargin = 36.0; // 0.5 inch
        drawn = size * qMin((page.width() - 2.0 * kMargin) / imgW, (page.height() - 2.0 * kMargin) / imgH);
    }

    const int imgObjId = allocObjId();
    const int contentObjId = allocObjId();
    const int pageObjId = allocObjId();

    writeObject(imgObjId, {QStringLiteral(
        "<< /Type /XObject /Subtype /Image /Width %1 /Height %2 "
        "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length %3 >>\nstream\n")
        .arg(imgW).arg(imgH).arg(jpegBytes.size()).toLatin1(), jpegBytes, "\nendstream"});
    const QByteArray content = QStringLiteral("q %1 0 0 %2 %3 %4 cm /Im0 Do Q")
        .arg(drawn.width(), 0, 'f', 2).arg(drawn.height(), 0, 'f', 2)
        .arg((page.width() - drawn.width()) * 0.5, 0, 'f', 2).arg((page.height() - drawn.height()) * 0.5, 0, 'f', 2).toLatin1();
    writeObject(contentObjId, {"<< /Length " + QByteArray::number(content.size()) + " >>\nstream\n", content, "\nendstream"});
    writeObject(pageObjId, {QStringLiteral(
        "<< /Type /Page /Parent %1 0 R /MediaBox [0 0 %2 %3] "
        "/Resources << /XObject << /Im0 %4 0 R >> >> /Contents %5 0 R >>")
        .arg(m_pagesId)
        .arg(page.width(), 0, 'f', 2).arg(page.height(), 0, 'f', 2)
        .arg(imgObjId).arg(contentObjId).toLatin1()});
    m_pageObjIds.push_back(pageObjId);
    return m_written;
}

Result PdfDocumentExporter::finish() {
    if (!m_active)
        return Result::failure(ErrorCode::WriteFailed, QStringLiteral("PDF writer not open"));
    if (m_pageObjIds.isEmpty()) {
        cancel();
        return Result::failure(ErrorCode::EncodeFailed, QStringLiteral("PDF without pages"));
    }

    QByteArray kids;
    for (int id : m_pageObjIds)
        kids += QByteArray::number(id) + " 0 R ";
    writeObject(m_pagesId, {"<< /Type /Pages /Count " + QByteArray::number(m_pageObjIds.size()) + " /Kids [ " + kids + "] >>"});
    writeObject(m_catalogId, {"<< /Type /Catalog /Pages " + QByteArray::number(m_pagesId) + " 0 R >>"});

    int infoId = 0;
    if (m_options.includeMetadata) {
        infoId = allocObjId();
        QByteArray info = "<< /Creator " + pdfHexString(QStringLiteral("Chitra"));
        if (!m_title.isEmpty())
            info += " /Title " + pdfHexString(m_title);
        if (m_creationEpochMs != 0)
            info += " /CreationDate " + pdfDateString(m_creationEpochMs, m_tzOffsetSec);
        writeObject(infoId, {info + " >>"});
    }

    const qint64 xrefPos = m_pos;
    const int objCount = m_offsets.size() + 1;
    QByteArray xref = "xref\n0 " + QByteArray::number(objCount) + "\n0000000000 65535 f \n";
    for (qint64 off : m_offsets)
        xref += QStringLiteral("%1 00000 n \n").arg(off, 10, 10, QLatin1Char('0')).toLatin1();
    xref += "trailer\n<< /Size " + QByteArray::number(objCount)
          + " /Root " + QByteArray::number(m_catalogId) + " 0 R";
    if (infoId > 0)
        xref += " /Info " + QByteArray::number(infoId) + " 0 R";
    xref += " >>\nstartxref\n" + QByteArray::number(xrefPos) + "\n%%EOF\n";

    write(xref);
    if (!m_written.ok) {
        cancel();
        return m_written;
    }

    const bool ok = m_file.commit();
    m_active = false;
    if (!ok)
        return Result::failure(ErrorCode::WriteFailed, m_file.errorString());
    if (m_options.includeMetadata && m_creationEpochMs != 0)
        applyCaptureTimestamp(m_destPath, m_creationEpochMs);
    return Result::success();
}

void PdfDocumentExporter::cancel() {
    if (!m_active)
        return;
    m_file.cancelWriting();
    m_active = false;
}

} // namespace chitra::exporting
