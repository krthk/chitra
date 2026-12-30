#include "dragout.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFontMetricsF>
#include <QPainter>
#include <QPainterPath>
#include <QtMath>

#include "cachemanager.h"

#ifdef Q_OS_LINUX
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace chitra {

QString sanitizeExportFilename(const QString &raw, const QString &fallbackAssetId) {
    QString normalized = raw;
    normalized.replace(QLatin1Char('\\'), QLatin1Char('/'));
    const QString leaf = QFileInfo(normalized).fileName();

    QString cleaned;
    cleaned.reserve(leaf.size());
    for (const QChar ch : leaf) {
        if (ch == QLatin1Char('/') || ch == QLatin1Char('\\')
            || ch.unicode() < 0x20 || ch.unicode() == 0x7F) {
            continue;
        }
        cleaned.append(ch);
    }
    cleaned = cleaned.trimmed();
    while (cleaned.startsWith(QLatin1Char('.')))
        cleaned.remove(0, 1);
    cleaned = cleaned.trimmed();
    // File systems take 255 bytes: keep the extension, and leave room for what a save appends.
    if (constexpr int kMaxBytes = 240; cleaned.toUtf8().size() > kMaxBytes) {
        const QString suffix = QFileInfo(cleaned).suffix();
        const QString ending = suffix.isEmpty() || suffix.size() > 10 ? QString() : QLatin1Char('.') + suffix;
        cleaned.chop(ending.size());
        while ((cleaned + ending).toUtf8().size() > kMaxBytes)
            cleaned.chop(cleaned.size() > 1 && cleaned.back().isLowSurrogate() ? 2 : 1);
        cleaned += ending;
    }

    if (!cleaned.isEmpty() && cleaned != QLatin1String(".") && cleaned != QLatin1String(".."))
        return cleaned;

    QString fallback;
    fallback.reserve(fallbackAssetId.size());
    for (const QChar ch : fallbackAssetId) {
        if (ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_'))
            fallback.append(ch);
    }
    if (fallback.isEmpty())
        fallback = QStringLiteral("photo");
    return fallback + QStringLiteral(".jpg");
}

namespace dragout {

namespace {

QString stemOf(const QString &name) {
    const QString stem = QFileInfo(name).completeBaseName();
    return stem.isEmpty() ? QStringLiteral("photo") : stem;
}

QString normalizedSuffix(const QString &suffix) {
    const QString s = suffix.toLower();
    if (s == QLatin1String("jpeg"))
        return QStringLiteral("jpg");
    if (s == QLatin1String("heif"))
        return QStringLiteral("heic");
    return s;
}

QString lookupOriginal(const LightAsset &asset, const CacheManager &cache, const CatalogDb *reader) {
    if (!asset.originalChecksum.isEmpty()) {
        if (QString p = cache.lookupPath(asset.originalChecksum, CacheTier::Original, true, reader); !p.isEmpty())
            return p;
    }
    return cache.lookupPath(asset.compositeKey(), CacheTier::Original, true, reader);
}

} // namespace

bool isWebFriendlyImage(const QString &suffix) {
    const QString s = normalizedSuffix(suffix);
    return s == QLatin1String("jpg") || s == QLatin1String("png") || s == QLatin1String("gif")
        || s == QLatin1String("webp");
}

CacheTier handoutTier(const LightAsset &asset) {
    if (asset.isVideo())
        return CacheTier::Video;
    const QString name = sanitizeExportFilename(asset.filename, asset.assetId);
    return !asset.isEdited() && isWebFriendlyImage(QFileInfo(name).suffix()) ? CacheTier::Original : CacheTier::Display;
}

Source resolveSource(const LightAsset &asset, const CacheManager &cache, const CatalogDb *reader) {
    Source s;
    const QString name = sanitizeExportFilename(asset.filename, asset.assetId);
    s.fetchTier = handoutTier(asset);
    if (s.fetchTier == CacheTier::Video) {
        s.fileName = name;
        s.path = lookupOriginal(asset, cache, reader);
        if (s.path.isEmpty()) {
            s.path = cache.lookupPath(asset.compositeKey(), CacheTier::Video, true, reader);
            if (!s.path.isEmpty())
                s.fileName = stemOf(name) + QLatin1Char('.') + QFileInfo(s.path).suffix();
        }
        return s;
    }

    if (s.fetchTier == CacheTier::Original) {
        s.fileName = name;
        s.path = lookupOriginal(asset, cache, reader);
        return s;
    }

    s.fileName = stemOf(name) + QStringLiteral(".jpg");
    const QString displayKey = asset.editedChecksum.isEmpty() ? asset.compositeKey() : asset.editedChecksum;
    s.path = cache.lookupPath(displayKey, CacheTier::Display, true, reader);
    if (s.path.isEmpty() && displayKey != asset.compositeKey())
        s.path = cache.lookupPath(asset.compositeKey(), CacheTier::Display, true, reader);
    return s;
}

QString sniffImageSuffix(const QString &path) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    const QByteArray h = f.read(16);
    if (h.startsWith("\xFF\xD8\xFF"))
        return QStringLiteral("jpg");
    if (h.startsWith("\x89PNG"))
        return QStringLiteral("png");
    if (h.startsWith("GIF8"))
        return QStringLiteral("gif");
    if (h.startsWith("RIFF") && h.mid(8, 4) == "WEBP")
        return QStringLiteral("webp");
    if (h.size() >= 12 && h.mid(4, 4) == "ftyp") {
        const QByteArray brand = h.mid(8, 4);
        if (brand == "avif" || brand == "avis")
            return QStringLiteral("avif");
        static const QByteArray heicBrands[] = {"heic", "heix", "hevc", "hevx", "heim", "heis",
                                                "hevm", "hevs", "mif1", "msf1"};
        for (const QByteArray &b : heicBrands) {
            if (brand == b)
                return QStringLiteral("heic");
        }
    }
    return {};
}

QString nameMatchingContent(const QString &fileName, const QString &path) {
    const QString actual = sniffImageSuffix(path);
    if (actual.isEmpty() || normalizedSuffix(QFileInfo(fileName).suffix()) == actual)
        return fileName;
    return stemOf(fileName) + QLatin1Char('.') + actual;
}

QString uniqueName(const QString &name, QSet<QString> &claimed) {
    QString candidate = name;
    const QFileInfo fi(name);
    const QString stem = stemOf(name);
    const QString suffix = fi.suffix();
    for (int n = 1; claimed.contains(candidate); ++n) {
        candidate = suffix.isEmpty() ? QStringLiteral("%1_%2").arg(stem, QString::number(n))
                                     : QStringLiteral("%1_%2.%3").arg(stem, QString::number(n), suffix);
    }
    claimed.insert(candidate);
    return candidate;
}

bool placeFile(const QString &src, const QString &dest, QString *error) {
    if (QFileInfo::exists(dest)) {
        if (error)
            *error = QStringLiteral("%1 already exists").arg(dest);
        return false;
    }
#ifdef Q_OS_LINUX
    const QByteArray s = QFile::encodeName(src);
    const QByteArray d = QFile::encodeName(dest);
    // A reflink is a separate file that shares blocks until written: free, and an app that
    // edits the dropped file in place cannot touch the cache.
    if (const int in = ::open(s.constData(), O_RDONLY | O_CLOEXEC); in >= 0) {
        const int out = ::open(d.constData(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        bool cloned = false;
        if (out >= 0) {
            cloned = ::ioctl(out, FICLONE, in) == 0;
            ::close(out);
            if (!cloned)
                ::unlink(d.constData());
        }
        ::close(in);
        if (cloned)
            return true;
    }
#endif
    // Never a hard link: it would share the cached file's bytes (#155).
    QFile in(src);
    if (in.copy(dest))
        return true;
    if (error)
        *error = in.errorString();
    return false;
}

QByteArray copiedFiles(const QList<QUrl> &urls) {
    QByteArray out = "copy";
    for (const QUrl &url : urls)
        out += '\n' + url.toEncoded();
    return out;
}

QList<QUrl> stageFiles(const QVector<Source> &sources, const QString &dir, QString *error,
                       const std::function<bool()> &stop) {
    QList<QUrl> urls;
    QSet<QString> claimed;
    bool madeDir = false;
    for (const Source &src : sources) {
        if (stop())
            break; // the copies would only be thrown away
        if (src.path.isEmpty() || !QFileInfo::exists(src.path)) {
            if (error->isEmpty())
                *error = QStringLiteral("%1 is missing").arg(src.fileName);
            continue;
        }
        if (!madeDir)
            madeDir = QDir().mkpath(dir);
        const QString dest = QDir(dir).filePath(uniqueName(nameMatchingContent(src.fileName, src.path), claimed));
        QString err;
        if (placeFile(src.path, dest, &err))
            urls.push_back(QUrl::fromLocalFile(dest));
        else if (error->isEmpty())
            *error = err;
    }
    return urls;
}

int pruneStaging(const QString &root, qint64 maxAgeSecs) {
    const QDir dir(root);
    if (!dir.exists())
        return 0;
    const QDateTime cutoff = QDateTime::currentDateTime().addSecs(-maxAgeSecs);
    int removed = 0;
    const QFileInfoList batches = dir.entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &batch : batches) {
        if (maxAgeSecs > 0 && batch.lastModified() > cutoff)
            continue;
        if (QDir(batch.absoluteFilePath()).removeRecursively())
            ++removed;
    }
    return removed;
}

QImage composePreview(const QString &thumbPath, int count, const QColor &accent,
                      const QColor &accentText, qreal devicePixelRatio) {
    const qreal dpr = devicePixelRatio > 0 ? devicePixelRatio : 1.0;
    const auto px = [dpr](qreal logical) { return logical * dpr; };
    const qreal box = px(104);
    const qreal pad = px(16);

    QImage thumb = thumbPath.isEmpty() ? QImage()
                                       : CacheManager::decodeImage(thumbPath, QSize(qRound(box), qRound(box)));
    QSizeF photo(box, box * 0.75);
    if (!thumb.isNull()) {
        thumb = thumb.scaled(QSize(qRound(box), qRound(box)), Qt::KeepAspectRatio, Qt::SmoothTransformation);
        photo = thumb.size();
    }

    QImage canvas(QSize(qCeil(box + 2 * pad), qCeil(box + 2 * pad)), QImage::Format_ARGB32_Premultiplied);
    canvas.fill(Qt::transparent);
    QPainter p(&canvas);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);

    const QPointF center(canvas.width() / 2.0, canvas.height() / 2.0);
    const QRectF photoRect(center.x() - photo.width() / 2, center.y() - photo.height() / 2,
                           photo.width(), photo.height());
    const qreal radius = px(8);

    // Stacked cards behind the photo say "several" before the badge is read.
    if (count > 1) {
        const int cards = count > 2 ? 2 : 1;
        for (int i = cards; i >= 1; --i) {
            p.save();
            p.translate(center);
            p.rotate(i == 1 ? 5.0 : -6.0);
            p.translate(-center);
            p.setPen(QPen(QColor(0, 0, 0, 90), px(1)));
            p.setBrush(QColor(236, 236, 236, 235));
            p.drawRoundedRect(photoRect, radius, radius);
            p.restore();
        }
    }

    QPainterPath clip;
    clip.addRoundedRect(photoRect, radius, radius);
    if (thumb.isNull()) {
        p.fillPath(clip, QColor(128, 128, 128, 220));
    } else {
        p.save();
        p.setClipPath(clip);
        p.drawImage(photoRect, thumb);
        p.restore();
    }
    p.setPen(QPen(QColor(0, 0, 0, 110), px(1)));
    p.setBrush(Qt::NoBrush);
    p.drawPath(clip);

    if (count > 1) {
        QFont font;
        font.setBold(true);
        font.setPixelSize(qRound(px(13)));
        p.setFont(font);
        const QString text = QString::number(count);
        const qreal h = px(24);
        const qreal w = qMax(h, QFontMetricsF(font).horizontalAdvance(text) + px(12));
        const QRectF badge(qMin(photoRect.right() - w / 2, canvas.width() - w), qMax<qreal>(0, photoRect.top() - h / 2), w, h);
        p.setPen(Qt::NoPen);
        p.setBrush(accent.isValid() ? accent : QColor(0x3b, 0x82, 0xf6));
        p.drawRoundedRect(badge, h / 2, h / 2);
        p.setPen(accentText.isValid() ? accentText : QColor(Qt::white));
        p.drawText(badge, Qt::AlignCenter, text);
    }
    p.end();

    canvas.setDevicePixelRatio(dpr);
    return canvas;
}

} // namespace dragout
} // namespace chitra
