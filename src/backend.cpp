#include "backend.h"

#include <QClipboard>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>

#include <algorithm>

#include "cli.h"
#include "localfoldersource.h"
#include "portalfilepicker.h"

namespace chitra {

Backend::Options Backend::defaultOptions() {
    Options opts;
    const QString dataBase = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    const QString cacheBase = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    opts.dataDir = QDir(dataBase).filePath(QStringLiteral("chitra"));
    opts.cacheDir = QDir(cacheBase).filePath(QStringLiteral("chitra"));
    opts.sessionDir = QDir(opts.dataDir).filePath(QStringLiteral("icloud-session"));
    opts.syncExecutable = cli::findSyncExecutable(QCoreApplication::applicationDirPath());
    opts.autoStartICloud = qEnvironmentVariable("CHITRA_OFFLINE") != QLatin1String("1");
    return opts;
}

Backend::Backend(QObject *parent)
    : Backend(defaultOptions(), nullptr, parent) {}

Backend::Backend(const Options &opts, FilePicker *filePicker, QObject *parent)
    : QObject(parent),
      m_opts(opts),
      m_db(QDir(opts.dataDir).filePath(QStringLiteral("catalog.db"))),
      m_cache(&m_db, opts.cacheDir, static_cast<qint64>(m_originalsBudgetGb) * 1024LL * 1024LL * 1024LL),
      m_filePicker(filePicker ? filePicker : new PortalFilePicker(this)) {
    initialize(opts.autoStartICloud);
}

Backend::~Backend() {
    m_reloadCoalesceTimer.stop();
    if (m_icloudSource) {
        m_icloudSource->stop();
        m_icloudSource.reset();
    }
    // Destroy LocalFolderSource children before m_cache and m_db so their
    // background scan/thumbnail threads finish while storage is still alive.
    const auto locals = m_localSources.values();
    m_localSources.clear();
    for (LocalFolderSource *local : locals)
        delete local;
}

void Backend::initialize(bool autoStartICloud) {
    // Load persisted cache budget from settings in opts.dataDir.
    QSettings settings(QDir(m_opts.dataDir).filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    m_originalsBudgetGb = qBound(1, settings.value(QStringLiteral("originalsBudgetGb"), 4).toInt(), 100);
    m_cache.setOriginalsBudgetBytes(static_cast<qint64>(m_originalsBudgetGb) * 1024LL * 1024LL * 1024LL);

    // Coalesce high-frequency crawl batch notifications (~1.2s) so the grid appends smoothly
    // without hammering SQLite or flickering delegates.
    m_reloadCoalesceTimer.setSingleShot(true);
    m_reloadCoalesceTimer.setInterval(1200);
    connect(&m_reloadCoalesceTimer, &QTimer::timeout, this, &Backend::reloadCatalog);

    QString err;
    if (!m_db.open(&err)) {
        setError(err);
        return;
    }

    SourceInfo icloudInfo;
    icloudInfo.sourceId = QStringLiteral("icloud");
    icloudInfo.kind = QStringLiteral("icloud");
    icloudInfo.label = QStringLiteral("iCloud Photos");
    m_db.upsertSource(icloudInfo);

    qint64 cutoffMs = 0;
    const QVector<SourceInfo> existingSources = m_db.listSources();
    for (const SourceInfo &src : existingSources) {
        if (src.lastOpenedEpochMs > cutoffMs)
            cutoffMs = src.lastOpenedEpochMs;
        if (src.kind == QLatin1String("local")) {
            const QJsonObject cfg = QJsonDocument::fromJson(src.configJson.toUtf8()).object();
            const QString rootPath = cfg.value(QStringLiteral("rootPath")).toString();
            if (!rootPath.isEmpty() && QDir(rootPath).exists()) {
                auto *local = new LocalFolderSource(&m_db, &m_cache, rootPath, this);
                m_localSources.insert(local->sourceId(), local);
                attachSource(local);
                local->refresh();
            }
        }
    }
    m_rowModel.setNewCutoffEpochMs(cutoffMs);
    m_db.markSourceOpened(QStringLiteral("icloud"), QDateTime::currentMSecsSinceEpoch());

    connect(m_filePicker, &FilePicker::directoryPicked, this, [this](const QString &path) {
        const PickerPurpose purpose = m_pickerPurpose;
        m_pickerPurpose = PickerPurpose::None;
        if (purpose == PickerPurpose::AddLocalFolder) {
            addLocalFolderPath(path);
        } else if (purpose == PickerPurpose::ExportBatchDirectory) {
            performBatchExport(m_pendingExportAssets, path);
            m_pendingExportAssets.clear();
        }
    });
    connect(m_filePicker, &FilePicker::savePathPicked, this, [this](const QString &path) {
        const PickerPurpose purpose = m_pickerPurpose;
        m_pickerPurpose = PickerPurpose::None;
        if (purpose == PickerPurpose::ExportSingleFile && !m_pendingExportAssets.isEmpty()) {
            performSingleExport(m_pendingExportAssets.first(), path);
            m_pendingExportAssets.clear();
        }
    });
    connect(m_filePicker, &FilePicker::cancelled, this, [this] {
        m_pickerPurpose = PickerPurpose::None;
        m_pendingExportAssets.clear();
    });
    connect(m_filePicker, &FilePicker::failed, this, [this](const QString &msg) {
        m_pickerPurpose = PickerPurpose::None;
        m_pendingExportAssets.clear();
        setError(msg);
    });

    m_icloudSource = std::make_unique<ICloudSource>(&m_db, &m_cache, m_opts.sessionDir, m_opts.syncExecutable);
    attachSource(m_icloudSource.get());
    connect(m_icloudSource.get(), &ICloudSource::debugLogLine, this, [this](const QString &line) {
        if (m_debugLogs.size() >= 200)
            m_debugLogs.removeFirst();
        m_debugLogs.append(line);
        emit debugLogChanged();
    });
    connect(m_icloudSource.get(), &ICloudSource::processStopped, this, [this] {
        failPendingTransfersForSource(QStringLiteral("icloud"));
    });

    reloadCatalog();

    if (autoStartICloud && !m_opts.syncExecutable.isEmpty())
        m_icloudSource->start(true);
}

ThumbImageProvider *Backend::createImageProvider() {
    auto *provider = new ThumbImageProvider(
        &m_db,
        &m_cache,
        [this](const QString &sourceId, const QString &assetId, CacheTier tier, bool highPriority) {
            QMetaObject::invokeMethod(
                this,
                [this, sourceId, assetId, tier, highPriority] {
                    requestAssetFromSource(sourceId, assetId, tier, highPriority);
                },
                Qt::QueuedConnection);
        },
        [this](const QString &sourceId, const QString &assetId, CacheTier tier) {
            QMetaObject::invokeMethod(
                this,
                [this, sourceId, assetId, tier] {
                    cancelAssetFromSource(sourceId, assetId, tier);
                },
                Qt::QueuedConnection);
        });
    m_imageProvider = provider;
    return provider;
}

void Backend::attachSource(PhotoSource *source) {
    connect(source, &PhotoSource::catalogChanged, this, [this, source] {
        // Show the very first batch immediately (and local folder scans immediately);
        // coalesce rapid iCloud crawl pages to eliminate UI churn.
        if (source->kind() == QLatin1String("local") || !m_hasLoadedFirstBatch || m_rowModel.totalAssets() < 200) {
            m_hasLoadedFirstBatch = true;
            m_reloadCoalesceTimer.stop();
            reloadCatalog();
        } else {
            scheduleCatalogReload();
        }
    });

    connect(source, &PhotoSource::assetReady, this,
            [this](const QString &sourceId, const QString &assetId, CacheTier tier, const QString &localPath) {
                // Deliver directly to the waiting QQuickImageResponse — do NOT reset or rebuild
                // the row Repeater, which would flicker sibling tiles!
                if (m_imageProvider)
                    m_imageProvider->onAssetReady(sourceId, assetId, tier, localPath);

                const QString key = sourceId + QLatin1Char('|') + assetId;
                if (tier == CacheTier::Display && m_waitingClipboardKey == key) {
                    m_waitingClipboardKey.clear();
                    const QImage img = CacheManager::decodeImage(localPath);
                    if (!img.isNull() && QGuiApplication::clipboard()) {
                        QGuiApplication::clipboard()->setImage(img);
                        setNotice(tr("Copied photo to clipboard"));
                    }
                }

                if (tier == CacheTier::Original && m_waitingExportFiles.contains(key)) {
                    const QString destPath = m_waitingExportFiles.take(key);
                    QString err;
                    copyBytesAtomically(localPath, destPath, &err);
                    if (!err.isEmpty())
                        setError(err);
                    else
                        setNotice(tr("Exported %1").arg(QFileInfo(destPath).fileName()));
                }

                emit cacheChanged();
            });

    connect(source, &PhotoSource::assetFailed, this,
            [this](const QString &sourceId, const QString &assetId, CacheTier tier, const QString &reason) {
                if (m_imageProvider)
                    m_imageProvider->onAssetFailed(sourceId, assetId, tier, reason);

                const QString key = sourceId + QLatin1Char('|') + assetId;
                if (tier == CacheTier::Display && m_waitingClipboardKey == key) {
                    m_waitingClipboardKey.clear();
                    setError(tr("Could not decode image for clipboard."));
                }
                if (tier == CacheTier::Original && m_waitingExportFiles.contains(key)) {
                    m_waitingExportFiles.remove(key);
                    setError(reason.isEmpty() ? tr("Download failed.") : reason);
                }
            });

    connect(source, &PhotoSource::syncProgress, this,
            [this, source](const QString &, int synced, int total, const QString &phase) {
                // Keep iCloud crawl progress intact when a local folder finishes scanning.
                if (source->kind() == QLatin1String("local")
                    && (m_syncPhase == QLatin1String("crawl") || m_syncPhase == QLatin1String("changes"))) {
                    return;
                }
                m_syncSynced = synced;
                m_syncTotal = total;
                m_syncPhase = phase;
                emit syncChanged();
                // Flush any coalesced crawl batch as soon as sync returns to idle.
                if (phase == QLatin1String("idle") && m_reloadCoalesceTimer.isActive()) {
                    m_reloadCoalesceTimer.stop();
                    reloadCatalog();
                }
            });

    connect(source, &PhotoSource::authRequired, this, [this](const QString &state, const QString &hint) {
        m_authState = state;
        m_authHint = hint;
        if (m_icloudSource && !m_icloudSource->appleId().isEmpty())
            m_appleId = m_icloudSource->appleId();
        emit authChanged();
    });

    connect(source, &PhotoSource::errorOccurred, this, [this](const QString &msg) {
        setError(msg);
    });
}

void Backend::failPendingTransfersForSource(const QString &sourceId) {
    if (m_imageProvider)
        m_imageProvider->failAllWaitersForSource(sourceId);

    const QString prefix = sourceId + QLatin1Char('|');
    if (m_waitingClipboardKey.startsWith(prefix)) {
        m_waitingClipboardKey.clear();
        setError(tr("Sync stopped before clipboard copy completed."));
    }
    bool hadExports = false;
    for (auto it = m_waitingExportFiles.begin(); it != m_waitingExportFiles.end();) {
        if (it.key().startsWith(prefix)) {
            it = m_waitingExportFiles.erase(it);
            hadExports = true;
        } else {
            ++it;
        }
    }
    if (hadExports)
        setError(tr("Sync stopped before export completed."));
}

PhotoSource *Backend::sourceForId(const QString &sourceId) const {
    if (sourceId == QLatin1String("icloud"))
        return m_icloudSource.get();
    return m_localSources.value(sourceId, nullptr);
}

void Backend::requestAssetFromSource(const QString &sourceId, const QString &assetId,
                                     CacheTier tier, bool highPriority) {
    if (PhotoSource *src = sourceForId(sourceId))
        src->requestAsset(assetId, tier, highPriority);
}

void Backend::cancelAssetFromSource(const QString &sourceId, const QString &assetId, CacheTier tier) {
    if (PhotoSource *src = sourceForId(sourceId))
        src->cancelAssetRequests({assetId}, tier);
}

void Backend::scheduleCatalogReload() {
    if (!m_reloadCoalesceTimer.isActive())
        m_reloadCoalesceTimer.start();
}

void Backend::reloadCatalog() {
    const bool favsOnly = (m_activeView == QLatin1String("favorites"));
    QVector<LightAsset> items = m_db.loadLightAssets(m_activeSourceId, favsOnly);
    m_allCount = m_db.countAssets(m_activeSourceId, false);
    m_favoritesCount = m_db.countAssets(m_activeSourceId, true);
    m_newSinceLastOpenCount = m_db.countNewSince(m_activeSourceId, m_rowModel.newCutoffEpochMs());

    m_rowModel.setAssets(std::move(items));
    rebuildSourcesList();
    remapKeysAfterReload();

    emit catalogUpdated();
    emit focusChanged();
    emit viewerChanged();
    emit selectionChanged();
    emit cacheChanged();
}

void Backend::remapKeysAfterReload() {
    const int n = m_rowModel.totalAssets();
    if (n == 0) {
        m_focusedIndex = -1;
        m_focusedKey.clear();
        m_selectedKeys.clear();
        if (m_viewerOpen) {
            m_viewerOpen = false;
            m_viewerIndex = -1;
            m_viewerKey.clear();
        }
        return;
    }

    // Remap focused index by key so focus never drifts when new photos arrive at the top.
    if (!m_focusedKey.isEmpty()) {
        const int idx = m_rowModel.indexForKey(m_focusedKey);
        m_focusedIndex = (idx >= 0) ? idx : qBound(0, m_focusedIndex, n - 1);
    } else {
        m_focusedIndex = (m_focusedIndex < 0) ? 0 : qBound(0, m_focusedIndex, n - 1);
    }
    m_focusedKey = m_rowModel.assets().at(m_focusedIndex).compositeKey();

    // Remap viewer index by key so the open photo never jumps to a different photo mid-sync.
    if (m_viewerOpen) {
        const int idx = !m_viewerKey.isEmpty() ? m_rowModel.indexForKey(m_viewerKey) : -1;
        if (idx >= 0) {
            m_viewerIndex = idx;
        } else {
            m_viewerIndex = qBound(0, m_viewerIndex, n - 1);
            m_viewerKey = m_rowModel.assets().at(m_viewerIndex).compositeKey();
        }
    }

    // Prune any selected keys that were deleted from the current view.
    for (auto it = m_selectedKeys.begin(); it != m_selectedKeys.end();) {
        if (m_rowModel.indexForKey(*it) < 0)
            it = m_selectedKeys.erase(it);
        else
            ++it;
    }
    ++m_selectionRevision;
}

void Backend::rebuildSourcesList() {
    QVariantList list;
    for (const SourceInfo &s : m_db.listSources()) {
        list.push_back(QVariantMap{
            {QStringLiteral("sourceId"), s.sourceId},
            {QStringLiteral("kind"), s.kind},
            {QStringLiteral("label"), s.label},
            {QStringLiteral("itemCount"), s.itemCount},
        });
    }
    m_sourcesList = std::move(list);
    emit sourcesChanged();
}

QVariantMap Backend::viewerAsset() const {
    if (!m_viewerOpen || m_viewerIndex < 0 || m_viewerIndex >= m_rowModel.totalAssets())
        return {};
    return m_rowModel.assetAt(m_viewerIndex);
}

void Backend::setDebugLogEnabled(bool enabled) {
    if (m_debugLogEnabled == enabled)
        return;
    m_debugLogEnabled = enabled;
    emit debugLogChanged();
}

void Backend::setOriginalsBudgetGb(int gb) {
    const int clamped = qBound(1, gb, 100);
    if (m_originalsBudgetGb == clamped)
        return;
    m_originalsBudgetGb = clamped;
    m_cache.setOriginalsBudgetBytes(static_cast<qint64>(clamped) * 1024LL * 1024LL * 1024LL);
    QSettings settings(QDir(m_opts.dataDir).filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    settings.setValue(QStringLiteral("originalsBudgetGb"), clamped);
    emit cacheChanged();
}

double Backend::cacheThumbMb() const {
    return static_cast<double>(m_cache.thumbnailsBytes()) / (1024.0 * 1024.0);
}

double Backend::cacheOriginalsMb() const {
    return static_cast<double>(m_cache.originalsTierBytes()) / (1024.0 * 1024.0);
}

void Backend::setView(const QString &view) {
    const QString normalized = (view == QLatin1String("favorites")) ? QStringLiteral("favorites") : QStringLiteral("all");
    if (m_activeView == normalized)
        return;
    m_activeView = normalized;
    clearSelection();
    closeViewer();
    m_focusedIndex = -1;
    m_focusedKey.clear();
    reloadCatalog();
    emit viewChanged();
}

void Backend::setSourceFilter(const QString &sourceId) {
    if (m_activeSourceId == sourceId)
        return;
    m_activeSourceId = sourceId;
    clearSelection();
    closeViewer();
    m_focusedIndex = -1;
    m_focusedKey.clear();
    reloadCatalog();
    emit viewChanged();
}

void Backend::openViewer(int flatIndex) {
    if (flatIndex < 0 || flatIndex >= m_rowModel.totalAssets())
        return;
    m_viewerOpen = true;
    m_viewerIndex = flatIndex;
    m_focusedIndex = flatIndex;

    const LightAsset &a = m_rowModel.assets().at(flatIndex);
    m_viewerKey = a.compositeKey();
    m_focusedKey = m_viewerKey;

    if (!a.isLocal())
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);

    emit viewerChanged();
    emit focusChanged();
}

void Backend::closeViewer() {
    if (!m_viewerOpen)
        return;
    m_viewerOpen = false;
    m_viewerKey.clear();
    emit viewerChanged();
}

void Backend::stepViewer(int delta) {
    if (!m_viewerOpen || m_rowModel.totalAssets() == 0)
        return;
    const int next = qBound(0, m_viewerIndex + delta, m_rowModel.totalAssets() - 1);
    if (next == m_viewerIndex)
        return;
    m_viewerIndex = next;
    m_focusedIndex = next;

    const LightAsset &a = m_rowModel.assets().at(next);
    m_viewerKey = a.compositeKey();
    m_focusedKey = m_viewerKey;
    if (!a.isLocal())
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);

    emit viewerChanged();
    emit focusChanged();
    const int row = m_rowModel.rowForAssetIndex(next);
    if (row >= 0)
        emit scrollToRowRequested(row);
}

void Backend::setFocusedIndex(int flatIndex) {
    if (m_rowModel.totalAssets() == 0)
        return;
    const int clamped = qBound(0, flatIndex, m_rowModel.totalAssets() - 1);
    const QString key = m_rowModel.assets().at(clamped).compositeKey();
    if (m_focusedIndex == clamped && m_focusedKey == key)
        return;
    m_focusedIndex = clamped;
    m_focusedKey = key;
    emit focusChanged();
}

void Backend::moveFocus(int delta) {
    if (m_rowModel.totalAssets() == 0)
        return;
    const int next = qBound(0, (m_focusedIndex < 0 ? 0 : m_focusedIndex) + delta, m_rowModel.totalAssets() - 1);
    setFocusedIndex(next);
    const int row = m_rowModel.rowForAssetIndex(next);
    if (row >= 0)
        emit scrollToRowRequested(row);
}

void Backend::moveFocusRow(int deltaRows) {
    if (m_rowModel.totalAssets() == 0)
        return;
    moveFocus(deltaRows * m_rowModel.columns());
}

void Backend::openFocused() {
    if (m_focusedIndex >= 0 && m_focusedIndex < m_rowModel.totalAssets())
        openViewer(m_focusedIndex);
}

void Backend::toggleSelected(int flatIndex) {
    if (flatIndex < 0 || flatIndex >= m_rowModel.totalAssets())
        return;
    const QString key = m_rowModel.assets().at(flatIndex).compositeKey();
    if (m_selectedKeys.contains(key))
        m_selectedKeys.remove(key);
    else
        m_selectedKeys.insert(key);
    m_lastSelectedAnchorKey = key;
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::selectRangeTo(int flatIndex) {
    if (flatIndex < 0 || flatIndex >= m_rowModel.totalAssets())
        return;
    int anchor = m_lastSelectedAnchorKey.isEmpty() ? m_focusedIndex : m_rowModel.indexForKey(m_lastSelectedAnchorKey);
    if (anchor < 0)
        anchor = qMax(0, m_focusedIndex);
    const int lo = qMin(anchor, flatIndex);
    const int hi = qMax(anchor, flatIndex);
    for (int i = lo; i <= hi; ++i)
        m_selectedKeys.insert(m_rowModel.assets().at(i).compositeKey());
    m_lastSelectedAnchorKey = m_rowModel.assets().at(flatIndex).compositeKey();
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::clearSelection() {
    if (m_selectedKeys.isEmpty())
        return;
    m_selectedKeys.clear();
    m_lastSelectedAnchorKey.clear();
    ++m_selectionRevision;
    emit selectionChanged();
}

bool Backend::isSelected(int flatIndex) const {
    if (flatIndex < 0 || flatIndex >= m_rowModel.totalAssets())
        return false;
    return m_selectedKeys.contains(m_rowModel.assets().at(flatIndex).compositeKey());
}

void Backend::prioritizeViewport(int firstRow, int lastRow) {
    if (!m_icloudSource || !m_icloudSource->isRunning())
        return;
    const auto &rows = m_rowModel.rows();
    if (rows.isEmpty())
        return;

    const int lo = qBound(0, firstRow, rows.size() - 1);
    const int hi = qBound(lo, lastRow, rows.size() - 1);

    QStringList missingICloudIds;
    const auto &items = m_rowModel.assets();
    for (int r = lo; r <= hi; ++r) {
        const auto &row = rows[r];
        if (row.isHeader)
            continue;
        for (int k = 0; k < row.count; ++k) {
            const int idx = row.startIndex + k;
            if (idx < 0 || idx >= items.size())
                continue;
            const LightAsset &a = items[idx];
            if (a.isLocal() || a.sourceId != QLatin1String("icloud"))
                continue;
            const QString thumbKey = a.thumbChecksum.isEmpty() ? a.compositeKey() : a.thumbChecksum;
            if (m_cache.lookupPath(thumbKey, CacheTier::Thumb, false).isEmpty())
                missingICloudIds.push_back(a.assetId);
        }
    }

    if (!missingICloudIds.isEmpty())
        m_icloudSource->requestAssets(missingICloudIds, CacheTier::Thumb, true);
}

void Backend::copyAssetToClipboard(int flatIndex) {
    const int idx = (flatIndex >= 0) ? flatIndex : (m_viewerOpen ? m_viewerIndex : m_focusedIndex);
    if (idx < 0 || idx >= m_rowModel.totalAssets())
        return;

    const LightAsset &a = m_rowModel.assets().at(idx);
    QString path;
    if (a.isLocal()) {
        path = a.localPath;
    } else {
        const QString displayKey = !a.editedChecksum.isEmpty() ? a.editedChecksum : a.compositeKey();
        path = m_cache.lookupPath(displayKey, CacheTier::Display, true);
        if (path.isEmpty())
            path = m_cache.lookupPath(a.compositeKey(), CacheTier::Display, true);
        if (path.isEmpty() && !a.originalChecksum.isEmpty())
            path = m_cache.lookupPath(a.originalChecksum, CacheTier::Original, true);
    }

    if (path.isEmpty()) {
        m_waitingClipboardKey = a.compositeKey();
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);
        setNotice(tr("Downloading photo for clipboard…"));
        return;
    }

    const QImage img = CacheManager::decodeImage(path);
    if (img.isNull()) {
        setError(tr("Could not decode image for clipboard."));
        return;
    }
    if (QGuiApplication::clipboard()) {
        QGuiApplication::clipboard()->setImage(img);
        setNotice(tr("Copied photo to clipboard"));
    }
}

QString Backend::resolveExportableFile(const LightAsset &asset) const {
    if (asset.isLocal())
        return asset.localPath;
    if (!asset.originalChecksum.isEmpty()) {
        if (const QString p = m_cache.lookupPath(asset.originalChecksum, CacheTier::Original, false); !p.isEmpty())
            return p;
    }
    return m_cache.lookupPath(asset.compositeKey(), CacheTier::Original, false);
}

void Backend::exportCurrentOrSelected() {
    QVector<LightAsset> targets;
    if (!m_selectedKeys.isEmpty()) {
        QList<int> indices;
        for (const QString &key : m_selectedKeys) {
            const int idx = m_rowModel.indexForKey(key);
            if (idx >= 0)
                indices.push_back(idx);
        }
        std::sort(indices.begin(), indices.end());
        for (int idx : indices)
            targets.push_back(m_rowModel.assets().at(idx));
    } else {
        const int idx = m_viewerOpen ? m_viewerIndex : m_focusedIndex;
        if (idx >= 0 && idx < m_rowModel.totalAssets())
            targets.push_back(m_rowModel.assets().at(idx));
    }

    if (targets.isEmpty())
        return;

    m_pendingExportAssets = targets;
    if (targets.size() == 1) {
        m_pickerPurpose = PickerPurpose::ExportSingleFile;
        const QString name = targets.first().filename.isEmpty()
            ? QStringLiteral("photo.jpg")
            : targets.first().filename;
        m_filePicker->saveFile(tr("Export Original"), name);
    } else {
        m_pickerPurpose = PickerPurpose::ExportBatchDirectory;
        m_filePicker->pickDirectory(tr("Choose Export Folder"));
    }
}

void Backend::performSingleExport(const LightAsset &asset, const QString &destPath) {
    const QString srcPath = resolveExportableFile(asset);
    if (srcPath.isEmpty()) {
        m_waitingExportFiles.insert(asset.compositeKey(), destPath);
        requestAssetFromSource(asset.sourceId, asset.assetId, CacheTier::Original, true);
        setNotice(tr("Downloading original for export…"));
        return;
    }

    QEventLoopLocker locker;
    QString err;
    copyBytesAtomically(srcPath, destPath, &err);
    if (!err.isEmpty())
        setError(err);
    else
        setNotice(tr("Exported %1").arg(QFileInfo(destPath).fileName()));
}

void Backend::performBatchExport(const QVector<LightAsset> &assets, const QString &destDir) {
    QEventLoopLocker locker;
    int exportedNow = 0;
    int queued = 0;
    QSet<QString> claimedPaths;

    for (const LightAsset &asset : assets) {
        const QString baseName = asset.filename.isEmpty() ? (asset.assetId + QStringLiteral(".jpg")) : asset.filename;
        const QFileInfo fi(baseName);
        const QString stem = fi.completeBaseName();
        const QString suffix = fi.suffix();

        // Guarantee unique destination path across both existing disk files AND queued batch items.
        QString destPath = QDir(destDir).filePath(baseName);
        int counter = 1;
        while (QFileInfo::exists(destPath) || claimedPaths.contains(destPath)) {
            const QString candidate = suffix.isEmpty()
                ? QStringLiteral("%1_%2").arg(stem).arg(counter)
                : QStringLiteral("%1_%2.%3").arg(stem).arg(counter).arg(suffix);
            destPath = QDir(destDir).filePath(candidate);
            ++counter;
        }
        claimedPaths.insert(destPath);

        const QString srcPath = resolveExportableFile(asset);
        if (srcPath.isEmpty()) {
            m_waitingExportFiles.insert(asset.compositeKey(), destPath);
            requestAssetFromSource(asset.sourceId, asset.assetId, CacheTier::Original, true);
            ++queued;
        } else {
            QString err;
            copyBytesAtomically(srcPath, destPath, &err);
            if (!err.isEmpty())
                setError(err);
            else
                ++exportedNow;
        }
    }

    if (queued > 0)
        setNotice(tr("Downloading %Ln originals for export…", "", queued));
    else if (exportedNow > 0)
        setNotice(tr("Exported %Ln photos", "", exportedNow));
}

void Backend::copyBytesAtomically(const QString &srcPath, const QString &destPath, QString *errorOut) {
    QFile in(srcPath);
    if (!in.open(QIODevice::ReadOnly)) {
        if (errorOut)
            *errorOut = in.errorString();
        return;
    }

    QSaveFile out(destPath);
    out.setDirectWriteFallback(false);
    if (!out.open(QIODevice::WriteOnly)) {
        if (errorOut)
            *errorOut = out.errorString();
        return;
    }

    constexpr qint64 kChunk = 256 * 1024;
    while (!in.atEnd()) {
        const QByteArray chunk = in.read(kChunk);
        if (chunk.isEmpty()) {
            if (in.error() != QFileDevice::NoError) {
                out.cancelWriting();
                if (errorOut)
                    *errorOut = in.errorString();
                return;
            }
            break;
        }
        if (out.write(chunk) != chunk.size()) {
            out.cancelWriting();
            if (errorOut)
                *errorOut = out.errorString();
            return;
        }
    }

    if (!out.commit() && errorOut)
        *errorOut = out.errorString();
}

QVariantList Backend::dragUrlsForIndex(int flatIndex) const {
    // Strictly side-effect-free! Never triggers network downloads while scrolling.
    QVariantList urls;
    QList<int> indices;
    if (flatIndex >= 0 && flatIndex < m_rowModel.totalAssets()) {
        const QString clickedKey = m_rowModel.assets().at(flatIndex).compositeKey();
        if (!m_selectedKeys.isEmpty() && m_selectedKeys.contains(clickedKey)) {
            for (const QString &key : m_selectedKeys) {
                const int idx = m_rowModel.indexForKey(key);
                if (idx >= 0)
                    indices.push_back(idx);
            }
            std::sort(indices.begin(), indices.end());
        } else {
            indices << flatIndex;
        }
    }

    for (int idx : indices) {
        const LightAsset &a = m_rowModel.assets().at(idx);
        QString path = resolveExportableFile(a);
        if (path.isEmpty() && !a.isLocal()) {
            const QString displayKey = !a.editedChecksum.isEmpty() ? a.editedChecksum : a.compositeKey();
            path = m_cache.lookupPath(displayKey, CacheTier::Display, false);
            if (path.isEmpty())
                path = m_cache.lookupPath(a.compositeKey(), CacheTier::Display, false);
        }
        if (!path.isEmpty() && QFileInfo::exists(path))
            urls.push_back(QUrl::fromLocalFile(path));
    }
    return urls;
}

void Backend::addLocalFolder() {
    m_pickerPurpose = PickerPurpose::AddLocalFolder;
    m_filePicker->pickDirectory(tr("Choose Local Photo Folder"));
}

QString Backend::addLocalFolderPath(const QString &folderPath) {
    const QString cleaned = QDir::cleanPath(QFileInfo(folderPath).absoluteFilePath());
    if (cleaned.isEmpty() || !QDir(cleaned).exists()) {
        setError(tr("Folder not found: %1").arg(folderPath));
        return {};
    }

    const QString sid = LocalFolderSource::makeSourceId(cleaned);
    if (!m_localSources.contains(sid)) {
        auto *local = new LocalFolderSource(&m_db, &m_cache, cleaned, this);
        m_localSources.insert(sid, local);
        attachSource(local);
        local->refresh();
    } else {
        m_localSources.value(sid)->refresh();
    }
    rebuildSourcesList();
    return sid;
}

void Backend::removeLocalFolder(const QString &sourceId) {
    // Synchronously stop and destroy LocalFolderSource BEFORE removing DB rows so
    // an active scan cannot re-insert orphaned assets after removeSource().
    if (auto *local = m_localSources.take(sourceId))
        delete local;
    m_db.removeSource(sourceId);
    if (m_activeSourceId == sourceId)
        m_activeSourceId.clear();
    reloadCatalog();
    emit viewChanged();
}

void Backend::refreshNow() {
    clearNotice();
    if (m_icloudSource && (m_activeSourceId.isEmpty() || m_activeSourceId == QLatin1String("icloud")))
        m_icloudSource->refresh();
    for (auto *local : m_localSources) {
        if (m_activeSourceId.isEmpty() || m_activeSourceId == local->sourceId())
            local->refresh();
    }
}

void Backend::onWindowActivated() {
    if (m_lastFocusRefresh.isValid() && m_lastFocusRefresh.elapsed() < 20000)
        return;
    m_lastFocusRefresh.start();
    if (!m_icloudSource)
        return;
    if (m_authState == QLatin1String("authenticated")) {
        m_icloudSource->refresh();
    } else if (m_authState == QLatin1String("offline") && m_opts.autoStartICloud && !m_opts.syncExecutable.isEmpty()) {
        // Auto-restart a stopped sidecar when the user returns to Chitra.
        m_icloudSource->start(true);
    }
}

void Backend::signIn(const QString &appleId, const QString &password) {
    clearNotice();
    m_appleId = appleId.trimmed().toLower();
    emit authChanged();
    if (m_icloudSource)
        m_icloudSource->signIn(m_appleId, password);
}

void Backend::submit2FA(const QString &code) {
    clearNotice();
    if (m_icloudSource)
        m_icloudSource->submit2FA(code);
}

void Backend::retryAuth() {
    clearNotice();
    if (m_icloudSource)
        m_icloudSource->resumeAuth(m_appleId);
}

void Backend::clearNotice() {
    if (!m_errorMessage.isEmpty() || !m_noticeMessage.isEmpty()) {
        m_errorMessage.clear();
        m_noticeMessage.clear();
        emit noticeChanged();
    }
}

void Backend::reformatDates() {
    m_rowModel.reformatLabels();
}

void Backend::setNotice(const QString &msg) {
    m_errorMessage.clear();
    m_noticeMessage = msg;
    emit noticeChanged();
}

void Backend::setError(const QString &msg) {
    m_errorMessage = msg;
    emit noticeChanged();
}

} // namespace chitra
