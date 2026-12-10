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
#include <QMetaObject>
#include <QPair>
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QUrl>

#include <algorithm>

#include "cli.h"
#include "localfoldersource.h"
#include "portalfilepicker.h"

namespace chitra {

namespace {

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

bool isBusyPhase(const QString &phase) {
    return phase == QLatin1String("crawl")
        || phase == QLatin1String("changes")
        || phase == QLatin1String("scanning");
}

} // namespace

Backend::Options Backend::defaultOptions() {
    Options opts;
    const QString dataBase = QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    const QString cacheBase = QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation);
    opts.dataDir = QDir(dataBase).filePath(QStringLiteral("chitra"));
    opts.cacheDir = QDir(cacheBase).filePath(QStringLiteral("chitra"));
    opts.sessionDir = QDir(opts.dataDir).filePath(QStringLiteral("icloud-session"));
    opts.syncExecutable = cli::findSyncExecutable(QCoreApplication::applicationDirPath());
    opts.autoStartICloud = qEnvironmentVariable("CHITRA_OFFLINE") != QLatin1String("1");
    opts.localFolders = readLocalFoldersFlag(opts.dataDir);
    // The bench harness must never start the sidecar, so never touches the network.
    if (qEnvironmentVariableIsSet("CHITRA_BENCH")) {
        opts.syncExecutable.clear();
        opts.autoStartICloud = false;
    }
    return opts;
}

bool Backend::readLocalFoldersFlag(const QString &dataDir) {
    const QString env = qEnvironmentVariable("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS").trimmed().toLower();
    if (!env.isEmpty())
        return env == QLatin1String("1") || env == QLatin1String("true")
            || env == QLatin1String("yes") || env == QLatin1String("on");
    // TODO(F0.4): move to `[experimental] local_folders` in ~/.config/chitra/config.toml.
    // Until then it lives in settings.ini as the same [experimental] group and key.
    QSettings settings(QDir(dataDir).filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    return settings.value(QStringLiteral("experimental/local_folders"), false).toBool();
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
    m_budgetTimer.stop();
    m_noticeTimer.stop();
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
    m_ioPool.waitForDone();
}

void Backend::initialize(bool autoStartICloud) {
    m_ioPool.setMaxThreadCount(2);

    // Load persisted cache budget from settings in opts.dataDir.
    QSettings settings(QDir(m_opts.dataDir).filePath(QStringLiteral("settings.ini")), QSettings::IniFormat);
    m_originalsBudgetGb = qBound(1, settings.value(QStringLiteral("originalsBudgetGb"), 4).toInt(), 100);
    m_cache.setOriginalsBudgetBytes(static_cast<qint64>(m_originalsBudgetGb) * 1024LL * 1024LL * 1024LL);

    // Keep backend.dateBuckets in sync whenever PhotoRowModel recomputes rows for a new column count.
    connect(&m_rowModel, &PhotoRowModel::columnsChanged, this, &Backend::catalogUpdated);

    // Coalesce high-frequency crawl batch notifications (~1.2s) so the grid appends smoothly
    // without hammering SQLite or flickering delegates.
    m_reloadCoalesceTimer.setSingleShot(true);
    m_reloadCoalesceTimer.setInterval(1200);
    connect(&m_reloadCoalesceTimer, &QTimer::timeout, this, &Backend::reloadCatalog);

    // Coalesce Tier-2 cache budget enforcement onto a 3-second single-shot timer off the GUI thread.
    m_budgetTimer.setSingleShot(true);
    m_budgetTimer.setInterval(3000);
    connect(&m_budgetTimer, &QTimer::timeout, this, &Backend::runOriginalsBudgetEnforce);

    // Auto-dismiss transient notices after 4 seconds (errors persist until dismissed).
    m_noticeTimer.setSingleShot(true);
    m_noticeTimer.setInterval(4000);
    connect(&m_noticeTimer, &QTimer::timeout, this, [this] {
        if (!m_noticeMessage.isEmpty()) {
            m_noticeMessage.clear();
            emit noticeChanged();
        }
    });

    QString err;
    if (!m_db.open(&err)) {
        setError(err);
        return;
    }

    // Trigger one background budget enforcement pass now that the database is open.
    runOriginalsBudgetEnforce();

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
        if (src.kind == QLatin1String("local") && !m_opts.localFolders) {
            // Parked (F0.7): keep the source's rows and cached files, but don't scan,
            // watch or show it until experimental.local_folders is turned on again.
            m_hideLocalAssets = true;
        } else if (src.kind == QLatin1String("local")) {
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
        appendDebugLog(line);
    });
    connect(m_icloudSource.get(), &ICloudSource::processStopped, this, [this] {
        appendDebugLog(QStringLiteral("iCloud sync process stopped."));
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
                const QString key = sourceId + QLatin1Char('|') + assetId;
                const bool deliveredToWaiter = m_imageProvider
                    ? m_imageProvider->onAssetReady(sourceId, assetId, tier, localPath)
                    : false;
                if (tier == CacheTier::Thumb && !deliveredToWaiter)
                    emit assetThumbReady(key);

                if (tier == CacheTier::Display && m_waitingClipboardKey == key) {
                    m_waitingClipboardKey.clear();
                    startAsyncClipboardCopy(localPath);
                }

                if (tier == CacheTier::Original && m_waitingExportFiles.contains(key)) {
                    const QString destPath = m_waitingExportFiles.take(key);
                    startAsyncFileCopy(localPath, destPath);
                }

                if (tier == CacheTier::Video && m_viewerOpen && key == m_viewerKey) {
                    m_waitingVideoKey.clear();
                    m_waitingVideoSourceId.clear();
                    m_waitingVideoAssetId.clear();
                    m_viewerMediaUrl = QUrl::fromLocalFile(localPath).toString();
                    m_viewerMediaLoading = false;
                    m_viewerMediaReceivedBytes = 0;
                    m_viewerMediaTotalBytes = 0;
                    m_viewerMediaError.clear();
                    if (m_pendingLivePlay) {
                        m_pendingLivePlay = false;
                        m_viewerLivePlaying = true;
                    }
                    emit viewerMediaChanged();
                }

                if (tier == CacheTier::Thumb && sourceId == QLatin1String("icloud"))
                    m_activeViewportThumbIds.remove(assetId);

                if (tier != CacheTier::Thumb)
                    scheduleOriginalsBudgetEnforce();

                const qint64 thumbBytes = m_cache.thumbnailsBytes();
                const qint64 origBytes = m_cache.originalsTierBytes();
                if (thumbBytes != m_lastThumbBytes || origBytes != m_lastOriginalsBytes) {
                    m_lastThumbBytes = thumbBytes;
                    m_lastOriginalsBytes = origBytes;
                    emit cacheChanged();
                }
            });

    connect(source, &PhotoSource::assetProgress, this,
            [this](const QString &sourceId, const QString &assetId, CacheTier tier,
                   qint64 receivedBytes, qint64 totalBytes) {
                if (tier != CacheTier::Video || !m_viewerOpen)
                    return;
                const QString key = sourceId + QLatin1Char('|') + assetId;
                if (key != m_viewerKey)
                    return;
                m_viewerMediaReceivedBytes = qMax<qint64>(0, receivedBytes);
                m_viewerMediaTotalBytes = qMax<qint64>(0, totalBytes);
                emit viewerMediaChanged();
            });

    connect(source, &PhotoSource::assetFailed, this,
            [this](const QString &sourceId, const QString &assetId, CacheTier tier, const QString &reason) {
                if (m_imageProvider)
                    m_imageProvider->onAssetFailed(sourceId, assetId, tier, reason);

                const QString key = sourceId + QLatin1Char('|') + assetId;
                appendDebugLog(QStringLiteral("Download failed (%1 %2): %3")
                                   .arg(key, cacheTierName(tier),
                                        reason.isEmpty() ? QStringLiteral("unknown error") : reason));

                if (tier == CacheTier::Display && m_waitingClipboardKey == key) {
                    m_waitingClipboardKey.clear();
                    setError(reason.isEmpty() ? tr("Could not decode image for clipboard.") : reason);
                }
                if (tier == CacheTier::Original && m_waitingExportFiles.contains(key)) {
                    m_waitingExportFiles.remove(key);
                    setError(reason.isEmpty() ? tr("Download failed.") : reason);
                }
                if (tier == CacheTier::Thumb && sourceId == QLatin1String("icloud"))
                    m_activeViewportThumbIds.remove(assetId);
                if (tier == CacheTier::Video && m_viewerOpen && key == m_viewerKey) {
                    m_waitingVideoKey.clear();
                    m_waitingVideoSourceId.clear();
                    m_waitingVideoAssetId.clear();
                    const bool showErr = m_pendingLivePlay || m_viewerMediaLoading
                        || (m_viewerIndex >= 0 && m_viewerIndex < m_rowModel.totalAssets()
                            && m_rowModel.assets().at(m_viewerIndex).isVideo());
                    m_viewerMediaLoading = false;
                    m_viewerMediaReceivedBytes = 0;
                    m_viewerMediaTotalBytes = 0;
                    m_pendingLivePlay = false;
                    m_viewerLivePlaying = false;
                    if (showErr)
                        m_viewerMediaError = reason.isEmpty() ? tr("Could not load video.") : reason;
                    emit viewerMediaChanged();
                }
            });

    connect(source, &PhotoSource::syncProgress, this,
            [this, source](const QString &sourceId, int synced, int total, const QString &phase) {
                // Keep iCloud crawl progress intact when a local folder finishes scanning.
                if (source->kind() == QLatin1String("local")
                    && (m_syncPhase == QLatin1String("crawl") || m_syncPhase == QLatin1String("changes"))) {
                    return;
                }
                const QString prevPhase = m_syncPhase;
                const bool changed = (m_syncSynced != synced || m_syncTotal != total || m_syncPhase != phase);
                m_syncSynced = synced;
                m_syncTotal = total;
                m_syncPhase = phase;
                if (prevPhase != phase) {
                    if (isBusyPhase(phase)) {
                        appendDebugLog(QStringLiteral("Sync started (%1: %2)").arg(sourceId, phase));
                    } else if (phase == QLatin1String("idle") && isBusyPhase(prevPhase)) {
                        appendDebugLog(QStringLiteral("Sync completed (%1: %2/%3)")
                                           .arg(sourceId)
                                           .arg(synced)
                                           .arg(total));
                    }
                }
                if (changed)
                    emit syncChanged();
                // Flush any coalesced crawl batch as soon as sync returns to idle.
                if (phase == QLatin1String("idle") && m_reloadCoalesceTimer.isActive()) {
                    m_reloadCoalesceTimer.stop();
                    reloadCatalog();
                }
            });

    connect(source, &PhotoSource::authRequired, this, [this](const QString &state, const QString &hint) {
        const bool stateChanged = (m_authState != state);
        m_authState = state;
        m_authHint = hint;
        if (m_icloudSource && (!m_icloudSource->appleId().isEmpty() || state == QLatin1String("needs_login")))
            m_appleId = m_icloudSource->appleId();
        if (stateChanged)
            appendDebugLog(QStringLiteral("Auth state -> %1").arg(state));
        emit authChanged();
    });

    connect(source, &PhotoSource::errorOccurred, this, [this](const QString &msg) {
        appendDebugLog(QStringLiteral("Source error: %1").arg(msg));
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

    if (m_waitingVideoKey.startsWith(prefix)) {
        const bool showErr = m_viewerOpen && m_viewerKey == m_waitingVideoKey
            && (m_pendingLivePlay || m_viewerMediaLoading
                || (m_viewerIndex >= 0 && m_viewerIndex < m_rowModel.totalAssets()
                    && m_rowModel.assets().at(m_viewerIndex).isVideo()));
        m_waitingVideoKey.clear();
        m_waitingVideoSourceId.clear();
        m_waitingVideoAssetId.clear();
        m_viewerMediaLoading = false;
        m_pendingLivePlay = false;
        m_viewerLivePlaying = false;
        if (showErr)
            m_viewerMediaError = tr("Sync stopped before video finished downloading.");
        emit viewerMediaChanged();
    }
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
    const bool includeLocal = !m_hideLocalAssets;
    QVector<LightAsset> items = m_db.loadLightAssets(m_activeSourceId, favsOnly, includeLocal);
    const int newAllCount = m_db.countAssets(m_activeSourceId, false, includeLocal);
    const int newFavoritesCount = m_db.countAssets(m_activeSourceId, true, includeLocal);
    const int newSinceCount = m_db.countNewSince(m_activeSourceId, m_rowModel.newCutoffEpochMs(), includeLocal);

    const bool countsChanged = (newAllCount != m_allCount)
        || (newFavoritesCount != m_favoritesCount)
        || (newSinceCount != m_newSinceLastOpenCount);
    m_allCount = newAllCount;
    m_favoritesCount = newFavoritesCount;
    m_newSinceLastOpenCount = newSinceCount;

    const bool assetsChanged = m_rowModel.setAssets(std::move(items));
    rebuildSourcesList();
    const QString prevViewerKey = m_viewerKey;
    const bool prevViewerOpen = m_viewerOpen;
    const RemapResult remap = remapKeysAfterReload(assetsChanged);

    if (prevViewerOpen && (!m_viewerOpen || m_viewerKey != prevViewerKey))
        prepareViewerMedia();

    if (assetsChanged || countsChanged) {
        emit catalogUpdated();
        if (m_rowModel.rowCount() == 0) {
            if (!m_activeMonthLabel.isEmpty()) {
                m_activeMonthLabel.clear();
                emit activeMonthChanged();
            }
        } else if (m_activeMonthLabel.isEmpty()) {
            const int row = (m_focusedIndex >= 0) ? m_rowModel.rowForAssetIndex(m_focusedIndex) : 0;
            updateActiveMonthForRow(qMax(0, row));
        }
    }
    if (remap.focusChanged)
        emit focusChanged();
    if (remap.viewerChanged)
        emit viewerChanged();
    if (remap.selectionChanged)
        emit selectionChanged();

    const qint64 thumbBytes = m_cache.thumbnailsBytes();
    const qint64 origBytes = m_cache.originalsTierBytes();
    if (thumbBytes != m_lastThumbBytes || origBytes != m_lastOriginalsBytes) {
        m_lastThumbBytes = thumbBytes;
        m_lastOriginalsBytes = origBytes;
        emit cacheChanged();
    }
}

Backend::RemapResult Backend::remapKeysAfterReload(bool assetsChanged) {
    RemapResult res;
    const int oldFocusedIndex = m_focusedIndex;
    const QString oldFocusedKey = m_focusedKey;
    const bool oldViewerOpen = m_viewerOpen;
    const int oldViewerIndex = m_viewerIndex;
    const QString oldViewerKey = m_viewerKey;

    const int n = m_rowModel.totalAssets();
    if (n == 0) {
        m_focusedIndex = -1;
        m_focusedKey.clear();
        if (!m_selectedKeys.isEmpty()) {
            m_selectedKeys.clear();
            m_lastSelectedAnchorKey.clear();
            ++m_selectionRevision;
            res.selectionChanged = true;
        }
        if (m_viewerOpen) {
            m_viewerOpen = false;
            m_viewerIndex = -1;
            m_viewerKey.clear();
        }
        res.focusChanged = (m_focusedIndex != oldFocusedIndex || m_focusedKey != oldFocusedKey);
        res.viewerChanged = (m_viewerOpen != oldViewerOpen || m_viewerIndex != oldViewerIndex || m_viewerKey != oldViewerKey);
        return res;
    }

    // Remap focused index by key so focus never drifts when new photos arrive at the top.
    if (!m_focusedKey.isEmpty()) {
        const int idx = m_rowModel.indexForKey(m_focusedKey);
        m_focusedIndex = (idx >= 0) ? idx : qBound(0, m_focusedIndex, n - 1);
    } else {
        m_focusedIndex = (m_focusedIndex < 0) ? 0 : qBound(0, m_focusedIndex, n - 1);
    }
    m_focusedKey = m_rowModel.assets().at(m_focusedIndex).compositeKey();
    res.focusChanged = (m_focusedIndex != oldFocusedIndex || m_focusedKey != oldFocusedKey);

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
    res.viewerChanged = (m_viewerOpen != oldViewerOpen
                         || m_viewerIndex != oldViewerIndex
                         || m_viewerKey != oldViewerKey
                         || (m_viewerOpen && assetsChanged));

    // Prune any selected keys that were deleted from the current view.
    bool pruned = false;
    for (auto it = m_selectedKeys.begin(); it != m_selectedKeys.end();) {
        if (m_rowModel.indexForKey(*it) < 0) {
            it = m_selectedKeys.erase(it);
            pruned = true;
        } else {
            ++it;
        }
    }
    if (pruned || (assetsChanged && !m_selectedKeys.isEmpty())) {
        ++m_selectionRevision;
        res.selectionChanged = true;
    }
    return res;
}

void Backend::rebuildSourcesList() {
    QVariantList list;
    for (const SourceInfo &s : m_db.listSources()) {
        if (!m_opts.localFolders && s.kind == QLatin1String("local"))
            continue;
        list.push_back(QVariantMap{
            {QStringLiteral("sourceId"), s.sourceId},
            {QStringLiteral("kind"), s.kind},
            {QStringLiteral("label"), s.label},
            {QStringLiteral("itemCount"), s.itemCount},
        });
    }
    if (list == m_sourcesList)
        return;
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
    scheduleOriginalsBudgetEnforce();
    emit cacheChanged();
}

void Backend::scheduleOriginalsBudgetEnforce() {
    m_budgetTimer.start();
}

void Backend::runOriginalsBudgetEnforce() {
    if (!m_db.isOpen())
        return;
    if (m_budgetEnforceRunning) {
        m_budgetEnforcePending = true;
        return;
    }
    m_budgetEnforceRunning = true;
    m_budgetEnforcePending = false;
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    m_ioPool.start([self, locker] {
        if (!self)
            return;
        const int evicted = self->m_cache.enforceOriginalsBudget();
        const qint64 thumbBytes = self->m_cache.thumbnailsBytes();
        const qint64 origBytes = self->m_cache.originalsTierBytes();
        QMetaObject::invokeMethod(
            self.data(),
            [self, evicted, thumbBytes, origBytes, locker] {
                if (!self)
                    return;
                self->m_budgetEnforceRunning = false;
                if (thumbBytes != self->m_lastThumbBytes || origBytes != self->m_lastOriginalsBytes) {
                    self->m_lastThumbBytes = thumbBytes;
                    self->m_lastOriginalsBytes = origBytes;
                    emit self->cacheChanged();
                }
                if (evicted > 0) {
                    self->appendDebugLog(
                        QStringLiteral("Evicted %1 cached original/display files to stay within budget.")
                            .arg(evicted));
                }
                if (self->m_budgetEnforcePending) {
                    self->m_budgetEnforcePending = false;
                    self->scheduleOriginalsBudgetEnforce();
                }
            },
            Qt::QueuedConnection);
    });
}

void Backend::clearOriginalsCache() {
    if (!m_db.isOpen())
        return;
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    m_ioPool.start([self, locker] {
        if (!self)
            return;
        const int removed = self->m_cache.clearOriginalsTier();
        const qint64 thumbBytes = self->m_cache.thumbnailsBytes();
        const qint64 origBytes = self->m_cache.originalsTierBytes();
        QMetaObject::invokeMethod(
            self.data(),
            [self, removed, thumbBytes, origBytes, locker] {
                if (!self)
                    return;
                self->m_lastThumbBytes = thumbBytes;
                self->m_lastOriginalsBytes = origBytes;
                self->appendDebugLog(QStringLiteral("Cleared originals cache (%1 files removed).").arg(removed));
                emit self->cacheChanged();
                self->setNotice(tr("Cleared cached originals"));
            },
            Qt::QueuedConnection);
    });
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
    cancelActiveViewportThumbs();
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
    if (!m_opts.localFolders && sourceId.startsWith(QLatin1String("local:")))
        return;
    m_activeSourceId = sourceId;
    cancelActiveViewportThumbs();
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
    cancelActiveViewportThumbs();
    m_viewerOpen = true;
    m_viewerIndex = flatIndex;
    m_focusedIndex = flatIndex;

    const LightAsset &a = m_rowModel.assets().at(flatIndex);
    m_viewerKey = a.compositeKey();
    m_focusedKey = m_viewerKey;

    if (!a.isLocal())
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);

    prepareViewerMedia();
    emit viewerChanged();
    emit focusChanged();
}

void Backend::closeViewer() {
    if (!m_viewerOpen)
        return;
    m_viewerOpen = false;
    m_viewerKey.clear();
    clearViewerMedia(true);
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

    prepareViewerMedia();
    emit viewerChanged();
    emit focusChanged();
    const int row = m_rowModel.rowForAssetIndex(next);
    if (row >= 0)
        emit scrollToRowRequested(row);
}

QString Backend::resolveVideoFile(const LightAsset &asset) const {
    if (asset.isLocal()) {
        if (asset.isVideo())
            return QFileInfo::exists(asset.localPath) ? asset.localPath : QString();
        if (asset.isLivePhoto()) {
            if (const QString cached = m_cache.lookupPath(asset.compositeKey(), CacheTier::Video, true); !cached.isEmpty())
                return cached;
            if (!asset.localPath.isEmpty()) {
                const QFileInfo fi(asset.localPath);
                const QString stem = fi.dir().filePath(fi.completeBaseName());
                static const QStringList kCompanionExts = {
                    QStringLiteral(".mov"), QStringLiteral(".MOV"),
                    QStringLiteral(".mp4"), QStringLiteral(".MP4"),
                };
                for (const QString &ext : kCompanionExts) {
                    const QString candidate = stem + ext;
                    if (QFileInfo::exists(candidate))
                        return candidate;
                }
            }
        }
        return {};
    }

    if (const QString cached = m_cache.lookupPath(asset.compositeKey(), CacheTier::Video, true); !cached.isEmpty())
        return cached;
    if (asset.isVideo()) {
        if (!asset.originalChecksum.isEmpty()) {
            if (const QString orig = m_cache.lookupPath(asset.originalChecksum, CacheTier::Original, true); !orig.isEmpty())
                return orig;
        }
        if (const QString orig = m_cache.lookupPath(asset.compositeKey(), CacheTier::Original, true); !orig.isEmpty())
            return orig;
    }
    return {};
}

void Backend::cancelViewerVideoRequest() {
    if (m_waitingVideoKey.isEmpty())
        return;
    cancelAssetFromSource(m_waitingVideoSourceId, m_waitingVideoAssetId, CacheTier::Video);
    m_waitingVideoKey.clear();
    m_waitingVideoSourceId.clear();
    m_waitingVideoAssetId.clear();
}

void Backend::clearViewerMedia(bool cancelPending) {
    if (cancelPending)
        cancelViewerVideoRequest();
    const bool hadState = !m_viewerMediaUrl.isEmpty() || m_viewerMediaLoading
        || !m_viewerMediaError.isEmpty() || m_viewerLivePlaying || m_pendingLivePlay
        || m_viewerMediaReceivedBytes != 0 || m_viewerMediaTotalBytes != 0;
    m_viewerMediaUrl.clear();
    m_viewerMediaLoading = false;
    m_viewerMediaReceivedBytes = 0;
    m_viewerMediaTotalBytes = 0;
    m_viewerMediaError.clear();
    m_viewerLivePlaying = false;
    m_pendingLivePlay = false;
    if (hadState)
        emit viewerMediaChanged();
}

void Backend::cancelActiveViewportThumbs() {
    if (m_activeViewportThumbIds.isEmpty())
        return;
    if (m_icloudSource && m_icloudSource->isRunning()) {
        const QStringList ids(m_activeViewportThumbIds.cbegin(), m_activeViewportThumbIds.cend());
        m_icloudSource->cancelAssetRequests(ids, CacheTier::Thumb);
    }
    m_activeViewportThumbIds.clear();
}

void Backend::prepareViewerMedia() {
    clearViewerMedia(true);
    if (!m_viewerOpen || m_viewerIndex < 0 || m_viewerIndex >= m_rowModel.totalAssets())
        return;

    const LightAsset &a = m_rowModel.assets().at(m_viewerIndex);
    if (!a.isVideo() && !a.isLivePhoto())
        return;

    const QString existing = resolveVideoFile(a);
    if (!existing.isEmpty()) {
        m_viewerMediaUrl = QUrl::fromLocalFile(existing).toString();
        emit viewerMediaChanged();
        return;
    }

    if (a.isVideo()) {
        if (a.isLocal()) {
            m_viewerMediaError = tr("Video file not found.");
        } else if (m_icloudSource && m_icloudSource->isRunning()) {
            m_viewerMediaLoading = true;
            m_waitingVideoKey = a.compositeKey();
            m_waitingVideoSourceId = a.sourceId;
            m_waitingVideoAssetId = a.assetId;
            requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Video, true);
        } else {
            m_viewerMediaError = tr("Video not cached while offline.");
        }
        emit viewerMediaChanged();
        return;
    }

    // Live Photo: silently prefetch the small companion clip when online so press-and-hold
    // or Shift+Space starts immediately, without showing a spinner until requested.
    if (a.isLivePhoto() && !a.isLocal() && m_icloudSource && m_icloudSource->isRunning()
        && m_authState == QLatin1String("authenticated")) {
        m_waitingVideoKey = a.compositeKey();
        m_waitingVideoSourceId = a.sourceId;
        m_waitingVideoAssetId = a.assetId;
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Video, true);
    }
}

void Backend::retryViewerMedia() {
    if (!m_viewerOpen || m_viewerIndex < 0 || m_viewerIndex >= m_rowModel.totalAssets())
        return;
    const LightAsset &a = m_rowModel.assets().at(m_viewerIndex);
    if (a.isVideo())
        prepareViewerMedia();
    else if (a.isLivePhoto())
        startLivePhotoPlayback();
}

void Backend::startLivePhotoPlayback() {
    if (!m_viewerOpen || m_viewerIndex < 0 || m_viewerIndex >= m_rowModel.totalAssets())
        return;
    const LightAsset &a = m_rowModel.assets().at(m_viewerIndex);
    if (!a.isLivePhoto() || a.isVideo())
        return;

    if (m_viewerMediaUrl.isEmpty()) {
        const QString existing = resolveVideoFile(a);
        if (!existing.isEmpty())
            m_viewerMediaUrl = QUrl::fromLocalFile(existing).toString();
    }
    if (!m_viewerMediaUrl.isEmpty()) {
        m_viewerMediaError.clear();
        m_viewerMediaLoading = false;
        m_pendingLivePlay = false;
        if (!m_viewerLivePlaying) {
            m_viewerLivePlaying = true;
            emit viewerMediaChanged();
        }
        return;
    }

    if (a.isLocal()) {
        m_viewerMediaError = tr("Live Photo video clip not found.");
        emit viewerMediaChanged();
        return;
    }

    if (m_icloudSource && m_icloudSource->isRunning()) {
        m_pendingLivePlay = true;
        m_viewerMediaLoading = true;
        m_viewerMediaError.clear();
        if (m_waitingVideoKey != a.compositeKey()) {
            cancelViewerVideoRequest();
            m_waitingVideoKey = a.compositeKey();
            m_waitingVideoSourceId = a.sourceId;
            m_waitingVideoAssetId = a.assetId;
            requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Video, true);
        }
    } else {
        m_viewerMediaError = tr("Live Photo clip is not cached while offline.");
    }
    emit viewerMediaChanged();
}

void Backend::stopLivePhotoPlayback() {
    if (!m_viewerLivePlaying && !m_pendingLivePlay && !m_viewerMediaLoading)
        return;
    m_viewerLivePlaying = false;
    m_pendingLivePlay = false;
    if (m_viewerOpen && m_viewerIndex >= 0 && m_viewerIndex < m_rowModel.totalAssets()
        && !m_rowModel.assets().at(m_viewerIndex).isVideo()) {
        m_viewerMediaLoading = false;
    }
    emit viewerMediaChanged();
}

void Backend::toggleLivePhotoPlayback() {
    if (m_viewerLivePlaying || m_pendingLivePlay)
        stopLivePhotoPlayback();
    else
        startLivePhotoPlayback();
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
    const int row = m_rowModel.rowForAssetIndex(clamped);
    if (row >= 0)
        updateActiveMonthForRow(row);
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
    const int next = m_rowModel.moveRowPreservingColumn(m_focusedIndex, deltaRows);
    if (next < 0)
        return;
    setFocusedIndex(next);
    const int row = m_rowModel.rowForAssetIndex(next);
    if (row >= 0)
        emit scrollToRowRequested(row);
}

void Backend::moveFocusPage(int deltaPages) {
    moveFocusRow(deltaPages * 5);
}

void Backend::moveFocusHome() {
    if (m_rowModel.totalAssets() == 0)
        return;
    setFocusedIndex(0);
    updateActiveMonthForRow(0);
    emit scrollToRowRequested(0);
}

void Backend::moveFocusEnd() {
    const int total = m_rowModel.totalAssets();
    if (total == 0)
        return;
    setFocusedIndex(total - 1);
    const int lastRow = m_rowModel.rowCount() - 1;
    if (lastRow >= 0) {
        updateActiveMonthForRow(lastRow);
        emit scrollToRowRequested(lastRow);
    }
}

int Backend::jumpToYearMonth(int year, int month) {
    const auto &rows = m_rowModel.rows();
    if (rows.isEmpty())
        return -1;
    const int row = qBound(0, m_rowModel.firstRowForYearMonth(year, month), rows.size() - 1);
    for (int r = row; r < rows.size(); ++r) {
        if (!rows[r].isHeader && rows[r].count > 0) {
            setFocusedIndex(rows[r].startIndex);
            break;
        }
    }
    prioritizeViewport(row, qMin(rows.size() - 1, row + 12));
    return row;
}

void Backend::updateActiveMonthForRow(int rowIndex) {
    const QString label = m_rowModel.monthLabelForRow(rowIndex);
    if (!label.isEmpty() && label != m_activeMonthLabel) {
        m_activeMonthLabel = label;
        emit activeMonthChanged();
    }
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
    const auto &rows = m_rowModel.rows();
    if (rows.isEmpty())
        return;

    const int lo = qBound(0, firstRow, rows.size() - 1);
    const int hi = qBound(lo, lastRow, rows.size() - 1);
    updateActiveMonthForRow(lo);

    if (!m_icloudSource || !m_icloudSource->isRunning())
        return;

    QStringList missingICloudIds;
    QSet<QString> currentMissingSet;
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
            if (m_cache.lookupPath(thumbKey, CacheTier::Thumb, false).isEmpty()) {
                missingICloudIds.push_back(a.assetId);
                currentMissingSet.insert(a.assetId);
            }
        }
    }

    // Cancel thumbnails from a previous viewport that scrolled offscreen so
    // chitra-sync never spends minutes draining stale batches.
    if (!m_activeViewportThumbIds.isEmpty()) {
        QStringList staleIds;
        for (const QString &oldId : std::as_const(m_activeViewportThumbIds)) {
            if (!currentMissingSet.contains(oldId))
                staleIds.push_back(oldId);
        }
        if (!staleIds.isEmpty())
            m_icloudSource->cancelAssetRequests(staleIds, CacheTier::Thumb);
    }
    m_activeViewportThumbIds = std::move(currentMissingSet);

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
        if (path.isEmpty() && !a.isVideo() && !a.originalChecksum.isEmpty())
            path = m_cache.lookupPath(a.originalChecksum, CacheTier::Original, true);
    }

    if (path.isEmpty()) {
        m_waitingClipboardKey = a.compositeKey();
        setNotice(tr("Downloading photo for clipboard…"));
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);
        return;
    }

    startAsyncClipboardCopy(path);
}

void Backend::startAsyncClipboardCopy(const QString &localPath) {
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    m_ioPool.start([self, localPath, locker] {
        const QImage img = CacheManager::decodeImage(localPath);
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, img, locker] {
                if (!self)
                    return;
                if (img.isNull()) {
                    self->setError(tr("Could not decode image for clipboard."));
                    return;
                }
                if (QGuiApplication::clipboard()) {
                    QGuiApplication::clipboard()->setImage(img);
                    self->setNotice(tr("Copied photo to clipboard"));
                }
            },
            Qt::QueuedConnection);
    });
}

void Backend::startAsyncFileCopy(const QString &srcPath, const QString &destPath) {
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    m_ioPool.start([self, srcPath, destPath, locker] {
        QString err;
        copyBytesAtomically(srcPath, destPath, &err);
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, destPath, err, locker] {
                if (!self)
                    return;
                if (!err.isEmpty())
                    self->setError(err);
                else
                    self->setNotice(tr("Exported %1").arg(QFileInfo(destPath).fileName()));
            },
            Qt::QueuedConnection);
    });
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
        const QString suggestedName = sanitizeExportFilename(targets.first().filename, targets.first().assetId);
        m_filePicker->saveFile(tr("Export Original"), suggestedName);
    } else {
        m_pickerPurpose = PickerPurpose::ExportBatchDirectory;
        m_filePicker->pickDirectory(tr("Choose Export Folder"));
    }
}

void Backend::performSingleExport(const LightAsset &asset, const QString &destPath) {
    const QString srcPath = resolveExportableFile(asset);
    if (srcPath.isEmpty()) {
        m_waitingExportFiles.insert(asset.compositeKey(), destPath);
        setNotice(tr("Downloading original for export…"));
        requestAssetFromSource(asset.sourceId, asset.assetId, CacheTier::Original, true);
        return;
    }

    startAsyncFileCopy(srcPath, destPath);
}

void Backend::performBatchExport(const QVector<LightAsset> &assets, const QString &destDir) {
    const QDir targetDir(destDir);
    const QString expectedDir = QDir::cleanPath(targetDir.absolutePath());
    QSet<QString> claimedPaths;
    QVector<QPair<QString, QString>> readyCopies;
    QVector<LightAsset> toDownload;

    for (const LightAsset &asset : assets) {
        const QString baseName = sanitizeExportFilename(asset.filename, asset.assetId);
        const QFileInfo fi(baseName);
        const QString stem = fi.completeBaseName().isEmpty() ? QStringLiteral("photo") : fi.completeBaseName();
        const QString suffix = fi.suffix();

        // Guarantee unique destination path across both existing disk files AND queued batch items.
        QString destPath = targetDir.filePath(baseName);
        int counter = 1;
        while (QFileInfo::exists(destPath) || claimedPaths.contains(destPath)) {
            const QString candidate = suffix.isEmpty()
                ? QStringLiteral("%1_%2").arg(stem).arg(counter)
                : QStringLiteral("%1_%2.%3").arg(stem).arg(counter).arg(suffix);
            destPath = targetDir.filePath(candidate);
            ++counter;
        }
        if (QDir::cleanPath(QFileInfo(destPath).absolutePath()) != expectedDir) {
            setError(tr("Selected location is not a local file path."));
            continue;
        }
        claimedPaths.insert(destPath);

        const QString srcPath = resolveExportableFile(asset);
        if (srcPath.isEmpty()) {
            m_waitingExportFiles.insert(asset.compositeKey(), destPath);
            toDownload.push_back(asset);
        } else {
            readyCopies.push_back({srcPath, destPath});
        }
    }

    const int queued = toDownload.size();
    if (!readyCopies.isEmpty()) {
        auto locker = std::make_shared<QEventLoopLocker>();
        QPointer<Backend> self(this);
        m_ioPool.start([self, readyCopies, queued, locker] {
            int exportedNow = 0;
            QString firstErr;
            for (const auto &pair : readyCopies) {
                QString err;
                copyBytesAtomically(pair.first, pair.second, &err);
                if (!err.isEmpty()) {
                    if (firstErr.isEmpty())
                        firstErr = err;
                } else {
                    ++exportedNow;
                }
            }
            if (!self)
                return;
            QMetaObject::invokeMethod(
                self.data(),
                [self, exportedNow, queued, firstErr, locker] {
                    if (!self)
                        return;
                    if (!firstErr.isEmpty())
                        self->setError(firstErr);
                    else if (queued == 0 && exportedNow > 0)
                        self->setNotice(tr("Exported %Ln photos", "", exportedNow));
                },
                Qt::QueuedConnection);
        });
    }

    if (queued > 0) {
        setNotice(tr("Downloading %Ln originals for export…", "", queued));
        for (const LightAsset &asset : toDownload)
            requestAssetFromSource(asset.sourceId, asset.assetId, CacheTier::Original, true);
    }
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
    if (!m_opts.localFolders)
        return;
    m_pickerPurpose = PickerPurpose::AddLocalFolder;
    m_filePicker->pickDirectory(tr("Choose Local Photo Folder"));
}

QString Backend::addLocalFolderPath(const QString &folderPath) {
    if (!m_opts.localFolders) {
        appendDebugLog(QStringLiteral("Ignored local folder: experimental.local_folders is off."));
        return {};
    }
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
    // Hidden local sources are never deleted (F0.7); only the flag-on sidebar removes one.
    if (!m_opts.localFolders)
        return;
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
    appendDebugLog(QStringLiteral("Manual library refresh requested."));
    if (m_icloudSource && (m_activeSourceId.isEmpty() || m_activeSourceId == QLatin1String("icloud"))) {
        if (m_icloudSource->isRunning() || m_opts.autoStartICloud)
            m_icloudSource->refresh();
    }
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
    appendDebugLog(QStringLiteral("Signing in to iCloud."));
    emit authChanged();
    if (m_icloudSource)
        m_icloudSource->signIn(m_appleId, password);
}

void Backend::submit2FA(const QString &code) {
    clearNotice();
    appendDebugLog(QStringLiteral("Submitting 2FA code."));
    if (m_icloudSource)
        m_icloudSource->submit2FA(code);
}

void Backend::retryAuth() {
    clearNotice();
    appendDebugLog(QStringLiteral("Retrying iCloud session resume."));
    if (m_icloudSource)
        m_icloudSource->resumeAuth(m_appleId);
}

void Backend::signOut() {
    clearNotice();
    appendDebugLog(QStringLiteral("Signing out of iCloud."));
    m_appleId.clear();
    m_authHint.clear();
    if (m_icloudSource) {
        m_icloudSource->signOut();
    } else {
        m_authState = QStringLiteral("needs_login");
        emit authChanged();
    }
}

void Backend::clearNotice() {
    m_noticeTimer.stop();
    if (!m_errorMessage.isEmpty() || !m_noticeMessage.isEmpty()) {
        m_errorMessage.clear();
        m_noticeMessage.clear();
        emit noticeChanged();
    }
}

void Backend::reformatDates() {
    m_rowModel.reformatLabels();
    if (m_rowModel.rowCount() > 0) {
        const int row = (m_focusedIndex >= 0) ? m_rowModel.rowForAssetIndex(m_focusedIndex) : 0;
        updateActiveMonthForRow(qMax(0, row));
    }
}

void Backend::appendDebugLog(const QString &line) {
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty())
        return;
    const QString formatted = trimmed.startsWith(QLatin1Char('['))
        ? trimmed
        : QStringLiteral("[%1] %2")
              .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")), trimmed);
    if (m_debugLogs.size() >= 200)
        m_debugLogs.removeFirst();
    m_debugLogs.append(formatted);
    emit debugLogChanged();
}

void Backend::setNotice(const QString &msg) {
    m_errorMessage.clear();
    m_noticeMessage = msg;
    if (!m_noticeMessage.isEmpty())
        m_noticeTimer.start();
    else
        m_noticeTimer.stop();
    emit noticeChanged();
}

void Backend::setError(const QString &msg) {
    m_noticeTimer.stop();
    m_errorMessage = msg;
    emit noticeChanged();
}

} // namespace chitra
