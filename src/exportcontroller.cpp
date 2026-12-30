#include "exportcontroller.h"

#include <QMetaObject>
#include <QThreadPool>

#include <utility>

#include "catalogdb.h"
#include "settingsstore.h"

namespace chitra {

namespace {
const QString kFormatKey = QStringLiteral("export/format");
const QString kQualityKey = QStringLiteral("export/jpeg_quality");
const QString kMaxEdgeKey = QStringLiteral("export/max_edge_px");
const QString kPdfPageKey = QStringLiteral("export/pdf_page_size");
const QString kPdfCombineKey = QStringLiteral("export/pdf_combine");
const QString kMetadataKey = QStringLiteral("export/include_metadata");
const QString kLocationKey = QStringLiteral("export/include_location");
} // namespace

ExportController::ExportController(QThreadPool *pool, CatalogDb *db, SettingsStore *settings, Hooks hooks,
                                   QObject *parent)
    : QObject(parent),
      m_pool(pool),
      m_db(db),
      m_settings(settings),
      m_hooks(std::move(hooks)) {
    m_options.format = exporting::formatFromId(m_settings->value(kFormatKey, QStringLiteral("jpeg")).toString());
    m_savedFormat = m_options.format;
    m_options.jpegQuality = qBound(1, m_settings->value(kQualityKey, 92).toInt(), 100);
    m_options.maxEdgePx = qMax(0, m_settings->value(kMaxEdgeKey, 0).toInt());
    m_options.pdfPageSize = exporting::pdfPageFromId(m_settings->value(kPdfPageKey, QStringLiteral("fit")).toString());
    m_options.combinePdf = m_settings->value(kPdfCombineKey, true).toBool();
    m_options.includeMetadata = m_settings->value(kMetadataKey, true).toBool();
    m_options.includeLocation = m_settings->value(kLocationKey, true).toBool();
}

bool ExportController::canExport() const {
    return m_options.format == exporting::Format::Original ? !m_targets.isEmpty() : m_photoCount > 0;
}

void ExportController::setFormat(const QString &id) {
    const exporting::Format next = exporting::formatFromId(id);
    if (hasOnlyVideos() && next != exporting::Format::Original)
        return;
    if (m_options.format == next)
        return;
    m_options.format = next;
    m_forcedOriginalForVideo = false;
    m_savedFormat = next;
    persistOptions();
    emit optionsChanged();
}

template <typename T>
void ExportController::setOption(T &option, T value) {
    if (option == value)
        return;
    option = value;
    persistOptions();
    emit optionsChanged();
}

void ExportController::setJpegQuality(int quality) {
    setOption(m_options.jpegQuality, qBound(1, quality, 100));
}

void ExportController::setMaxEdgePx(int px) {
    setOption(m_options.maxEdgePx, qMax(0, px));
}

void ExportController::setPdfPageSize(const QString &id) {
    setOption(m_options.pdfPageSize, exporting::pdfPageFromId(id));
}

void ExportController::setCombinePdf(bool combine) {
    setOption(m_options.combinePdf, combine);
}

void ExportController::setIncludeMetadata(bool include) {
    setOption(m_options.includeMetadata, include);
}

void ExportController::setIncludeLocation(bool include) {
    setOption(m_options.includeLocation, include);
}

void ExportController::persistOptions() {
    m_settings->setValue(kFormatKey, exporting::formatId(m_savedFormat));
    m_settings->setValue(kQualityKey, m_options.jpegQuality);
    m_settings->setValue(kMaxEdgeKey, m_options.maxEdgePx);
    m_settings->setValue(kPdfPageKey, exporting::pdfPageId(m_options.pdfPageSize));
    m_settings->setValue(kPdfCombineKey, m_options.combinePdf);
    m_settings->setValue(kMetadataKey, m_options.includeMetadata);
    m_settings->setValue(kLocationKey, m_options.includeLocation);
}

void ExportController::openWithBundle(TargetBundle bundle) {
    ++m_albumLoadGen;
    const bool wasLoading = std::exchange(m_loading, false);
    if (bundle.assets.isEmpty()) {
        if (m_asking || wasLoading) // shortcuts stay off while an album loads
            close();
        return;
    }

    m_targets = std::move(bundle.assets);
    m_albumTitle = std::move(bundle.albumTitle);
    m_photoCount = 0;
    m_videoCount = 0;
    for (const LightAsset &a : m_targets) {
        if (a.isVideo())
            ++m_videoCount;
        else
            ++m_photoCount;
    }

    // If only videos are targeted, select Original for this dialog without clobbering the user's
    // saved photo format preference.
    if (hasOnlyVideos()) {
        if (m_options.format != exporting::Format::Original) {
            m_options.format = exporting::Format::Original;
            m_forcedOriginalForVideo = true;
        }
    } else if (m_forcedOriginalForVideo) {
        m_options.format = m_savedFormat;
        m_forcedOriginalForVideo = false;
    }

    m_asking = true;
    emit changed();
    emit optionsChanged();
}

// The dialog is over: nothing of what it was opened for stays.
void ExportController::close() {
    m_asking = false;
    m_targets.clear();
    m_photoCount = 0;
    m_videoCount = 0;
    m_albumTitle.clear();
    if (std::exchange(m_forcedOriginalForVideo, false))
        m_options.format = m_savedFormat;
    emit changed();
    emit optionsChanged();
}

void ExportController::openForCurrentOrSelected() {
    openWithBundle(m_hooks.currentOrSelected());
}

void ExportController::openForViewer() {
    openWithBundle(m_hooks.viewerOpen() ? m_hooks.currentOrSelected() : TargetBundle{});
}

void ExportController::openForAlbum(const QString &sourceId, const QString &albumId, const QString &albumTitle) {
    if (sourceId.isEmpty() || albumId.isEmpty())
        return;
    const int gen = ++m_albumLoadGen;
    m_loading = true;
    emit changed();

    const QString dbPath = m_db->dbPath();
    const Library lib = sourceId == QLatin1String("icloud_shared") ? Library::Both : m_hooks.effectiveLibrary();
    m_pool->start([this, gen, dbPath, sourceId, albumId, albumTitle, lib] { // ~Backend waits for the pool
        CatalogDb reader(dbPath);
        QVector<LightAsset> assets;
        int uploads = 0; // files with nothing in iCloud to export yet
        bool ok = reader.openReadOnly();
        if (ok) {
            CatalogFilter filter;
            filter.albumSourceId = sourceId;
            filter.albumId = albumId;
            filter.library = lib;
            ok = reader.streamGridAssets(filter, -1, [&](const GridAssetRow &row) {
                if (row.sourceId == "upload") {
                    ++uploads;
                    return true;
                }
                const auto toQ = [](std::string_view sv) {
                    return QString::fromUtf8(sv.data(), qsizetype(sv.size()));
                };
                LightAsset a;
                a.sourceId = toQ(row.sourceId);
                a.assetId = toQ(row.assetId);
                a.filename = toQ(row.filename);
                a.thumbChecksum = toQ(row.thumbChecksum);
                a.editedChecksum = toQ(row.editedChecksum);
                a.captureEpochMs = row.asset.captureEpochMs;
                a.addedEpochMs = row.asset.addedEpochMs;
                a.tzOffsetSec = row.asset.tzOffsetSec();
                a.localDay = row.asset.localDay;
                a.width = row.asset.width;
                a.height = row.asset.height;
                a.flags = row.asset.flags;
                a.durationSec = row.asset.durationSec;
                assets.push_back(std::move(a));
                return true;
            });
        }
        QMetaObject::invokeMethod(this, [this, gen, ok, assets = std::move(assets), uploads, albumTitle]() mutable {
            if (gen != m_albumLoadGen)
                return;
            m_loading = false;
            if (!ok) {
                emit changed();
                m_hooks.error(tr("Couldn’t read this album’s photos."));
                return;
            }
            if (uploads > 0)
                m_hooks.notice(m_hooks.skippedUploads(uploads));
            if (assets.isEmpty()) {
                emit changed();
                if (uploads == 0)
                    m_hooks.notice(tr("This album has no photos to export."));
                return;
            }
            openWithBundle({std::move(assets), albumTitle});
        }, Qt::QueuedConnection);
    });
}

void ExportController::confirm() {
    if (!m_asking || !canExport())
        return;

    const exporting::Options chosen = m_options;
    QVector<LightAsset> toExport;
    toExport.reserve(m_targets.size());
    for (const LightAsset &a : m_targets) {
        if (chosen.format == exporting::Format::Original || !a.isVideo())
            toExport.push_back(a);
    }
    const QString album = m_albumTitle;
    close();
    m_hooks.startWithPicker(toExport, chosen, album); // canExport(): there are some
}

void ExportController::cancel() {
    ++m_albumLoadGen;
    if (std::exchange(m_loading, false) || m_asking)
        close();
}

} // namespace chitra
