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
#include <QStandardPaths>
#include <QUrl>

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
    QString err;
    if (!m_db.open(&err)) {
        setError(err);
        return;
    }

    // Ensure the built-in iCloud source row exists in the catalog.
    SourceInfo icloudInfo;
    icloudInfo.sourceId = QStringLiteral("icloud");
    icloudInfo.kind = QStringLiteral("icloud");
    icloudInfo.label = QStringLiteral("iCloud Photos");
    m_db.upsertSource(icloudInfo);

    // Capture last-opened cutoff BEFORE updating it, so the "new since last open" marker works.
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

    // Wire file picker responses.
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

    // Create iCloud sidecar source.
    m_icloudSource = std::make_unique<ICloudSource>(&m_db, &m_cache, m_opts.sessionDir, m_opts.syncExecutable);
    attachSource(m_icloudSource.get());
    connect(m_icloudSource.get(), &ICloudSource::debugLogLine, this, [this](const QString &line) {
        if (m_debugLogs.size() >= 200)
            m_debugLogs.removeFirst();
        m_debugLogs.append(line);
        emit debugLogChanged();
    });

    reloadCatalog();

    if (autoStartICloud && !m_opts.syncExecutable.isEmpty())
        m_icloudSource->start();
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
        [this](const QString &sourceId, const QString &assetId) {
            QMetaObject::invokeMethod(
                this,
                [this, sourceId, assetId] {
                    cancelAssetFromSource(sourceId, assetId);
                },
                Qt::QueuedConnection);
        });
    m_imageProvider = provider;
    return provider;
}

void Backend::attachSource(PhotoSource *source) {
    connect(source, &PhotoSource::catalogChanged, this, [this] {
        reloadCatalog();
    });
    connect(source, &PhotoSource::assetReady, this,
            [this](const QString &sourceId, const QString &assetId, CacheTier tier, const QString &localPath) {
                if (m_imageProvider)
                    m_imageProvider->onAssetReady(sourceId, assetId, tier, localPath);
                if (tier == CacheTier::Thumb)
                    m_rowModel.notifyAssetUpdated(sourceId, assetId);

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
    connect(source, &PhotoSource::syncProgress, this,
            [this](const QString &, int synced, int total, const QString &phase) {
                m_syncSynced = synced;
                m_syncTotal = total;
                m_syncPhase = phase;
                emit syncChanged();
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

void Backend::cancelAssetFromSource(const QString &sourceId, const QString &assetId) {
    if (PhotoSource *src = sourceForId(sourceId))
        src->cancelAssetRequests({assetId});
}

void Backend::reloadCatalog() {
    const bool favsOnly = (m_activeView == QLatin1String("favorites"));
    QVector<LightAsset> items = m_db.loadLightAssets(m_activeSourceId, favsOnly);
    m_allCount = m_db.countAssets(m_activeSourceId, false);
    m_favoritesCount = m_db.countAssets(m_activeSourceId, true);
    m_newSinceLastOpenCount = m_db.countNewSince(m_activeSourceId, m_rowModel.newCutoffEpochMs());

    m_rowModel.setAssets(std::move(items));
    rebuildSourcesList();

    if (m_rowModel.totalAssets() == 0) {
        m_focusedIndex = -1;
        if (m_viewerOpen)
            closeViewer();
    } else {
        m_focusedIndex = qBound(0, m_focusedIndex, m_rowModel.totalAssets() - 1);
        if (m_viewerOpen)
            m_viewerIndex = qBound(0, m_viewerIndex, m_rowModel.totalAssets() - 1);
    }

    emit catalogUpdated();
    emit focusChanged();
    emit viewerChanged();
    emit cacheChanged();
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
    reloadCatalog();
    emit viewChanged();
}

void Backend::setSourceFilter(const QString &sourceId) {
    if (m_activeSourceId == sourceId)
        return;
    m_activeSourceId = sourceId;
    clearSelection();
    closeViewer();
    reloadCatalog();
    emit viewChanged();
}

void Backend::openViewer(int flatIndex) {
    if (flatIndex < 0 || flatIndex >= m_rowModel.totalAssets())
        return;
    m_viewerOpen = true;
    m_viewerIndex = flatIndex;
    m_focusedIndex = flatIndex;

    // Pre-request high-res edited display derivative immediately.
    const LightAsset &a = m_rowModel.assets().at(flatIndex);
    if (!a.isLocal())
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);

    emit viewerChanged();
    emit focusChanged();
}

void Backend::closeViewer() {
    if (!m_viewerOpen)
        return;
    m_viewerOpen = false;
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
    if (m_focusedIndex == clamped)
        return;
    m_focusedIndex = clamped;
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
    if (m_selectedIndices.contains(flatIndex))
        m_selectedIndices.remove(flatIndex);
    else
        m_selectedIndices.insert(flatIndex);
    m_lastSelectedAnchor = flatIndex;
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::selectRangeTo(int flatIndex) {
    if (flatIndex < 0 || flatIndex >= m_rowModel.totalAssets())
        return;
    const int anchor = (m_lastSelectedAnchor >= 0) ? m_lastSelectedAnchor : m_focusedIndex;
    const int lo = qMin(qMax(0, anchor), flatIndex);
    const int hi = qMax(qMax(0, anchor), flatIndex);
    for (int i = lo; i <= hi; ++i)
        m_selectedIndices.insert(i);
    m_lastSelectedAnchor = flatIndex;
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::clearSelection() {
    if (m_selectedIndices.isEmpty())
        return;
    m_selectedIndices.clear();
    m_lastSelectedAnchor = -1;
    ++m_selectionRevision;
    emit selectionChanged();
}

bool Backend::isSelected(int flatIndex) const {
    return m_selectedIndices.contains(flatIndex);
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
        if (path.isEmpty())
            path = m_cache.lookupPath(a.compositeKey(), CacheTier::Original, true);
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

QString Backend::resolveExportableFile(const LightAsset &asset) {
    if (asset.isLocal())
        return asset.localPath;
    if (!asset.originalChecksum.isEmpty()) {
        if (const QString p = m_cache.lookupPath(asset.originalChecksum, CacheTier::Original, true); !p.isEmpty())
            return p;
    }
    return m_cache.lookupPath(asset.compositeKey(), CacheTier::Original, true);
}

void Backend::exportCurrentOrSelected() {
    QVector<LightAsset> targets;
    if (!m_selectedIndices.isEmpty()) {
        QList<int> sorted = m_selectedIndices.values();
        std::sort(sorted.begin(), sorted.end());
        for (int idx : sorted) {
            if (idx >= 0 && idx < m_rowModel.totalAssets())
                targets.push_back(m_rowModel.assets().at(idx));
        }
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

    for (const LightAsset &asset : assets) {
        const QString name = asset.filename.isEmpty() ? (asset.assetId + QStringLiteral(".jpg")) : asset.filename;
        QString destPath = QDir(destDir).filePath(name);
        if (QFileInfo::exists(destPath)) {
            const QFileInfo fi(name);
            destPath = QDir(destDir).filePath(
                QStringLiteral("%1_%2.%3").arg(fi.completeBaseName(), asset.assetId.left(6), fi.suffix()));
        }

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

QVariantList Backend::dragUrlsForIndex(int flatIndex) {
    QVariantList urls;
    QList<int> indices;
    if (!m_selectedIndices.isEmpty() && m_selectedIndices.contains(flatIndex)) {
        indices = m_selectedIndices.values();
        std::sort(indices.begin(), indices.end());
    } else if (flatIndex >= 0 && flatIndex < m_rowModel.totalAssets()) {
        indices << flatIndex;
    }

    for (int idx : indices) {
        const LightAsset &a = m_rowModel.assets().at(idx);
        QString path = resolveExportableFile(a);
        if (path.isEmpty() && !a.isLocal()) {
            // Fall back to edited display JPEG if already cached, and kick off original download.
            path = m_cache.lookupPath(a.compositeKey(), CacheTier::Display, true);
            if (path.isEmpty())
                path = m_cache.lookupPath(a.thumbChecksum.isEmpty() ? a.compositeKey() : a.thumbChecksum,
                                          CacheTier::Thumb, false);
            requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Original, true);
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
    if (auto *local = m_localSources.take(sourceId))
        local->deleteLater();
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
    // Event-driven refresh on focus (debounced to 20s so Alt-Tab never spams Apple).
    if (m_lastFocusRefresh.isValid() && m_lastFocusRefresh.elapsed() < 20000)
        return;
    m_lastFocusRefresh.start();
    if (m_icloudSource && m_authState == QLatin1String("authenticated"))
        m_icloudSource->refresh();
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
