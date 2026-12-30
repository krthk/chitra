// Headless image & PDF conversion engine for Export (JPEG, PNG, TIFF, PDF, Original).
// Runs entirely off the GUI thread, writes atomically via QSaveFile, rebuilds clean EXIF/GPS
// metadata (stripping embedded IFD1 thumbnails, MakerNotes, and carried QImage XMP/text),
// and streams multi-page PDFs one photo at a time.

#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QImage>
#include <QSaveFile>
#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdint>

namespace chitra::exporting {

enum class Format {
    Original,
    Jpeg,
    Png,
    Tiff,
    Pdf,
};

enum class PdfPageSize {
    Fit,
    Letter,
    A4,
};

// Structured failure codes so Backend translates user-facing messages while keeping raw Qt
// details for Diagnostics logs only.
enum class ErrorCode {
    None,
    CopyFailed,
    DecodeFailed,
    UnsupportedFormat,
    EncodeFailed,
    WriteFailed,
};

struct Result {
    bool ok = false;
    ErrorCode code = ErrorCode::None;
    QString detail; // raw English diagnostic detail (for Diagnostics log, never raw UI toasts)

    static Result success() { return {true, ErrorCode::None, {}}; }
    static Result failure(ErrorCode c, QString d = {}) { return {false, c, std::move(d)}; }
};

struct Options {
    Format format = Format::Jpeg;
    int jpegQuality = 92; // 70 (Small), 82 (Medium), 92 (High), 98 (Maximum)
    int maxEdgePx = 0;    // 0 = Full Size, 2048 = Large, 1280 = Medium, 640 = Small
    PdfPageSize pdfPageSize = PdfPageSize::Fit;
    bool combinePdf = true;
    bool includeMetadata = true; // EXIF / camera / capture date / PDF Info
    bool includeLocation = true; // GPS tags (only effective when includeMetadata is true)
};

QString formatId(Format format);
Format formatFromId(const QString &id);
QString formatExtension(Format format);

QString pdfPageId(PdfPageSize pageSize);
PdfPageSize pdfPageFromId(const QString &id);
// Default standard page size for the user's locale (Letter for ImperialUS, else A4).
PdfPageSize defaultStandardPdfPage();

// Returns a sanitized output filename with the extension swapped to match `format`
// (for Format::Original, keeps the sanitized original filename unchanged).
QString suggestedFilename(const QString &rawFilename, const QString &fallbackAssetId, Format format);

// Suggested filename for a combined multi-page PDF ("<Album>.pdf" or "Photos.pdf").
QString suggestedCombinedPdfFilename(const QString &albumTitle);

// Extracts a metadata-only raw TIFF EXIF block ("II*\0..." or "MM\0*...") from a JPEG (APP1),
// PNG (chunk-streamed eXIf, any file size), TIFF (IFD0/ExifIFD/GPSIFD without pixel strips),
// or HEIC/AVIF (via dynamic libheif when available). Returns empty if none found.
QByteArray extractExifTiffBlock(const QString &filePath);

// Rebuilds a clean, compact, metadata-only TIFF EXIF block from `tiff`:
//  - keeps only safe IFD0 metadata tags + ExifIFD + (when !stripLocation) GPSIFD;
//  - drops IFD1 embedded thumbnails and their payloads completely (no pre-edit leaks);
//  - drops un-rebasable MakerNotes/InteropIFD (keeping APP1 compact);
//  - sets Orientation (0x0112) to 1 (pixels are already auto-rotated upright);
//  - updates IFD0 ImageWidth/ImageLength (when present) and ExifIFD PixelXDimension/PixelYDimension;
//  - when stripLocation is true, omits the GPS IFD and all its bytes entirely.
// Returns empty if `tiff` is not a valid TIFF header or has no metadata to preserve.
QByteArray sanitizeExifTiff(const QByteArray &tiff, bool stripLocation, int newWidth = 0, int newHeight = 0);

// Metadata context for a single photo being exported.
struct PhotoMeta {
    QString title;
    QStringList exifFallbackPaths; // cached renditions tried in order if srcPath yields no EXIF
    qint64 captureEpochMs = 0;
    int tzOffsetSec = 0;
};

// Lets this process read photos of up to 512 MB in memory (134 MP) instead of Qt's 256 (#892). Before
// any thread reads one: the limit is Qt's, and for all of them.
void allowLargePhotos();

// Whether this computer can read photos named like this one; HEIC and RAW take optional plugins.
bool canDecode(const QString &filename);

// Converts and writes a single image file (JPEG, PNG, TIFF, or single-page PDF) atomically.
// For Format::Original, copies raw bytes atomically without re-encoding.
Result exportSingleImage(const QString &srcPath, const QString &destPath, const Options &options,
                         const PhotoMeta &meta);

// Streams a multi-page (or single-page) PDF with one image per page directly into a QSaveFile.
// Each photo is decoded, stripped of carried text, JPEG-encoded (/Filter /DCTDecode), written,
// and freed before the next so peak RAM stays flat regardless of page count.
class PdfDocumentExporter {
public:
    PdfDocumentExporter() = default;
    ~PdfDocumentExporter();

    PdfDocumentExporter(const PdfDocumentExporter &) = delete;
    PdfDocumentExporter &operator=(const PdfDocumentExporter &) = delete;

    Result begin(const QString &destPath, const Options &options, const QString &title,
                 qint64 creationEpochMs, int tzOffsetSec);
    Result addImagePage(const QString &srcPath);
    Result finish();
    void cancel();

    int pageCount() const { return m_pageObjIds.size(); }

private:
    Result writeRaw(const QByteArray &data);
    int allocObjId() { return m_nextObjId++; }
    Result beginObject(int objId);
    Result endObject();

    QSaveFile m_file;
    Options m_options;
    QString m_destPath;
    QString m_title;
    qint64 m_creationEpochMs = 0;
    int m_tzOffsetSec = 0;
    bool m_active = false;

    int m_nextObjId = 1;
    int m_catalogId = 0;
    int m_pagesId = 0;
    QVector<int> m_pageObjIds;
    QVector<qint64> m_offsets; // 1-indexed via m_offsets[objId - 1]
    qint64 m_pos = 0;
};

} // namespace chitra::exporting
