// Drag-out (#2): which file another app receives when photos are dragged out of Chitra,
// what it is called, and how it is staged next to the cache.

#pragma once

#include <QColor>
#include <QImage>
#include <QSet>
#include <QString>
#include <QUrl>
#include <QVector>

#include <functional>

#include "types.h"

namespace chitra {

class CacheManager;
class CatalogDb;

// A leaf filename safe to create in a directory; falls back to "<assetId>.jpg".
// Shared with Export.
QString sanitizeExportFilename(const QString &raw, const QString &fallbackAssetId);

namespace dragout {

// The file one dragged asset becomes.
struct Source {
    QString path;                         // file to hand out; empty until it is downloaded
    CacheTier fetchTier = CacheTier::Display; // what to download while path is empty
    QString fileName;                     // the name the receiving app sees
};

// What a photo becomes when dragged out (setting drag.format). Videos ignore it.
enum class Format {
    Auto,     // what other apps accept: see resolveSource
    Jpeg,     // always iCloud's display JPEG, which includes edits
    Original, // always the original file, without edits
};

// The Format named by a drag.format value ("auto", "jpeg", "original"); Auto for anything else.
Format formatFromSetting(const QString &value);

// Formats that browsers, chat apps and web uploads accept as images.
bool isWebFriendlyImage(const QString &suffix);

// Picks the file for an asset from what is cached (lookups only, never downloads):
//  - videos, in every format: the cached original, else the playback copy (fetching the
//    playback copy);
//  - Auto: unedited JPEG/PNG/GIF/WebP photos as the original; everything else (HEIC, RAW,
//    edited photos, Live Photo stills) as iCloud's display JPEG, which includes edits,
//    renamed to <stem>.jpg;
//  - Jpeg: every photo as the display JPEG;
//  - Original: every photo as its original file under its own name.
Source resolveSource(const LightAsset &asset, const CacheManager &cache, Format format = Format::Auto,
                     const CatalogDb *reader = nullptr);

// File extension from the first bytes of a file ("jpg", "png", "heic", ...), or empty.
QString sniffImageSuffix(const QString &path);

// fileName with its extension corrected to what the file at path really is, so a HEIC that
// iCloud served in place of a display JPEG is not dropped as ".jpg". Other files keep the name.
QString nameMatchingContent(const QString &fileName, const QString &path);

// Returns name, or name_1, name_2, ... so no two staged files collide; records the result.
QString uniqueName(const QString &name, QSet<QString> &claimed);

// Puts src at dest as a file of its own, so editing one never changes the other: a reflink
// (btrfs/xfs, no extra space), else a full copy, which can be slow. dest must not exist; a
// failed copy leaves nothing there.
bool placeFile(const QString &src, const QString &dest, QString *error = nullptr);

// Places a copy of every source that is there in dir (made only if there is one), under names of
// their own, and returns the copies. The first problem goes to error; stop ends it early.
QList<QUrl> stageFiles(const QVector<Source> &sources, const QString &dir, QString *error,
                       const std::function<bool()> &stop);

// Removes staged drag batches under root that are older than maxAgeSecs (all of them for 0).
// Other apps may still be reading a recent batch after the drop, so they stay for a while.
int pruneStaging(const QString &root, qint64 maxAgeSecs);

// The drag image: the first photo's thumbnail, stacked cards and a count badge for several.
QImage composePreview(const QString &thumbPath, int count, const QColor &accent,
                      const QColor &accentText, qreal devicePixelRatio);

} // namespace dragout
} // namespace chitra
