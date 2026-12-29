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
#include <cmath>
#include <cstring>
#include <map>

#include "backend.h"
#include "dragout.h"

#ifdef CHITRA_HAVE_LIBHEIF
#include <libheif/heif.h>
#endif

namespace chitra::exporting {

namespace {

// --- Byte-order helpers for TIFF/EXIF ---

quint16 readU16(const uchar *p, bool le) {
    return le ? quint16(p[0] | (p[1] << 8)) : quint16((p[0] << 8) | p[1]);
}

quint32 readU32(const uchar *p, bool le) {
    return le ? (quint32(p[0]) | (quint32(p[1]) << 8) | (quint32(p[2]) << 16) | (quint32(p[3]) << 24))
              : ((quint32(p[0]) << 24) | (quint32(p[1]) << 16) | (quint32(p[2]) << 8) | quint32(p[3]));
}

void writeU16(uchar *p, quint16 v, bool le) {
    if (le) {
        p[0] = uchar(v & 0xFF);
        p[1] = uchar((v >> 8) & 0xFF);
    } else {
        p[0] = uchar((v >> 8) & 0xFF);
        p[1] = uchar(v & 0xFF);
    }
}

void writeU32(uchar *p, quint32 v, bool le) {
    if (le) {
        p[0] = uchar(v & 0xFF);
        p[1] = uchar((v >> 8) & 0xFF);
        p[2] = uchar((v >> 16) & 0xFF);
        p[3] = uchar((v >> 24) & 0xFF);
    } else {
        p[0] = uchar((v >> 24) & 0xFF);
        p[1] = uchar((v >> 16) & 0xFF);
        p[2] = uchar((v >> 8) & 0xFF);
        p[3] = uchar(v & 0xFF);
    }
}

quint32 tiffTypeSize(quint16 type) {
    switch (type) {
    case 1: case 2: case 6: case 7: return 1; // BYTE, ASCII, SBYTE, UNDEFINED
    case 3: case 8: return 2;                 // SHORT, SSHORT
    case 4: case 9: case 11: return 4;        // LONG, SLONG, FLOAT
    case 5: case 10: case 12: return 8;       // RATIONAL, SRATIONAL, DOUBLE
    default: return 0;
    }
}

bool parseTiffHeader(const QByteArray &data, bool *leOut, quint32 *firstIfdOut) {
    if (data.size() < 8)
        return false;
    const auto *p = reinterpret_cast<const uchar *>(data.constData());
    bool le = false;
    if (std::memcmp(p, "II*\0", 4) == 0)
        le = true;
    else if (std::memcmp(p, "MM\0*", 4) == 0)
        le = false;
    else
        return false;
    const quint32 ifd0 = readU32(p + 4, le);
    if (ifd0 < 8 || quint64(ifd0) + 2 > quint64(data.size()))
        return false;
    *leOut = le;
    *firstIfdOut = ifd0;
    return true;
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

QByteArray extractJpegExif(const QByteArray &data) {
    const auto *p = reinterpret_cast<const uchar *>(data.constData());
    const qsizetype size = data.size();
    if (size < 4 || p[0] != 0xFF || p[1] != 0xD8)
        return {};
    qsizetype i = 2;
    while (i + 4 <= size) {
        if (p[i] != 0xFF)
            return {};
        const uchar marker = p[i + 1];
        if (marker == 0xFF) {
            ++i;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) // EOI or SOS
            return {};
        const qsizetype len = (qsizetype(p[i + 2]) << 8) | p[i + 3];
        if (len < 2 || i + 2 + len > size)
            return {};
        if (marker == 0xE1 && len >= 16 && std::memcmp(p + i + 4, "Exif\0\0", 6) == 0)
            return data.mid(i + 10, len - 8);
        i += 2 + len;
    }
    return {};
}

QByteArray extractPngExif(const QByteArray &data) {
    static const char kPngSig[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1A', '\n'};
    if (data.size() < 20 || std::memcmp(data.constData(), kPngSig, 8) != 0)
        return {};
    qsizetype i = 8;
    while (i + 12 <= data.size()) {
        const quint32 len = qFromBigEndian<quint32>(data.constData() + i);
        const qsizetype chunkTotal = 12 + qsizetype(len);
        if (len > 16 * 1024 * 1024 || i + chunkTotal > data.size())
            return {};
        if (std::memcmp(data.constData() + i + 4, "eXIf", 4) == 0)
            return data.mid(i + 8, qsizetype(len));
        if (std::memcmp(data.constData() + i + 4, "IEND", 4) == 0)
            return {};
        i += chunkTotal;
    }
    return {};
}

#ifdef CHITRA_HAVE_LIBHEIF
bool looksLikeHeifHead(const QByteArray &head) {
    if (head.size() < 12 || head.mid(4, 4) != "ftyp")
        return false;
    static const QByteArray brands[] = {"heic", "heix", "hevc", "hevx", "heim", "heis",
                                        "hevm", "hevs", "mif1", "msf1", "avif", "avis"};
    const auto known = [](const QByteArray &b) {
        for (const QByteArray &k : brands) {
            if (b == k)
                return true;
        }
        return false;
    };
    if (known(head.mid(8, 4)))
        return true;
    const quint32 boxSize = qFromBigEndian<quint32>(head.constData());
    const qsizetype end = (boxSize >= 16 && boxSize < quint32(head.size())) ? qsizetype(boxSize) : head.size();
    for (qsizetype off = 16; off + 4 <= end; off += 4) {
        if (known(head.mid(off, 4)))
            return true;
    }
    return false;
}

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
    static QMutex mu;
    static bool tried = false;
    static QLibrary lib;
    static HeifMetaApi api;
    QMutexLocker lock(&mu);
    if (tried)
        return api;
    tried = true;
    lib.setFileNameAndVersion(QStringLiteral("heif"), 1);
    if (!lib.load())
        return api;
    api.context_alloc = reinterpret_cast<decltype(api.context_alloc)>(lib.resolve("heif_context_alloc"));
    api.context_free = reinterpret_cast<decltype(api.context_free)>(lib.resolve("heif_context_free"));
    api.context_read_from_file =
        reinterpret_cast<decltype(api.context_read_from_file)>(lib.resolve("heif_context_read_from_file"));
    api.context_get_primary_image_handle = reinterpret_cast<decltype(api.context_get_primary_image_handle)>(
        lib.resolve("heif_context_get_primary_image_handle"));
    api.image_handle_release =
        reinterpret_cast<decltype(api.image_handle_release)>(lib.resolve("heif_image_handle_release"));
    api.get_metadata_ids = reinterpret_cast<decltype(api.get_metadata_ids)>(
        lib.resolve("heif_image_handle_get_list_of_metadata_block_IDs"));
    api.get_metadata_size =
        reinterpret_cast<decltype(api.get_metadata_size)>(lib.resolve("heif_image_handle_get_metadata_size"));
    api.get_metadata = reinterpret_cast<decltype(api.get_metadata)>(lib.resolve("heif_image_handle_get_metadata"));
    api.loaded = api.context_alloc && api.context_free && api.context_read_from_file
        && api.context_get_primary_image_handle && api.image_handle_release && api.get_metadata_ids
        && api.get_metadata_size && api.get_metadata;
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
                if (sz > 12 && sz <= 4 * 1024 * 1024) {
                    QByteArray raw(qsizetype(sz), Qt::Uninitialized);
                    if (api.get_metadata(handle, blockId, raw.data()).code == heif_error_Ok) {
                        // ISO/IEC 23008-12: 4-byte big-endian offset after those 4 bytes to the TIFF header.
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

// Zeroes out a sub-IFD (e.g., GPS IFD) and all out-of-line values it points to so no
// location bytes remain anywhere inside the sanitized TIFF blob.
void wipeIfd(QByteArray &tiff, quint32 ifdOff, bool le) {
    auto *p = reinterpret_cast<uchar *>(tiff.data());
    const quint64 total = quint64(tiff.size());
    if (ifdOff < 8 || quint64(ifdOff) + 2 > total)
        return;
    const quint16 count = readU16(p + ifdOff, le);
    if (count > 512)
        return;
    const quint64 tableEnd = quint64(ifdOff) + 2 + quint64(count) * 12;
    if (tableEnd > total)
        return;
    for (quint16 i = 0; i < count; ++i) {
        const quint32 entry = ifdOff + 2 + quint32(i) * 12;
        const quint16 type = readU16(p + entry + 2, le);
        const quint32 n = readU32(p + entry + 4, le);
        const quint64 bytes = quint64(n) * tiffTypeSize(type);
        if (bytes > 4) {
            const quint32 valOff = readU32(p + entry + 8, le);
            if (valOff >= 8 && quint64(valOff) + bytes <= total)
                std::memset(p + valOff, 0, size_t(bytes));
        }
    }
    const quint64 wipeLen = qMin(total - ifdOff, quint64(2) + quint64(count) * 12 + 4);
    std::memset(p + ifdOff, 0, size_t(wipeLen));
}

void updateExifDimensions(QByteArray &tiff, quint32 exifIfdOff, bool le, int newWidth, int newHeight) {
    if (newWidth <= 0 || newHeight <= 0)
        return;
    auto *p = reinterpret_cast<uchar *>(tiff.data());
    const quint64 total = quint64(tiff.size());
    if (exifIfdOff < 8 || quint64(exifIfdOff) + 2 > total)
        return;
    const quint16 count = readU16(p + exifIfdOff, le);
    if (count > 512 || quint64(exifIfdOff) + 2 + quint64(count) * 12 > total)
        return;
    for (quint16 i = 0; i < count; ++i) {
        const quint32 entry = exifIfdOff + 2 + quint32(i) * 12;
        const quint16 tag = readU16(p + entry, le);
        if (tag != 0xA002 && tag != 0xA003)
            continue;
        const quint16 type = readU16(p + entry + 2, le);
        const quint32 n = readU32(p + entry + 4, le);
        if (n != 1)
            continue;
        const quint32 val = quint32(tag == 0xA002 ? newWidth : newHeight);
        if (type == 3 && val <= 0xFFFFu) {
            writeU16(p + entry + 8, quint16(val), le);
            writeU16(p + entry + 10, 0, le);
        } else if (type == 4) {
            writeU32(p + entry + 8, val, le);
        }
    }
}

// Splices an APP1 EXIF segment right after SOI (or JFIF APP0) in a freshly encoded JPEG.
QByteArray spliceJpegExif(const QByteArray &jpeg, const QByteArray &exifTiff) {
    if (exifTiff.isEmpty() || jpeg.size() < 4
        || uchar(jpeg[0]) != 0xFF || uchar(jpeg[1]) != 0xD8)
        return jpeg;
    if (exifTiff.size() + 8 > 0xFFFF)
        return jpeg; // APP1 max payload is 65533 bytes

    // Place after JFIF APP0 if present right after SOI, else immediately after SOI.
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

    QByteArray out;
    out.reserve(jpeg.size() + seg.size());
    out.append(jpeg.constData(), insertAt);
    out.append(seg);
    out.append(jpeg.constData() + insertAt, jpeg.size() - insertAt);
    return out;
}

// Splices a standard W3C PNG `eXIf` chunk immediately after the `IHDR` chunk.
QByteArray splicePngExif(const QByteArray &png, const QByteArray &exifTiff) {
    static const char kPngSig[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1A', '\n'};
    if (exifTiff.isEmpty() || png.size() < 33 || std::memcmp(png.constData(), kPngSig, 8) != 0)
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

    QByteArray out;
    out.reserve(png.size() + chunk.size());
    out.append(png.constData(), insertAt);
    out.append(chunk);
    out.append(png.constData() + insertAt, png.size() - insertAt);
    return out;
}

// Re-serializes a TIFF sub-IFD from `srcTiff` (with endianness `srcLe`) appended to `dstTiff`
// (with endianness `dstLe`), rebasing all out-of-line value offsets. Returns the new IFD offset
// inside `dstTiff`, or 0 on invalid/empty input.
quint32 copySubIfdIntoTiff(const QByteArray &srcTiff, quint32 srcIfdOff, bool srcLe,
                           QByteArray &dstTiff, bool dstLe) {
    const auto *sp = reinterpret_cast<const uchar *>(srcTiff.constData());
    const quint64 srcTotal = quint64(srcTiff.size());
    if (srcIfdOff < 8 || quint64(srcIfdOff) + 2 > srcTotal)
        return 0;
    const quint16 count = readU16(sp + srcIfdOff, srcLe);
    if (count == 0 || count > 512 || quint64(srcIfdOff) + 2 + quint64(count) * 12 > srcTotal)
        return 0;

    struct Entry {
        quint16 tag;
        quint16 type;
        quint32 count;
        QByteArray rawValue; // in dstLe byte order
    };
    std::map<quint16, Entry> entries;

    auto convertValues = [&](quint16 type, quint32 n, const uchar *srcBytes) -> QByteArray {
        const quint32 elemSz = tiffTypeSize(type);
        const quint64 totalBytes = quint64(n) * elemSz;
        QByteArray out(qsizetype(totalBytes), Qt::Uninitialized);
        auto *dp = reinterpret_cast<uchar *>(out.data());
        if (srcLe == dstLe || elemSz <= 1) {
            std::memcpy(dp, srcBytes, size_t(totalBytes));
            return out;
        }
        if (elemSz == 2) {
            for (quint32 k = 0; k < n; ++k)
                writeU16(dp + k * 2, readU16(srcBytes + k * 2, srcLe), dstLe);
        } else if (elemSz == 4) {
            for (quint32 k = 0; k < n; ++k)
                writeU32(dp + k * 4, readU32(srcBytes + k * 4, srcLe), dstLe);
        } else if (elemSz == 8) {
            // RATIONAL / SRATIONAL: two 32-bit integers per element.
            for (quint32 k = 0; k < n * 2; ++k)
                writeU32(dp + k * 4, readU32(srcBytes + k * 4, srcLe), dstLe);
        }
        return out;
    };

    for (quint16 i = 0; i < count; ++i) {
        const quint32 e = srcIfdOff + 2 + quint32(i) * 12;
        const quint16 tag = readU16(sp + e, srcLe);
        const quint16 type = readU16(sp + e + 2, srcLe);
        const quint32 n = readU32(sp + e + 4, srcLe);
        // Skip nested InteropIFD pointer (0xA005) and MakerNote (0x927C: contains internal raw
        // offsets relative to the original TIFF base that can't be safely rebased).
        if (tag == 0xA005 || tag == 0x927C)
            continue;
        const quint32 elemSz = tiffTypeSize(type);
        if (elemSz == 0 || n == 0 || quint64(n) * elemSz > 65536)
            continue;
        const quint64 totalBytes = quint64(n) * elemSz;
        const uchar *valPtr = nullptr;
        if (totalBytes <= 4) {
            valPtr = sp + e + 8;
        } else {
            const quint32 valOff = readU32(sp + e + 8, srcLe);
            if (valOff < 8 || quint64(valOff) + totalBytes > srcTotal)
                continue;
            valPtr = sp + valOff;
        }
        entries[tag] = {tag, type, n, convertValues(type, n, valPtr)};
    }
    if (entries.empty())
        return 0;

    if (dstTiff.size() & 1)
        dstTiff.append('\0');
    const quint32 newIfdOff = quint32(dstTiff.size());
    const quint32 ifdBytes = 2 + quint32(entries.size()) * 12 + 4;
    QByteArray ifdBuf(int(ifdBytes), '\0');
    auto *ip = reinterpret_cast<uchar *>(ifdBuf.data());
    writeU16(ip, quint16(entries.size()), dstLe);

    QByteArray extraData;
    quint32 extraBase = newIfdOff + ifdBytes;
    int idx = 0;
    for (const auto &[tag, entry] : entries) {
        uchar *ep = ip + 2 + idx * 12;
        writeU16(ep, entry.tag, dstLe);
        writeU16(ep + 2, entry.type, dstLe);
        writeU32(ep + 4, entry.count, dstLe);
        if (entry.rawValue.size() <= 4) {
            std::memcpy(ep + 8, entry.rawValue.constData(), size_t(entry.rawValue.size()));
        } else {
            if (extraData.size() & 1)
                extraData.append('\0');
            const quint32 off = extraBase + quint32(extraData.size());
            writeU32(ep + 8, off, dstLe);
            extraData.append(entry.rawValue);
        }
        ++idx;
    }
    // next IFD = 0 (already zero-filled)
    dstTiff.append(ifdBuf);
    dstTiff.append(extraData);
    return newIfdOff;
}

// Merges selected IFD0 metadata tags (Make, Model, Software, DateTime, Artist, Copyright) and
// rebased ExifIFD + GPSIFD from `exifTiff` into a freshly written TIFF produced by QImageWriter.
QByteArray spliceTiffExif(QByteArray tiff, const QByteArray &exifTiff) {
    bool dstLe = false, srcLe = false;
    quint32 dstIfd0 = 0, srcIfd0 = 0;
    if (!parseTiffHeader(tiff, &dstLe, &dstIfd0) || !parseTiffHeader(exifTiff, &srcLe, &srcIfd0))
        return tiff;

    const auto *dp = reinterpret_cast<const uchar *>(tiff.constData());
    const quint16 dstCount = readU16(dp + dstIfd0, dstLe);
    if (dstCount == 0 || dstCount > 512 || quint64(dstIfd0) + 2 + quint64(dstCount) * 12 + 4 > quint64(tiff.size()))
        return tiff;

    // Collect existing IFD0 entries verbatim (keeping their existing inline/out-of-line data untouched).
    std::map<quint16, QByteArray> merged;
    for (quint16 i = 0; i < dstCount; ++i) {
        const quint32 e = dstIfd0 + 2 + quint32(i) * 12;
        const quint16 tag = readU16(dp + e, dstLe);
        merged[tag] = tiff.mid(int(e), 12);
    }
    const quint32 dstNextIfd = readU32(dp + dstIfd0 + 2 + quint32(dstCount) * 12, dstLe);

    // Inspect source EXIF IFD0 for safe descriptive tags + ExifIFD / GPSIFD pointers.
    const auto *sp = reinterpret_cast<const uchar *>(exifTiff.constData());
    const quint16 srcCount = readU16(sp + srcIfd0, srcLe);
    if (srcCount > 512 || quint64(srcIfd0) + 2 + quint64(srcCount) * 12 > quint64(exifTiff.size()))
        return tiff;

    bool changed = false;
    for (quint16 i = 0; i < srcCount; ++i) {
        const quint32 e = srcIfd0 + 2 + quint32(i) * 12;
        const quint16 tag = readU16(sp + e, srcLe);
        const quint16 type = readU16(sp + e + 2, srcLe);
        const quint32 n = readU32(sp + e + 4, srcLe);

        if (tag == 0x8769 || tag == 0x8825) { // ExifIFDPointer / GPSInfoIFDPointer
            const quint32 subOff = readU32(sp + e + 8, srcLe);
            const quint32 newSubOff = copySubIfdIntoTiff(exifTiff, subOff, srcLe, tiff, dstLe);
            if (newSubOff != 0) {
                QByteArray entry(12, '\0');
                auto *ep = reinterpret_cast<uchar *>(entry.data());
                writeU16(ep, tag, dstLe);
                writeU16(ep + 2, 4 /* LONG */, dstLe);
                writeU32(ep + 4, 1, dstLe);
                writeU32(ep + 8, newSubOff, dstLe);
                merged[tag] = entry;
                changed = true;
            }
            continue;
        }

        // Descriptive ASCII tags safe to carry into TIFF IFD0 without clobbering pixel layout tags.
        const bool safeAscii = (tag == 0x010E /* ImageDescription */ || tag == 0x010F /* Make */
                                || tag == 0x0110 /* Model */ || tag == 0x0131 /* Software */
                                || tag == 0x0132 /* DateTime */ || tag == 0x013B /* Artist */
                                || tag == 0x8298 /* Copyright */);
        if (!safeAscii || type != 2 /* ASCII */ || n == 0 || n > 4096 || merged.count(tag))
            continue;

        QByteArray strBytes;
        if (n <= 4) {
            strBytes = exifTiff.mid(int(e + 8), int(n));
        } else {
            const quint32 valOff = readU32(sp + e + 8, srcLe);
            if (valOff < 8 || quint64(valOff) + n > quint64(exifTiff.size()))
                continue;
            strBytes = exifTiff.mid(int(valOff), int(n));
        }
        QByteArray entry(12, '\0');
        auto *ep = reinterpret_cast<uchar *>(entry.data());
        writeU16(ep, tag, dstLe);
        writeU16(ep + 2, 2 /* ASCII */, dstLe);
        writeU32(ep + 4, n, dstLe);
        if (n <= 4) {
            std::memcpy(ep + 8, strBytes.constData(), size_t(n));
        } else {
            if (tiff.size() & 1)
                tiff.append('\0');
            const quint32 off = quint32(tiff.size());
            tiff.append(strBytes);
            writeU32(ep + 8, off, dstLe);
        }
        merged[tag] = entry;
        changed = true;
    }

    if (!changed)
        return tiff;

    if (tiff.size() & 1)
        tiff.append('\0');
    const quint32 newIfd0Off = quint32(tiff.size());
    QByteArray newIfd;
    newIfd.reserve(2 + int(merged.size()) * 12 + 4);
    uchar hdr[2];
    writeU16(hdr, quint16(merged.size()), dstLe);
    newIfd.append(reinterpret_cast<const char *>(hdr), 2);
    for (const auto &[tag, entry] : merged)
        newIfd.append(entry);
    uchar nextBuf[4];
    writeU32(nextBuf, dstNextIfd, dstLe);
    newIfd.append(reinterpret_cast<const char *>(nextBuf), 4);
    tiff.append(newIfd);

    // Update IFD0 pointer in the 8-byte TIFF header.
    writeU32(reinterpret_cast<uchar *>(tiff.data()) + 4, newIfd0Off, dstLe);
    return tiff;
}

// Decodes an image for export: auto-orients, converts Display P3 / wide gamut to sRGB,
// and optionally downscales to fit within maxEdgePx (never upscaling).
QImage decodeForExport(const QString &srcPath, int maxEdgePx, QString *errorOut) {
    QImageReader reader(srcPath);
    reader.setAutoTransform(true);
    QImage img = reader.read();
    if (img.isNull()) {
        if (errorOut)
            *errorOut = reader.errorString().isEmpty() ? QStringLiteral("Couldn’t decode image.") : reader.errorString();
        return {};
    }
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

bool writeAtomically(const QString &destPath, const QByteArray &bytes, QString *errorOut) {
    QSaveFile out(destPath);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly)) {
        if (errorOut)
            *errorOut = out.errorString();
        return false;
    }
    if (out.write(bytes) != bytes.size() || !out.commit()) {
        if (errorOut)
            *errorOut = out.errorString();
        return false;
    }
    return true;
}

void applyCaptureTimestamp(const QString &destPath, qint64 captureEpochMs) {
    if (captureEpochMs <= 0)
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
    const QDateTime dt = QDateTime::fromMSecsSinceEpoch(epochMs, QTimeZone::fromSecondsAheadOfUtc(tzOffsetSec));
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
    switch (format) {
    case Format::Original: return {};
    case Format::Jpeg:     return QStringLiteral("jpg");
    case Format::Png:      return QStringLiteral("png");
    case Format::Tiff:     return QStringLiteral("tiff");
    case Format::Pdf:      return QStringLiteral("pdf");
    }
    return QStringLiteral("jpg");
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
    if (!albumTitle.trimmed().isEmpty()) {
        const QString base = sanitizeExportFilename(albumTitle.trimmed(), QStringLiteral("Photos"));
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

    // JPEG: APP1 sits at the start of the file; 512 KB covers any large APP1/ICC preamble.
    if (uchar(head[0]) == 0xFF && uchar(head[1]) == 0xD8) {
        f.seek(0);
        return extractJpegExif(f.read(512 * 1024));
    }

    // PNG: eXIf chunk may appear anywhere before IEND (cap read at 8 MB for safety).
    static const char kPngSig[8] = {'\x89', 'P', 'N', 'G', '\r', '\n', '\x1A', '\n'};
    if (std::memcmp(head.constData(), kPngSig, 8) == 0) {
        if (f.size() <= 8 * 1024 * 1024) {
            f.seek(0);
            return extractPngExif(f.readAll());
        }
        return {};
    }

    // TIFF source images hold pixel strips in the file body; skip raw TIFF images here so
    // pixel bytes are never embedded as EXIF. (Fall back to meta.exifFallbackPath if cached.)

#ifdef CHITRA_HAVE_LIBHEIF
    if (looksLikeHeifHead(head)) {
        f.close();
        return extractHeifExif(filePath);
    }
#endif
    return {};
}

QByteArray sanitizeExifTiff(QByteArray tiff, bool stripLocation, int newWidth, int newHeight) {
    bool le = false;
    quint32 ifd0 = 0;
    if (!parseTiffHeader(tiff, &le, &ifd0))
        return {};

    auto *p = reinterpret_cast<uchar *>(tiff.data());
    const quint64 total = quint64(tiff.size());
    quint16 count = readU16(p + ifd0, le);
    if (count == 0 || count > 512 || quint64(ifd0) + 2 + quint64(count) * 12 + 4 > total)
        return {};

    // Clear IFD1 pointer (any embedded EXIF thumbnail would be stale after auto-orient/resize).
    writeU32(p + ifd0 + 2 + quint32(count) * 12, 0, le);

    quint16 writeIdx = 0;
    for (quint16 i = 0; i < count; ++i) {
        const quint32 srcOff = ifd0 + 2 + quint32(i) * 12;
        const quint16 tag = readU16(p + srcOff, le);

        if (tag == 0x8825 && stripLocation) { // GPSInfoIFDPointer
            const quint32 gpsOff = readU32(p + srcOff + 8, le);
            wipeIfd(tiff, gpsOff, le);
            p = reinterpret_cast<uchar *>(tiff.data());
            continue; // drop entry from IFD0
        }

        if (tag == 0x0112) { // Orientation -> 1 (Normal)
            const quint16 type = readU16(p + srcOff + 2, le);
            if (type == 3) {
                writeU16(p + srcOff + 8, 1, le);
                writeU16(p + srcOff + 10, 0, le);
            }
        } else if (tag == 0x8769) { // ExifIFDPointer
            const quint32 exifOff = readU32(p + srcOff + 8, le);
            updateExifDimensions(tiff, exifOff, le, newWidth, newHeight);
            p = reinterpret_cast<uchar *>(tiff.data());
        }

        const quint32 dstOff = ifd0 + 2 + quint32(writeIdx) * 12;
        if (dstOff != srcOff)
            std::memmove(p + dstOff, p + srcOff, 12);
        ++writeIdx;
    }

    if (writeIdx != count) {
        writeU16(p + ifd0, writeIdx, le);
        // Zero vacated entry slots and the new next-IFD pointer.
        const quint32 newEnd = ifd0 + 2 + quint32(writeIdx) * 12;
        const quint32 oldEnd = ifd0 + 2 + quint32(count) * 12 + 4;
        std::memset(p + newEnd, 0, size_t(oldEnd - newEnd));
    }

    return tiff;
}

bool exportSingleImage(const QString &srcPath, const QString &destPath, const Options &options,
                       const PhotoMeta &meta, QString *errorOut) {
    if (options.format == Format::Original) {
        QString err;
        Backend::copyBytesAtomically(srcPath, destPath, &err);
        if (!err.isEmpty()) {
            if (errorOut)
                *errorOut = err;
            return false;
        }
        return true;
    }

    if (options.format == Format::Pdf) {
        PdfDocumentExporter pdf;
        const QString title = meta.title.isEmpty() ? QFileInfo(destPath).completeBaseName() : meta.title;
        if (!pdf.begin(destPath, options, title, meta.captureEpochMs, meta.tzOffsetSec, errorOut))
            return false;
        if (!pdf.addImagePage(srcPath, errorOut)) {
            pdf.cancel();
            return false;
        }
        if (!pdf.finish(errorOut))
            return false;
        if (options.includeMetadata)
            applyCaptureTimestamp(destPath, meta.captureEpochMs);
        return true;
    }

    QImage img = decodeForExport(srcPath, options.maxEdgePx, errorOut);
    if (img.isNull())
        return false;

    // Extract & sanitize EXIF if requested.
    QByteArray sanitizedExif;
    if (options.includeMetadata) {
        QByteArray rawExif = extractExifTiffBlock(srcPath);
        if (rawExif.isEmpty() && !meta.exifFallbackPath.isEmpty())
            rawExif = extractExifTiffBlock(meta.exifFallbackPath);
        if (!rawExif.isEmpty()) {
            const bool stripGps = !options.includeLocation;
            sanitizedExif = sanitizeExifTiff(std::move(rawExif), stripGps, img.width(), img.height());
        }
    }

    QByteArray encoded;
    QBuffer buf(&encoded);
    if (!buf.open(QIODevice::WriteOnly)) {
        if (errorOut)
            *errorOut = buf.errorString();
        return false;
    }

    const QByteArray qtFormat = options.format == Format::Jpeg ? QByteArray("jpeg")
                              : options.format == Format::Png  ? QByteArray("png")
                                                               : QByteArray("tiff");
    QImageWriter writer(&buf, qtFormat);
    if (!writer.canWrite()) {
        if (errorOut)
            *errorOut = QStringLiteral("Format %1 isn’t supported on this computer.").arg(formatId(options.format).toUpper());
        return false;
    }

    if (options.format == Format::Jpeg) {
        img = flattenAlphaForOpaque(img);
        writer.setQuality(qBound(1, options.jpegQuality, 100));
        writer.setOptimizedWrite(true);
        writer.setProgressiveScanWrite(true);
    } else if (options.format == Format::Png) {
        if (!img.hasAlphaChannel() && img.format() != QImage::Format_RGB888)
            img = img.convertToFormat(QImage::Format_RGB888);
        writer.setCompression(6);
    } else if (options.format == Format::Tiff) {
        if (!img.hasAlphaChannel() && img.format() != QImage::Format_RGB888)
            img = img.convertToFormat(QImage::Format_RGB888);
        writer.setCompression(1); // LZW lossless compression
    }

    if (!writer.write(img)) {
        if (errorOut)
            *errorOut = writer.errorString().isEmpty() ? QStringLiteral("Couldn’t encode image.") : writer.errorString();
        return false;
    }
    buf.close();

    if (!sanitizedExif.isEmpty()) {
        if (options.format == Format::Jpeg)
            encoded = spliceJpegExif(encoded, sanitizedExif);
        else if (options.format == Format::Png)
            encoded = splicePngExif(encoded, sanitizedExif);
        else if (options.format == Format::Tiff)
            encoded = spliceTiffExif(std::move(encoded), sanitizedExif);
    }

    if (!writeAtomically(destPath, encoded, errorOut))
        return false;
    if (options.includeMetadata)
        applyCaptureTimestamp(destPath, meta.captureEpochMs);
    return true;
}

// --- Streaming multi-page PDF exporter ---

PdfDocumentExporter::~PdfDocumentExporter() {
    cancel();
}

bool PdfDocumentExporter::begin(const QString &destPath, const Options &options, const QString &title,
                                qint64 creationEpochMs, int tzOffsetSec, QString *errorOut) {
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
    if (!m_file.open(QIODevice::WriteOnly)) {
        if (errorOut)
            *errorOut = m_file.errorString();
        return false;
    }
    m_active = true;

    // PDF 1.4 header + binary comment bytes (per PDF spec §7.5.2).
    if (!writeRaw(QByteArray("%PDF-1.4\n%\xE2\xE3\xCF\xD3\n", 15), errorOut)) {
        cancel();
        return false;
    }
    m_catalogId = allocObjId();
    m_pagesId = allocObjId();
    return true;
}

bool PdfDocumentExporter::writeRaw(const QByteArray &data, QString *errorOut) {
    if (m_file.write(data) != data.size()) {
        if (errorOut)
            *errorOut = m_file.errorString();
        return false;
    }
    m_pos += data.size();
    return true;
}

bool PdfDocumentExporter::beginObject(int objId, QString *errorOut) {
    if (m_offsets.size() < objId)
        m_offsets.resize(objId, 0);
    m_offsets[objId - 1] = m_pos;
    return writeRaw(QByteArray::number(objId) + " 0 obj\n", errorOut);
}

bool PdfDocumentExporter::endObject(QString *errorOut) {
    return writeRaw("\nendobj\n", errorOut);
}

bool PdfDocumentExporter::addImagePage(const QString &srcPath, QString *errorOut) {
    if (!m_active)
        return false;

    QImage img = decodeForExport(srcPath, m_options.maxEdgePx, errorOut);
    if (img.isNull())
        return false;
    img = flattenAlphaForOpaque(img);

    const int imgW = img.width();
    const int imgH = img.height();

    // Baseline (non-progressive) JPEG stream for universal PDF /DCTDecode compatibility.
    QByteArray jpegBytes;
    {
        QBuffer buf(&jpegBytes);
        if (!buf.open(QIODevice::WriteOnly)) {
            if (errorOut)
                *errorOut = buf.errorString();
            return false;
        }
        QImageWriter writer(&buf, "jpeg");
        writer.setQuality(qBound(1, m_options.jpegQuality, 100));
        writer.setOptimizedWrite(true);
        writer.setProgressiveScanWrite(false);
        if (!writer.write(img)) {
            if (errorOut)
                *errorOut = writer.errorString().isEmpty() ? QStringLiteral("Couldn’t encode image.") : writer.errorString();
            return false;
        }
    }
    img = QImage(); // free decoded pixel buffer immediately

    // Compute page geometry in PDF points (1/72 in).
    double pageW = 0.0, pageH = 0.0;
    double drawX = 0.0, drawY = 0.0, drawW = 0.0, drawH = 0.0;
    if (m_options.pdfPageSize == PdfPageSize::Fit) {
        // Normalize long edge to 11 in (792 pt) while keeping exact photo aspect ratio so
        // mixed-resolution pages zoom consistently without losing any source pixels.
        const double maxDim = double(qMax(imgW, imgH));
        const double scale = 792.0 / maxDim;
        pageW = imgW * scale;
        pageH = imgH * scale;
        drawX = 0.0;
        drawY = 0.0;
        drawW = pageW;
        drawH = pageH;
    } else {
        const bool isA4 = m_options.pdfPageSize == PdfPageSize::A4;
        double baseW = isA4 ? 595.28 : 612.0;
        double baseH = isA4 ? 841.89 : 792.0;
        if (imgW > imgH)
            std::swap(baseW, baseH); // auto-orient landscape
        pageW = baseW;
        pageH = baseH;
        constexpr double kMargin = 36.0; // 0.5 inch
        const double availW = pageW - 2.0 * kMargin;
        const double availH = pageH - 2.0 * kMargin;
        const double scale = qMin(availW / double(imgW), availH / double(imgH));
        drawW = double(imgW) * scale;
        drawH = double(imgH) * scale;
        drawX = (pageW - drawW) * 0.5;
        drawY = (pageH - drawH) * 0.5;
    }

    const int imgObjId = allocObjId();
    const int contentObjId = allocObjId();
    const int pageObjId = allocObjId();

    // 1. Image XObject
    if (!beginObject(imgObjId, errorOut))
        return false;
    const QByteArray imgDict = QStringLiteral(
        "<< /Type /XObject /Subtype /Image /Width %1 /Height %2 "
        "/ColorSpace /DeviceRGB /BitsPerComponent 8 /Filter /DCTDecode /Length %3 >>\nstream\n")
        .arg(imgW).arg(imgH).arg(jpegBytes.size()).toLatin1();
    if (!writeRaw(imgDict, errorOut) || !writeRaw(jpegBytes, errorOut)
        || !writeRaw("\nendstream", errorOut) || !endObject(errorOut))
        return false;
    jpegBytes.clear();

    // 2. Page content stream
    const QByteArray content = QStringLiteral("q %1 0 0 %2 %3 %4 cm /Im0 Do Q")
        .arg(drawW, 0, 'f', 2).arg(drawH, 0, 'f', 2)
        .arg(drawX, 0, 'f', 2).arg(drawY, 0, 'f', 2).toLatin1();
    if (!beginObject(contentObjId, errorOut))
        return false;
    const QByteArray contentObj = QStringLiteral("<< /Length %1 >>\nstream\n")
        .arg(content.size()).toLatin1() + content + "\nendstream";
    if (!writeRaw(contentObj, errorOut) || !endObject(errorOut))
        return false;

    // 3. Page object
    if (!beginObject(pageObjId, errorOut))
        return false;
    const QByteArray pageDict = QStringLiteral(
        "<< /Type /Page /Parent %1 0 R /MediaBox [0 0 %2 %3] "
        "/Resources << /XObject << /Im0 %4 0 R >> >> /Contents %5 0 R >>")
        .arg(m_pagesId)
        .arg(pageW, 0, 'f', 2).arg(pageH, 0, 'f', 2)
        .arg(imgObjId).arg(contentObjId).toLatin1();
    if (!writeRaw(pageDict, errorOut) || !endObject(errorOut))
        return false;

    m_pageObjIds.push_back(pageObjId);
    return true;
}

bool PdfDocumentExporter::finish(QString *errorOut) {
    if (!m_active)
        return false;
    if (m_pageObjIds.isEmpty()) {
        if (errorOut)
            *errorOut = QStringLiteral("No photos could be added to the PDF.");
        cancel();
        return false;
    }

    // Pages tree object
    QByteArray kids;
    for (int id : m_pageObjIds)
        kids += QByteArray::number(id) + " 0 R ";
    if (!beginObject(m_pagesId, errorOut)
        || !writeRaw("<< /Type /Pages /Count " + QByteArray::number(m_pageObjIds.size())
                     + " /Kids [ " + kids + "] >>", errorOut)
        || !endObject(errorOut)) {
        cancel();
        return false;
    }

    // Catalog object
    if (!beginObject(m_catalogId, errorOut)
        || !writeRaw("<< /Type /Catalog /Pages " + QByteArray::number(m_pagesId) + " 0 R >>", errorOut)
        || !endObject(errorOut)) {
        cancel();
        return false;
    }

    // Optional /Info metadata dictionary (omitted when includeMetadata is false for privacy).
    int infoId = 0;
    if (m_options.includeMetadata) {
        infoId = allocObjId();
        QByteArray info = "<< /Creator " + pdfHexString(QStringLiteral("Chitra"));
        if (!m_title.isEmpty())
            info += " /Title " + pdfHexString(m_title);
        if (m_creationEpochMs > 0)
            info += " /CreationDate " + pdfDateString(m_creationEpochMs, m_tzOffsetSec);
        info += " >>";
        if (!beginObject(infoId, errorOut) || !writeRaw(info, errorOut) || !endObject(errorOut)) {
            cancel();
            return false;
        }
    }

    // Cross-reference table
    const qint64 xrefPos = m_pos;
    const int objCount = m_offsets.size() + 1; // object 0 + 1..N
    QByteArray xref = "xref\n0 " + QByteArray::number(objCount) + "\n0000000000 65535 f \n";
    for (qint64 off : m_offsets)
        xref += QStringLiteral("%1 00000 n \n").arg(off, 10, 10, QLatin1Char('0')).toLatin1();
    xref += "trailer\n<< /Size " + QByteArray::number(objCount)
          + " /Root " + QByteArray::number(m_catalogId) + " 0 R";
    if (infoId > 0)
        xref += " /Info " + QByteArray::number(infoId) + " 0 R";
    xref += " >>\nstartxref\n" + QByteArray::number(xrefPos) + "\n%%EOF\n";

    if (!writeRaw(xref, errorOut)) {
        cancel();
        return false;
    }

    const bool ok = m_file.commit();
    m_active = false;
    if (!ok) {
        if (errorOut)
            *errorOut = m_file.errorString();
        return false;
    }
    if (m_options.includeMetadata && m_creationEpochMs > 0)
        applyCaptureTimestamp(m_destPath, m_creationEpochMs);
    return true;
}

void PdfDocumentExporter::cancel() {
    if (!m_active)
        return;
    m_file.cancelWriting();
    m_active = false;
}

} // namespace chitra::exporting
