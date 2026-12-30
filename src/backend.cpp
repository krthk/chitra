#include "backend.h"

#include <QClipboard>
#include <QCursor>
#include <QDrag>
#include <QMimeData>
#include <QPixmap>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMetaObject>
#include <QPair>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopedValueRollback>
#include <QStandardPaths>
#include <QSysInfo>
#include <QUrl>
#include <QtConcurrent/QtConcurrentRun>

#include <algorithm>
#include <cmath>
#include <limits>

#include "albumpicker.h"
#include "albumremoval.h"
#include "albumproposal.h"
#include "autoindex.h"
#include "buildinfo.h"
#include "cachepass.h"
#include "cli.h"
#include "climcp.h"
#include "datequery.h"
#include "demo.h"
#include "dragout.h"
#include "exportcontroller.h"
#include "filepicker.h"
#include "gridlayout.h"
#include "idleinhibitor.h"
#include "indexafterclose.h"
#include "indexjob.h"
#include "indexreader.h"
#include "indexworker.h"
#include "infopanel.h"
#include "mapcontroller.h"
#include "maptileprovider.h"
#include "memorytuning.h"
#include "peoplecontroller.h"
#include "portalrequest.h"
#include "previewpreparation.h"
#include "recorder.h"
#include "searchcontroller.h"
#include "townnames.h"
#include "searchsuggestions.h"
#include "syncbridge.h"
#include "thumbimageprovider.h"
#include "thumbnailcap.h"
#include "handout.h"
#include "portalfilepicker.h"
#include "regiondecoder.h"
#include "settingsstore.h"
#include "singleinstance.h"
#include "uploadcontroller.h"

namespace chitra {

namespace {

// Views whose sidebar counts cover the whole library rather than the active source.
bool isLibraryWideView(const QString &view) {
    return mediaKindForView(view) != 0 || view == QLatin1String("recent") || view == QLatin1String("edited")
        || view == QLatin1String("deletions") || view == QLatin1String("deleted");
}

QString redactLogLine(QString line) {
    const QString home = QDir::homePath();
    if (!home.isEmpty() && home != QLatin1String("/")) {
        line.replace(home + QLatin1Char('/'), QStringLiteral("~/"));
        line.replace(home, QStringLiteral("~"));
    }
    static const QRegularExpression emailRe(QStringLiteral(R"(([A-Za-z0-9._%+-])[A-Za-z0-9._%+-]*(@[A-Za-z0-9.-]+\.[A-Za-z]{2,}))"));
    line.replace(emailRe, QStringLiteral("\\1***\\2"));
    return line;
}

bool isBusyPhase(const QString &phase) {
    return phase == QLatin1String("crawl")
        || phase == QLatin1String("changes")
        || phase == QLatin1String("albums")
        || phase == QLatin1String("scanning");
}

QString normalizeAlbumSortOrder(const QString &raw) {
    if (raw == QLatin1String("count")
        || raw == QLatin1String("name_asc")
        || raw == QLatin1String("name_desc")
        || raw == QLatin1String("custom")) {
        return raw;
    }
    return QStringLiteral("recent");
}

// The switcher's choice as QML and settings.ini name it.
QString libraryKey(Library library) {
    switch (library) {
    case Library::Both:     break;
    case Library::Personal: return QStringLiteral("personal");
    case Library::Shared:   return QStringLiteral("shared");
    }
    return QStringLiteral("both");
}

Library libraryFromKey(const QString &key) {
    return key == QLatin1String("personal") ? Library::Personal
        : key == QLatin1String("shared")    ? Library::Shared
                                            : Library::Both;
}

// The files an export may wait for.
bool isExportTier(CacheTier tier) {
    return tier == CacheTier::Original || tier == CacheTier::Edited || tier == CacheTier::Display;
}

QStringList assetIds(const QVector<AssetLocator> &assets) {
    QStringList ids;
    for (const AssetLocator &asset : assets)
        ids << asset.key.section(QLatin1Char('|'), 1);
    return ids;
}

} // namespace

Backend::Backend(QObject *parent)
    : Backend(defaultOptions(), nullptr, parent) {}

Backend::Backend(const Options &opts, FilePicker *filePicker, QObject *parent)
    : QObject(parent),
      m_opts(opts),
      m_db(QDir(opts.dataDir).filePath(QStringLiteral("catalog.db"))),
      m_cache(&m_db, opts.cacheDir),
      m_filePicker(filePicker ? filePicker : new PortalFilePicker(this)),
      m_thumbBudgetBytes(ThumbImageProvider::kDefaultThumbBudgetBytes) {
    m_recentSinceMs = recentlyAddedSinceMs(m_opts.today ? m_opts.today() : QDate::currentDate());
    QAccessible::installActivationObserver(this);
    initialize(opts.autoStartICloud);
}

Backend::~Backend() {
    QAccessible::removeActivationObserver(this);
    m_stopping.store(true);
    // Asked while this still knows about iCloud, and started once nothing here is in its way.
    // A run that is stopping was stopped by the user, or because the library goes.
    const bool stopped = m_indexJob && m_indexJob->isStopping() && !m_autoIndex->isInterrupting();
    const bool indexLeft = !stopped && m_opts.startIndexAfterClose && m_icloudSource && m_opts.autoIndex && !m_opts.demo
        && m_config.value(QStringLiteral("icloud.work_after_close")).toBool()
        && m_autoIndex->leavesWork(m_config.value(QStringLiteral("search.index")).toString());
    if (m_albumProposal) // none when the catalog couldn't be opened
        m_albumProposal->close(); // whoever waits for the user's answer gets one
    m_reloadCoalesceTimer.stop();
    m_loader.reset(); // stops and joins the catalog reader before anything it reports to goes
    m_mapController.reset();
    m_autoIndex.reset(); // before the run it could go on with
    m_indexJob.reset(); // stops it; what is done is kept
    m_people.reset();
    m_search.reset(); // stops its worker and joins its catalog read
    m_townNames.reset(); // stops a pass and joins it
    m_info.reset(); // joins its worker before m_db and m_cache go
    m_previews.reset(); // joins preview reads/decodes before storage or the sidecar goes
    m_budgetTimer.stop();
    m_noticeTimer.stop();
    if (m_icloudSource) {
        // Stopping resets its capabilities; nothing here should react to that any more.
        disconnect(m_icloudSource.get(), nullptr, this, nullptr);
        disconnect(m_icloudSource.get(), nullptr, m_uploads.get(), nullptr);
        m_icloudSource->stop();
        m_icloudSource.reset();
    }
    m_ioPool.waitForDone();
    m_viewportPool.waitForDone();
    m_exportPool.waitForDone();
    m_settings.reset(); // saves what is still unsaved
    if (indexLeft && indexafterclose::allowed(m_opts)) // read again: the last change may be the one that forbids it
        m_opts.startIndexAfterClose();
}

void Backend::initialize(bool autoStartICloud) {
    m_ioPool.setMaxThreadCount(2);
    if (m_opts.onIoPool)
        m_opts.onIoPool(&m_ioPool);
    m_cache.setUseWriteScheduler([this] { m_ioPool.start([this] { m_cache.writeUses(); }); }); // ~Backend waits for it
    // Viewport lookups never queue behind exports or cache eviction on m_ioPool; the thread
    // starts on first use and exits when idle.
    m_viewportPool.setMaxThreadCount(1);
    m_viewportPool.setExpiryTimeout(1000);
    exporting::allowLargePhotos();
    // Bounded conversion workers so batch HEIC/TIFF/PDF exports keep RSS flat and never starve grid work.
    m_exportPool.setMaxThreadCount(qBound(1, QThread::idealThreadCount() / 2, 2));
    m_exportPool.setExpiryTimeout(2000);

    // Files staged for earlier drags (#2) and combined PDFs are no longer being read by anyone;
    // copies for Open with (#17) may be.
    m_ioPool.start([root = dragStagingRoot(), handouts = m_opts.handoutDir,
                    pdfStaging = exportStagingRoot()] {
        dragout::pruneStaging(pdfStaging, 0); // first, so it is over long before an export can start
        dragout::pruneStaging(root, 0);
        if (!handouts.isEmpty())
            handout::prune(handouts);
    });

    // The user's settings come from config.toml, after moving any an older Chitra kept in
    // settings.ini; settings.ini keeps the app's own state.
    const QString iniPath = QDir(m_opts.dataDir).filePath(QStringLiteral("settings.ini"));
    m_config = m_opts.configPath.isEmpty() ? config::resolve(QString())
                                           : config::load(m_opts.configPath, iniPath);
    m_icloudWrites = m_config.value(QStringLiteral("icloud.writes")).toBool();
    m_autoIndex = std::make_unique<AutoIndex>(AutoIndex::Host{
        IndexQuestion::Paths{m_opts.dataDir, m_opts.cacheDir, m_opts.demo}, [this] { return indexJob(); },
        // Not while signing in again: that may fail, and it hears when it doesn't.
        [this] { return m_authState == QLatin1String("authenticated") && downloadCanArrive(CacheTier::Display); },
        [this] { return m_authState != QLatin1String("clearing_library"); },
        [this] { // until the cache was measured, the least there can be
            return m_cacheLimit.limitBytes > 0 ? m_cacheLimit : cachelimit::least(m_cacheLimitFixedBytes);
        }, m_opts.powerSupplies, m_opts.indexDownloadsAgainMs, m_opts.indexPowerSeenMs,
        m_opts.startIndexAfterClose ? [dir = m_opts.dataDir] { indexafterclose::stop(dir); } : std::function<void()>()});
    connect(m_autoIndex.get(), &AutoIndex::logged, this, &Backend::appendDebugLog);
    QQmlEngine::setObjectOwnership(m_autoIndex.get(), QQmlEngine::CppOwnership);
    // Open straight in the chosen view: set before the first catalog load, so there is no
    // switch to show and no second load.
    setGridGranularity(m_config.value(QStringLiteral("grid.default_view")).toString());
    m_cacheLimitFixedBytes = cachelimit::fixedBytes(m_config.value(QStringLiteral("cache.limit_gb")));
    m_cacheLimitUnknown = m_config.readFailed;
    for (const QString &line : std::as_const(m_config.log))
        appendDebugLog(line);
    if (!m_opts.configPath.isEmpty()) {
        m_configWriter = std::make_unique<config::Writer>(m_opts.configPath, iniPath);
        // Edits on disk apply live where they can. Editors save by writing a new file and
        // renaming it over the old one, which only the directory watch sees.
        QDir().mkpath(QFileInfo(m_opts.configPath).absolutePath());
        m_configDebounce.setSingleShot(true);
        m_configDebounce.setInterval(150);
        // A change seen on disk makes any read still running out of date at once, not only
        // when the debounce fires.
        const auto changed = [this] {
            ++m_configGeneration;
            m_configDebounce.start();
        };
        connect(&m_configWatcher, &QFileSystemWatcher::directoryChanged, this, changed);
        connect(&m_configWatcher, &QFileSystemWatcher::fileChanged, this, changed);
        connect(&m_configDebounce, &QTimer::timeout, this, &Backend::reloadConfig);
        watchConfig();
    }
    m_settings = std::make_unique<SettingsStore>(iniPath, &m_ioPool);
    const QString savedStyle = m_settings->value(QStringLiteral("ui/timeline_style"), QStringLiteral("fisheye")).toString();
    m_timelineStyle = (savedStyle == QLatin1String("heatmap")) ? QStringLiteral("heatmap") : QStringLiteral("fisheye");
    m_heatmapPinned = m_settings->value(QStringLiteral("ui/heatmap_pinned"), true).toBool();
    m_mediaTypesOpen = m_settings->value(QStringLiteral("ui/media_types_open"), false).toBool();
    m_utilitiesOpen = m_settings->value(QStringLiteral("ui/utilities_open"), false).toBool();
    m_daysTileZoom = grid::clampZoom(m_settings->value(QStringLiteral("ui/days_tile_zoom"), 1.0).toDouble());
    m_allTileZoom = grid::clampZoom(m_settings->value(QStringLiteral("ui/all_tile_zoom"), 1.0).toDouble());
    const int savedSidebarWidth = m_settings->value(QStringLiteral("ui/sidebar_width"), 0).toInt();
    m_sidebarWidth = savedSidebarWidth > 0 ? qBound(180, savedSidebarWidth, 400) : 0;
    m_syncPaused = m_settings->value(QStringLiteral("icloud/sync_paused"), false).toBool();
    m_library = libraryFromKey(m_settings->value(QStringLiteral("ui/library")).toString());
    m_albumSortOrder = normalizeAlbumSortOrder(
        m_settings->value(QStringLiteral("albums/sort_order"), QStringLiteral("recent")).toString());
    // Internal state: what the last thumbnail pass kept, for Diagnostics across restarts.
    m_thumbKeptSinceDay = m_settings->value(QStringLiteral("cache/thumbnails_kept_since_day"), 0).toInt();

    connect(this, &Backend::selectionChanged, this, &Backend::favoriteChanged);
    connect(this, &Backend::selectionChanged, this, &Backend::deleteChanged);
    connect(this, &Backend::selectionChanged, this, [this] {
        if (selectedCount() == 0)
            m_focusPicked = false;
    });
    connect(this, &Backend::focusChanged, this, &Backend::favoriteChanged);
    connect(this, &Backend::viewerChanged, this, &Backend::favoriteChanged);
    connect(this, &Backend::capabilitiesChanged, this, &Backend::favoriteChanged);
    connect(this, &Backend::catalogUpdated, this, &Backend::favoriteChanged);
    connect(this, &Backend::focusChanged, this, &Backend::deleteChanged);
    connect(this, &Backend::viewerChanged, this, &Backend::deleteChanged);
    connect(this, &Backend::capabilitiesChanged, this, &Backend::deleteChanged);
    connect(this, &Backend::catalogUpdated, this, &Backend::deleteChanged);
    connect(this, &Backend::viewChanged, this, &Backend::deleteChanged);
    connect(this, &Backend::gridGranularityChanged, this, &Backend::favoriteChanged);
    connect(this, &Backend::gridGranularityChanged, this, &Backend::deleteChanged);

    // Coalesce high-frequency crawl batch notifications (~1.2s) so the grid appends smoothly
    // without hammering SQLite or flickering delegates. Each one reads only the new rows.
    m_reloadCoalesceTimer.setSingleShot(true);
    m_reloadCoalesceTimer.setInterval(1200);
    connect(&m_reloadCoalesceTimer, &QTimer::timeout, this, [this] { reloadCatalog(ReloadKind::Delta); });

    // Coalesce cache-limit passes onto a 3-second single-shot timer; they run off the GUI thread.
    m_budgetTimer.setSingleShot(true);
    m_budgetTimer.setInterval(3000);
    connect(&m_budgetTimer, &QTimer::timeout, this, &Backend::runCacheLimitEnforce);

    // Transient notices go by themselves (errors persist until dismissed).
    m_noticeTimer.setSingleShot(true);
    connect(&m_noticeTimer, &QTimer::timeout, this, [this] {
        if (!m_noticeMessage.isEmpty()) {
            m_noticeMessage.clear();
            emit noticeChanged();
        }
    });
    // The neighbours are read ahead only once the viewer settles: longer than a held arrow
    // key repeats, so a run through many photos never asks for the ones it passes (F1.2).
    m_viewerPrefetchTimer.setSingleShot(true);
    m_viewerPrefetchTimer.setInterval(100);
    connect(&m_viewerPrefetchTimer, &QTimer::timeout, this, &Backend::readViewerNeighboursAhead);
    reportConfigWarnings(m_config.warnings);

    QString err;
    if (!m_db.open(&err)) {
        // An older Chitra has the library open, so it wasn't upgraded (#729): said as a window open on
        // it is, with Retry, which starts this one again.
        if (m_db.migrationOutcome().status == MigrationOutcome::Status::Busy) {
            m_authState = QStringLiteral("already_open");
            emit authChanged();
        } else {
            setError(err);
        }
        return;
    }

    // Grid index reads run on their own connection and thread (F0.8).
    m_loader = std::make_unique<CatalogLoader>(m_db.dbPath());
    m_loader->setHandler([this](CatalogLoader::Message &&msg) { onLoaderMessage(std::move(msg)); });
    m_loader->setAfterFirstPart(m_opts.afterLoaderFirstPart);

    m_mapController = std::make_unique<MapController>(m_db.dbPath(), &m_ioPool);
    connect(m_mapController.get(), &MapController::openViewerRequested,
            this, &Backend::openViewerForKeys);
    connect(m_mapController.get(), &MapController::mapThumbnailsNeeded,
            this, &Backend::requestMapThumbnails);

    m_info = std::make_unique<InfoPanel>(m_opts.dataDir, m_opts.cacheDir, m_settings.get());
    m_info->setLibrary(m_library);
    m_info->setAlbumCounter([this](const QString &sourceId, const QString &albumId) {
        const auto album = std::find_if(m_albums.cbegin(), m_albums.cend(),
                                        [&](const AlbumInfo &a) { return a.albumId == albumId && a.sourceId == sourceId; });
        return album == m_albums.cend() ? -1 : album->itemCount;
    });
    // The viewer header shows the place, so the subject follows a step at once (no frame with
    // stale text); selections can be large, so their summary is coalesced.
    connect(this, &Backend::viewerChanged, this, &Backend::updateInfoSubject);
    connect(this, &Backend::focusChanged, this, &Backend::updateInfoSubject);
    connect(this, &Backend::viewChanged, this, &Backend::updateInfoSubject);
    connect(m_info.get(), &InfoPanel::openChanged, this, &Backend::updateInfoSubject);
    connect(this, &Backend::selectionChanged, this, &Backend::scheduleInfoUpdate);
    // A selection's summary stays through a sync's batches: it is read again when people or albums change.
    connect(this, &Backend::catalogUpdated, this, [this] { forgetInfo(false); });
    connect(this, &Backend::assetThumbReady, m_info.get(), &InfoPanel::thumbnailArrived);
    connect(this, &Backend::assetThumbReady, &m_thumbWatchers, &ThumbWatchers::arrived);

    // One cache-limit pass now that the database is open.
    runCacheLimitEnforce();

    // The towns of photos the search field reads as places, named on a thread of their own.
    m_townNames = std::make_unique<TownNames>(m_db.dbPath());
    connect(m_townNames.get(), &TownNames::logged, this, &Backend::appendDebugLog);
    connect(m_townNames.get(), &TownNames::changed, this, [this] {
        if (m_search)
            m_search->catalogChanged(); // the towns it can read
        forgetInfo();
    });
    if (m_opts.nameTowns)
        m_townNames->consider();

    SourceInfo icloudInfo;
    icloudInfo.sourceId = QStringLiteral("icloud");
    icloudInfo.kind = QStringLiteral("icloud");
    icloudInfo.label = QStringLiteral("iCloud Photos");
    m_db.upsertSource(icloudInfo);

    qint64 cutoffMs = 0;
    // Before the first frame: only kinds and settings, the counts come with the first read.
    const QVector<SourceInfo> existingSources = m_db.listSources(false);
    for (const SourceInfo &src : existingSources) {
        if (src.lastOpenedEpochMs > cutoffMs)
            cutoffMs = src.lastOpenedEpochMs;
    }
    m_rowModel.setNewCutoffEpochMs(cutoffMs);
    // First launch: the library being synced for the first time isn't news. From then on
    // markNewestSeen() moves the cutoff.
    if (cutoffMs <= 0)
        m_db.setNewPhotosCutoff(QStringLiteral("icloud"), QDateTime::currentMSecsSinceEpoch());

    connect(m_filePicker, &FilePicker::directoryPicked, this, [this](const QString &path) {
        const PickerPurpose purpose = m_pickerPurpose;
        m_pickerPurpose = PickerPurpose::None;
        if (purpose == PickerPurpose::ExportBatchDirectory) {
            exporting::Options original;
            original.format = exporting::Format::Original;
            performBatchExport(std::exchange(m_pendingExportAssets, {}), path, original);
        } else if (purpose == PickerPurpose::ExportDialogDirectory) {
            const auto assets = std::exchange(m_pendingDialogExportAssets, {});
            const auto opts = m_pendingDialogExportOptions;
            m_pendingDialogExportAlbum.clear();
            performBatchExport(assets, path, opts);
        } else if (purpose == PickerPurpose::ImportFolder) {
            m_uploads->addPicked({path});
        }
    });
    connect(m_filePicker, &FilePicker::filesPicked, this, [this](const QStringList &paths) {
        if (std::exchange(m_pickerPurpose, PickerPurpose::None) == PickerPurpose::ImportFiles)
            m_uploads->addPicked(paths);
    });
    connect(m_filePicker, &FilePicker::savePathPicked, this, [this](const QString &path) {
        const PickerPurpose purpose = m_pickerPurpose;
        m_pickerPurpose = PickerPurpose::None;
        if (purpose == PickerPurpose::ExportSingleFile && !m_pendingExportAssets.isEmpty()) {
            startExport({{m_pendingExportAssets.first(), path}}, m_transferSessionGen);
            m_pendingExportAssets.clear();
        } else if (purpose == PickerPurpose::ExportDialogSingle && !m_pendingDialogExportAssets.isEmpty()) {
            const auto assets = std::exchange(m_pendingDialogExportAssets, {});
            const auto opts = m_pendingDialogExportOptions;
            const QString album = std::exchange(m_pendingDialogExportAlbum, {});
            if (opts.format == exporting::Format::Pdf && opts.combinePdf && assets.size() > 1)
                startCombinedPdfExport(assets, path, opts, album);
            else if (opts.format == exporting::Format::Original)
                startExport({{assets.first(), path}}, m_transferSessionGen);
            else
                startConvertedExport({{assets.first(), path}}, opts, m_transferSessionGen);
        }
    });
    connect(m_filePicker, &FilePicker::cancelled, this, [this] {
        m_pickerPurpose = PickerPurpose::None;
        m_pendingExportAssets.clear();
        m_pendingDialogExportAssets.clear();
        m_pendingDialogExportAlbum.clear();
    });
    connect(m_filePicker, &FilePicker::failed, this, [this](const QString &msg) {
        m_pickerPurpose = PickerPurpose::None;
        m_pendingExportAssets.clear();
        m_pendingDialogExportAssets.clear();
        m_pendingDialogExportAlbum.clear();
        setError(msg);
    });

    m_icloudSource = std::make_unique<ICloudSource>(&m_db, &m_cache, m_opts.sessionDir, m_opts.syncExecutable,
                                                    m_icloudWrites);
    m_icloudSource->setSyncPaused(m_syncPaused);
    m_icloudSource->setWorkAfterClose(m_config.value(QStringLiteral("icloud.work_after_close")).toBool());
    m_icloudSource->setRecord(recordSetting());
    m_uploads = std::make_unique<UploadController>(
        &m_ioPool, QDir(m_opts.dataDir).filePath(QStringLiteral("pasted")),
        UploadController::Hooks{
            [this] { return canUpload(); },
            [this] { return m_icloudWrites; },
            [this](const QString &msg) { setNotice(msg); },
            [this](const QString &msg) { setError(msg); },
            [this] {
                if (m_pickerPurpose != PickerPurpose::None)
                    return false; // a file dialog is already open
                m_pickerPurpose = PickerPurpose::ImportFiles;
                m_filePicker->openFiles(tr("Add to iCloud"));
                return true;
            },
            [this] {
                if (m_pickerPurpose != PickerPurpose::None)
                    return false;
                m_pickerPurpose = PickerPurpose::ImportFolder;
                m_filePicker->pickDirectory(tr("Add Folder to iCloud"));
                return true;
            },
            [this](const QString &albumId, QString *why) -> QString {
                const QString cannot = tr("This album can’t take photos. Choose an album of your own.");
                for (const AlbumInfo &a : std::as_const(m_albums)) {
                    if (a.albumId != albumId)
                        continue;
                    if (a.kind == QLatin1String("shared")) { // files are uploaded, then posted (#670)
                        if (!a.canPost)
                            *why = tr("This Shared Album doesn’t take photos from Chitra.");
                        else if (!canPostFiles()) // also while an older sidecar runs, which wouldn't post them
                            *why = tr("Can’t add to albums right now");
                        else
                            return a.title.isEmpty() ? tr("Untitled Album") : a.title;
                    } else if (a.kind == QLatin1String("folder"))
                        *why = tr("Folders hold albums, not photos. Drop on an album inside it.");
                    else if (a.sourceId != QLatin1String("icloud") || !canAlbums())
                        *why = cannot;
                    else
                        return a.title.isEmpty() ? tr("Untitled Album") : a.title;
                    return {};
                }
                *why = cannot;
                return {};
            },
            [this] { return canAlbums(); },
            [this] { return m_hasSharedLibrary && m_library == Library::Shared; },
            [this](const QString &albumId) {
                return std::any_of(m_albums.cbegin(), m_albums.cend(), [&](const AlbumInfo &a) {
                    return a.albumId == albumId && a.kind == QLatin1String("shared");
                });
            },
        });
    m_uploads->setSource(m_icloudSource.get());
    const auto connecting = [this] {
        return m_authState == QLatin1String("resuming")
            || (m_authState == QLatin1String("authenticated") && m_icloudSource->librariesOpening());
    };
    m_albumProposal = std::make_unique<AlbumProposal>(
        &m_ioPool, &m_db, m_icloudSource.get(),
        AlbumProposal::Hooks{
            [this] { return canAlbums(); },
            [this] { return m_icloudWrites; },
            connecting,
            [this] { return (m_albumPicker && !m_albumPicker->idle()) || removingFromAlbum(); },
            [this](const QString &msg) { setNotice(msg); },
            [this](const QString &msg) { setError(msg); },
        });
    connect(this, &Backend::authChanged, m_albumProposal.get(), &AlbumProposal::connectionChanged);
    connect(this, &Backend::capabilitiesChanged, m_albumProposal.get(), &AlbumProposal::connectionChanged);
    m_albumPicker = std::make_unique<AlbumPicker>(
        &m_ioPool, &m_db, m_icloudSource.get(),
        AlbumPicker::Hooks{
            [this] { return canAlbums(); },
            [this] { return canSharedAlbums(); },
            connecting,
            [this] { return !m_albumProposal->idle(); },
            [this] {
                const QVariantMap target = albumTarget();
                if (!target.value(QStringLiteral("enabled")).toBool())
                    return AlbumPicker::Target{};
                if (m_viewerOpen || selectedCount() == 0) {
                    // Years and Months show cards: the focused photo isn't on screen, so it isn't chosen.
                    const QString grid = gridGranularity();
                    if (!m_viewerOpen && (grid == QLatin1String("years") || grid == QLatin1String("months")))
                        return AlbumPicker::Target{};
                    return AlbumPicker::Target{{target.value(QStringLiteral("assetId")).toString()}, 0};
                }
                const QStringList ids = assetIds(selectionWrite().assets);
                return AlbumPicker::Target{ids, selectedCount() - int(ids.size())};
            },
            [this](const QString &dropAlbum) {
                QVariantList rows;
                const auto offer = [&rows](const AlbumRow &a, bool shared) {
                    rows << QVariantMap{{QStringLiteral("albumId"), a.albumId},
                                        {QStringLiteral("title"), a.title.isEmpty() ? tr("Untitled Album") : a.title},
                                        {QStringLiteral("itemCount"), a.itemCount},
                                        {QStringLiteral("coverKey"), a.coverKey},
                                        {QStringLiteral("coverUrl"), a.coverUrl},
                                        {QStringLiteral("shared"), shared}};
                };
                for (const AlbumRow &a : std::as_const(m_ownAlbums)) {
                    // The open one's photos are in it already.
                    if (albumShown() != a.albumId || dropAlbum == a.albumId)
                        offer(a, false);
                }
                if (canSharedAlbums()) {
                    for (const AlbumRow &a : std::as_const(m_postableAlbums))
                        offer(a, true);
                }
                return rows;
            },
            [this](const QString &msg) { setNotice(msg); },
            [this](const QString &msg) { setError(msg); },
            [this] { m_openNewAlbum = true; },
            [this](const QString &albumId) {
                if (!std::exchange(m_openNewAlbum, false))
                    return; // the user went elsewhere while iCloud made it
                m_albumToOpen = albumId;
                openNewAlbum();
            },
            [this](const QString &albumId) {
                const auto album = std::find_if(m_albums.cbegin(), m_albums.cend(),
                                                [&](const AlbumInfo &a) { return a.albumId == albumId; });
                return album == m_albums.cend() || album->title.isEmpty() ? tr("Untitled Album") : album->title;
            },
        });
    connect(this, &Backend::authChanged, m_albumPicker.get(), &AlbumPicker::connectionChanged);
    connect(this, &Backend::capabilitiesChanged, m_albumPicker.get(), &AlbumPicker::connectionChanged);
    m_albumRemoval = std::make_unique<AlbumRemoval>(
        &m_ioPool, &m_db, m_icloudSource.get(),
        AlbumRemoval::Hooks{
            [this] { return canAlbums(); },
            [this] { return canSharedAlbums(); },
            [this] { // the sidecar makes one change to the user's albums at a time; a post is apart from those
                // Only the picker's own Shared Album post: one of dropped files may run beside its other writes.
                return (!m_albumPicker->idle() && (!m_albumPicker->posting() || m_albumPicker->postingUploads()))
                    || !m_albumProposal->idle() || deletingAlbum();
            },
            [this] {
                const QVariantMap target = removalTarget();
                if (!target.value(QStringLiteral("enabled")).toBool())
                    return AlbumRemoval::Target{};
                const bool shared = target.value(QStringLiteral("shared")).toBool();
                const bool ofSelection = !m_viewerOpen && selectedCount() > 0;
                return AlbumRemoval::Target{
                    !ofSelection ? QStringList{target.value(QStringLiteral("assetId")).toString()}
                                 : assetIds(shared ? selectionWrite().posts : selectionWrite().assets),
                    target.value(QStringLiteral("albumId")).toString(),
                    target.value(QStringLiteral("albumTitle")).toString(), shared};
            },
            [this](const QString &albumId) {
                return std::any_of(m_albums.cbegin(), m_albums.cend(), [&](const AlbumInfo &a) {
                    return a.albumId == albumId && a.sourceId == QLatin1String("icloud_shared");
                });
            },
            [this](const QString &msg, bool undo) { undo ? setNotice(msg, uploads::kUndoMs) : setNotice(msg); },
            [this](const QString &msg) { setError(msg); },
            [this](const QString &albumId, const QStringList &ids) { return m_albumPicker->addDropped(albumId, false, {ids, 0}); },
        });
    connect(this, &Backend::capabilitiesChanged, m_albumRemoval.get(), &AlbumRemoval::recheck);
    connect(this, &Backend::noticeChanged, m_albumRemoval.get(), [this] {
        m_albumRemoval->messageChanged(m_errorMessage.isEmpty() ? m_noticeMessage : m_errorMessage);
    });
    connect(m_uploads.get(), &UploadController::undoChanged, m_albumRemoval.get(), [this] {
        if (!m_uploads->undoText().isEmpty()) // Ctrl+Z is about what came last
            m_albumRemoval->endUndo();
    });
    connect(m_albumRemoval.get(), &AlbumRemoval::changed, this, &Backend::favoriteChanged);
    connect(m_albumRemoval.get(), &AlbumRemoval::changed, this, &Backend::deleteChanged);
    connect(m_albumRemoval.get(), &AlbumRemoval::chosen, this, [this] {
        m_removalSelection = !m_viewerOpen && selectedCount() > 0 ? m_selectionRevision : -1;
    });
    connect(m_albumRemoval.get(), &AlbumRemoval::finished, this, &Backend::onRemovalFinished);
    m_exporter = std::make_unique<ExportController>(
        &m_ioPool, &m_db, m_settings.get(),
        ExportController::Hooks{
            [this] {
                QVector<LightAsset> targets;
                if (m_viewerOpen) {
                    if (auto a = currentViewerLightAsset())
                        targets.push_back(*a);
                } else if (selectedCount() > 0) {
                    const QList<int> indices = selectedIndices();
                    targets.reserve(indices.size());
                    for (int idx : indices)
                        targets.push_back(m_rowModel.assetDetail(idx));
                } else if (m_rowModel.isLoaded(m_focusedIndex)) {
                    targets.push_back(m_rowModel.assetDetail(m_focusedIndex));
                }
                if (targets.isEmpty() || dropUploadPlaceholders(targets))
                    return ExportController::TargetBundle{};
                const QString album = m_activeView == QLatin1String("album") ? m_activeAlbumTitle : QString();
                return ExportController::TargetBundle{std::move(targets), album};
            },
            [this] {
                if (!m_viewerOpen)
                    return ExportController::TargetBundle{};
                std::optional<LightAsset> target;
                if (!m_mapViewerAssets.isEmpty())
                    target = currentViewerLightAsset();
                else if (m_rowModel.isLoaded(m_viewerIndex))
                    target = m_rowModel.assetDetail(m_viewerIndex);
                if (!target)
                    return ExportController::TargetBundle{};
                QVector<LightAsset> one{*target};
                if (dropUploadPlaceholders(one))
                    return ExportController::TargetBundle{};
                const QString album = m_activeView == QLatin1String("album") ? m_activeAlbumTitle : QString();
                return ExportController::TargetBundle{std::move(one), album};
            },
            [this] { return m_hasSharedLibrary ? m_library : Library::Both; },
            [this](const QVector<LightAsset> &assets, const exporting::Options &opts, const QString &album) {
                startDialogExport(assets, opts, album);
            },
            [this](const QString &msg) { setNotice(msg); },
            [this](const QString &msg) { setError(msg); },
            [this](int count) { return skippedUploadsText(count); },
        });
    QQmlEngine::setObjectOwnership(m_exporter.get(), QQmlEngine::CppOwnership);
    connect(this, &Backend::viewChanged, this, [this] {
        m_openNewAlbum = false;
        m_albumToOpen.clear();
    });
    // A photo opened meanwhile, even if closed again: the user moved on.
    connect(this, &Backend::viewerChanged, this, [this] {
        if (m_viewerOpen)
            m_openNewAlbum = false;
    });
    // What the catalog says is waiting, for badges and the status popup before (or without) a sidecar.
    m_ioPool.start([db = &m_db, uploads = QPointer<UploadController>(m_uploads.get())] {
        QVector<UploadController::PendingUpload> rows;
        for (const auto &[id, path, state, code] : db->pendingUploads())
            rows.push_back({id, path, state, code});
        QMetaObject::invokeMethod(qApp, [uploads, rows] {
            if (uploads)
                uploads->restore(rows);
        }, Qt::QueuedConnection);
    });
    connect(m_icloudSource.get(), &ICloudSource::uploadReplaced, this, &Backend::followUploadedPhoto);
    connect(m_icloudSource.get(), &ICloudSource::uploadStateChanged, this,
            [this](qint64 id, const QString &state, const QString &, const QString &) {
                const bool replaced = (std::exchange(m_lastReplacedUploadId, 0) == id);
                const bool noReplacement = (state == QLatin1String("discarded"))
                    || ((state == QLatin1String("done") || state == QLatin1String("duplicate")) && !replaced);
                if (!noReplacement)
                    return;
                const QString key = QStringLiteral("upload|u%1").arg(id);
                m_terminalUploadKeys.insert(key);
                if (m_pendingUploadFocus.uploadKey == key)
                    m_pendingUploadFocus = {};
                if (m_pendingUploadViewer.uploadKey == key)
                    m_pendingUploadViewer = {};
                m_pendingUploadSelections.removeIf([&](const PendingUploadSelection &e) {
                    return e.uploadKey == key;
                });
                if (m_pendingUploadSelections.isEmpty())
                    m_explicitSelectionEdits.clear();
            });
    if (m_config.value(QStringLiteral("cache.prepare_previews")).toBool()) {
        m_previews = std::make_unique<PreviewPreparation>(m_db.dbPath(), m_opts.cacheDir);
        connect(m_previews.get(), &PreviewPreparation::thumbnailsNeeded, this,
                [this](const QString &, const QStringList &ids) {
                    m_icloudSource->requestAssets(ids, CacheTier::PreviewSource, false);
                });
        connect(m_previews.get(), &PreviewPreparation::previewReady, this, [this](const QString &key) {
            emit assetThumbReady(key);
            scheduleCacheLimitEnforce();
        });
        // In a new library these arrive long after the sync has ended.
        connect(m_previews.get(), &PreviewPreparation::finished, m_autoIndex.get(), &AutoIndex::consider);
        connect(m_previews.get(), &PreviewPreparation::error, this,
                [this](const QString &message) { appendDebugLog(QStringLiteral("Preview preparation: ") + message); });
        connect(m_icloudSource.get(), &ICloudSource::assetRequestsCancelled, this,
                [this](const QStringList &ids, CacheTier tier) {
                    if (tier == CacheTier::PreviewSource)
                        m_previews->cancelled(ids);
                });
    }
    attachSource(m_icloudSource.get());
    connect(m_icloudSource.get(), &ICloudSource::videoStreamReady, this,
            [this](const QString &sourceId, const QString &assetId, const QString &url) {
                const QString key = sourceId + QLatin1Char('|') + assetId;
                if (!m_viewerOpen || m_viewer.key != key || m_waitingVideoKey != key)
                    return;
                m_viewerMediaUrl = url;
                m_viewerMediaLoading = url.isEmpty();
                m_viewerMediaError.clear();
                if (url.isEmpty()) {
                    m_icloudSource->cancelVideoStream();
                    if (m_icloudSource->isRunning() && canDownload()) {
                        requestAssetFromSource(sourceId, assetId, CacheTier::Video, true);
                    } else {
                        m_waitingVideoKey.clear();
                        m_waitingVideoSourceId.clear();
                        m_waitingVideoAssetId.clear();
                        m_viewerMediaLoading = false;
                        m_viewerMediaError = unavailableDownloadReason(CacheTier::Video);
                    }
                }
                emit viewerMediaChanged();
            });
    connect(m_icloudSource.get(), &ICloudSource::favoriteFinished, this, [this](const QStringList &done) {
        if (m_favoriteAssets.isEmpty())
            return;
        const int asked = int(m_favoriteAssets.size());
        QHash<QString, AssetLocator> stored;
        for (const QString &id : done) {
            const QString key = QStringLiteral("icloud|") + id;
            stored.insert(key, m_favoriteAssets.value(key));
        }
        // A map/detached viewer keeps its own small asset list.
        for (LightAsset &asset : m_mapViewerAssets) {
            if (stored.contains(asset.compositeKey())) {
                if (m_favoriteValue) asset.flags |= FlagFavorite;
                else asset.flags &= ~FlagFavorite;
            }
        }
        const int failed = asked - int(stored.size());
        // Where some of a selection couldn't be unfavorited, those stay selected by themselves: F
        // again then tries them, where F on the whole selection would put the others back.
        if (failed > 0 && !m_favoriteValue && m_favoriteSelection == m_selectionRevision)
            deselectKept(stored);
        else if (m_activeView == QLatin1String("favorites") && !m_favoriteValue)
            deselect(stored.keys()); // they leave this view with the next read
        if (failed > 0) {
            // Those iCloud didn't confirm go back at once.
            m_favoriteAssets = stored;
            favoriteWriteChanged();
            setError(asked == 1 ? tr("Couldn’t update favorite in iCloud. Try again.")
                     : m_favoriteValue ? tr("Couldn’t favorite %Ln photos", "", failed)
                                       : tr("Couldn’t unfavorite %Ln photos", "", failed));
        } else if (m_writeSkipped > 0) {
            setNotice(tr("Skipped %Ln photos that can’t be changed", "", m_writeSkipped));
        }
        m_favoriteAcknowledged = !stored.isEmpty();
        // Favorite updates keep their SQLite rowid: a delta read cannot see them.
        reloadCatalog(ReloadKind::Verify);
    });
    connect(m_icloudSource.get(), &ICloudSource::deleteFinished, this, [this](const QStringList &done) {
        if (m_deleteKeys.isEmpty())
            return;
        const int asked = int(m_deleteKeys.size());
        const bool wasVideo = m_deleteIsVideo;
        m_deleteKeys.clear();
        m_deleteIsVideo = false;
        emit deleteChanged();
        emit favoriteChanged();
        QSet<QString> deleted;
        for (const QString &id : done)
            deleted.insert(QStringLiteral("icloud|") + id);
        const int failed = asked - int(deleted.size());
        if (!deleted.isEmpty()) {
            movePast(deleted, failed == 0 ? m_deleteSelection : -1);
            for (const QString &key : std::as_const(deleted))
                m_nav.pruneAsset(key);
            emit navigationChanged();
            if (!m_mapViewerAssets.isEmpty()) {
                const QString currentKey = m_viewerOpen && m_viewerIndex >= 0 && m_viewerIndex < m_mapViewerAssets.size()
                    ? m_mapViewerAssets.at(m_viewerIndex).compositeKey()
                    : QString();
                bool removedAny = false;
                for (int i = m_mapViewerAssets.size() - 1; i >= 0; --i) {
                    if (deleted.contains(m_mapViewerAssets.at(i).compositeKey())) {
                        m_mapViewerAssets.removeAt(i);
                        removedAny = true;
                    }
                }
                if (removedAny && m_viewerOpen) {
                    if (m_mapViewerAssets.isEmpty()) {
                        closeViewer();
                    } else {
                        int nextIndex = -1;
                        if (!currentKey.isEmpty() && !deleted.contains(currentKey)) {
                            for (int i = 0; i < m_mapViewerAssets.size(); ++i) {
                                if (m_mapViewerAssets.at(i).compositeKey() == currentKey) {
                                    nextIndex = i;
                                    break;
                                }
                            }
                        }
                        const bool switched = (nextIndex < 0);
                        m_viewerIndex = switched
                            ? qBound(0, m_viewerIndex, int(m_mapViewerAssets.size()) - 1)
                            : nextIndex;
                        const LightAsset &a = m_mapViewerAssets.at(m_viewerIndex);
                        m_viewer = AssetLocator{a.compositeKey(), a.localDay, a.captureEpochMs};
                        if (switched) {
                            if (canDownload())
                                requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);
                            noteViewerPhoto(false);
                            prepareViewerMedia();
                        }
                        emit viewerChanged();
                    }
                }
            }
            if (m_mapController) {
                for (const QString &key : std::as_const(deleted))
                    m_mapController->pruneDrawerAsset(key);
                if (m_activeView == QLatin1String("map"))
                    m_mapController->loadFromCatalog(false, m_library);
            }
            if (m_loader)
                m_loader->startAlbumsRead(m_library);
        }
        if (failed > 0)
            setError(asked > 1  ? tr("Couldn’t delete %Ln photos", "", failed)
                     : wasVideo ? tr("Couldn’t delete video from iCloud. Try again.")
                                : tr("Couldn’t delete photo from iCloud. Try again."));
        else if (m_writeSkipped > 0)
            setNotice(tr("Skipped %Ln photos that can’t be changed", "", m_writeSkipped));
        else
            setNotice(asked > 1  ? tr("%Ln photos deleted", "", asked)
                      : wasVideo ? tr("Moved video to Recently Deleted")
                                 : tr("Moved photo to Recently Deleted"));
        reloadCatalog(ReloadKind::Verify);
    });
    connect(m_icloudSource.get(), &ICloudSource::albumDeleted, this, &Backend::onAlbumDeleted);
    connect(m_icloudSource.get(), &ICloudSource::commandFailed, this, [this](int requestId, const QString &) {
        onAlbumDeleted(requestId, {}, false, QStringLiteral("album_delete_failed")); // nothing was sent
    });
    connect(m_icloudSource.get(), &ICloudSource::capabilitiesChanged, this, &Backend::capabilitiesChanged);
    connect(m_icloudSource.get(), &ICloudSource::debugLogLine, this, [this](const QString &line) {
        appendDebugLog(line);
    });
    connect(m_icloudSource.get(), &ICloudSource::workStopped, this, [this] {
        if (m_previews)
            m_previews->offline();
        appendDebugLog(QStringLiteral("iCloud downloads stopped."));
        cancelActiveViewportThumbs(); // a lookup begun before sign-out must not queue work for the next session
        failPendingTransfersForSource(QStringLiteral("icloud"));
        failPendingTransfersForSource(QStringLiteral("icloud_shared"));
        onAlbumDeleted(m_albumDeletion, {}, false, QStringLiteral("not_confirmed"));
    });
    connect(m_icloudSource.get(), &ICloudSource::libraryCleared, this, &Backend::onLibraryCleared);
    connect(m_icloudSource.get(), &ICloudSource::deletionsHeld, this, [this](int count, int revision, bool notify) {
        const bool changed = std::exchange(m_heldRevision, revision) != revision;
        setHeldDeletions(count, m_heldDeletionsIgnored && !notify);
        if (changed && m_activeView == QLatin1String("deletions"))
            reloadCatalog(ReloadKind::Verify); // Review shows what Apply would take
    });
    connect(m_icloudSource.get(), &ICloudSource::albumWaiting, this, [this](int count, const QStringList &albumIds) {
        m_waitingAlbumAdds = count;
        m_waitingAlbums = albumIds;
        emit albumWaitingChanged();
    });
    connect(m_icloudSource.get(), &ICloudSource::albumsChanged, this, [this] {
        forgetInfo();
        if (m_loader)
            m_loader->startAlbumsRead(m_library);
        // While photos leave the open album, the answer right behind this one reads it again.
        if (m_activeView == QLatin1String("album") && !removingFromAlbum())
            reloadCatalog(ReloadKind::Verify);
    });

    // The window's first frame needs the day skeleton, the counts and the newest photos;
    // wait for just that part (tens of ms at 300k) and let the rest stream in behind it.
    reloadCatalog(ReloadKind::Full);
    if (m_loader && !m_loader->waitAndDeliver(10000))
        qWarning("chitra: catalog read did not answer within 10 s; starting with an empty grid");
    // The sidebar's album list is read on its own connection while the window loads;
    // nothing waits for it (started after the wait, which takes the first message).
    if (m_loader)
        m_loader->startAlbumsRead(m_library);

    if (autoStartICloud) {
        if (!m_opts.syncExecutable.isEmpty()) {
            m_icloudSource->start(true);
        } else {
            m_authState = QStringLiteral("sidecar_missing");
            emit authChanged();
        }
    }
}

ThumbImageProvider *Backend::createImageProvider() {
    auto *provider = new ThumbImageProvider(
        &m_db,
        &m_cache,
        [this](const QString &sourceId, const QString &assetId, CacheTier tier, bool highPriority) {
            QMetaObject::invokeMethod(
                this,
                [this, sourceId, assetId, tier, highPriority] {
                    // The viewer's read-ahead (the only normal-priority display request) is a
                    // guess: none when nothing can download (no failure to report), and none
                    // for a neighbour the viewer has moved away from since it was asked for.
                    if (tier == CacheTier::Display && !highPriority
                        && (!downloadCanArrive(tier) || !m_imageProvider
                            || !m_imageProvider->wantsReadAhead(sourceId, assetId)))
                        return;
                    requestAssetFromSource(sourceId, assetId, tier, highPriority);
                },
                Qt::QueuedConnection);
        },
        [this](const QString &sourceId, const QString &assetId, CacheTier tier) {
            QMetaObject::invokeMethod(
                this,
                [this, sourceId, assetId, tier] {
                    // An image no longer shown.
                    cancelUnlessAwaited(sourceId, assetId, tier);
                },
                Qt::QueuedConnection);
        });
    provider->setThumbnailBudget(m_thumbBudgetBytes);
    m_imageProvider = provider;
    return provider;
}

MapTileProvider *Backend::createMapTileProvider() {
    auto *provider = new MapTileProvider();
    m_mapTileProvider = provider;
    if (m_info)
        m_info->setBasemap(provider->basemap());
    if (m_mapController)
        m_mapController->setTileProvider(provider);
    return provider;
}

void Backend::detachMapTileProvider() {
    if (m_info)
        m_info->setBasemap(nullptr);
    if (m_mapController)
        m_mapController->setTileProvider(nullptr);
    m_mapTileProvider = nullptr;
}

FaceImageProvider *Backend::createFaceImageProvider() const {
    return new FaceImageProvider(m_opts.cacheDir);
}

qint64 Backend::decodedImageCacheBytes() const {
    return m_imageProvider ? m_imageProvider->memoryCacheBytes() : 0;
}

QObject *Backend::mapControllerObject() { return m_mapController.get(); }
QObject *Backend::infoObject() { return m_info.get(); }
QObject *Backend::uploadsObject() { return m_uploads.get(); }
QObject *Backend::albumProposalObject() { return m_albumProposal.get(); }
QObject *Backend::albumPickerObject() { return m_albumPicker.get(); }
QObject *Backend::albumRemovalObject() { return m_albumRemoval.get(); }
QObject *Backend::exporterObject() { return m_exporter.get(); }
bool Backend::removingFromAlbum() const { return m_albumRemoval && m_albumRemoval->removing(); }

SyncCapabilities Backend::syncCapabilities() const {
    return m_icloudSource ? m_icloudSource->capabilities() : SyncCapabilities{};
}

bool Backend::canFavorite() const { return syncCapabilities().favorite; }
bool Backend::canHide() const { return syncCapabilities().hide; }
bool Backend::canDelete() const { return syncCapabilities().remove; }
bool Backend::canUpload() const { return syncCapabilities().upload; }
bool Backend::canAlbums() const { return syncCapabilities().albums; }
bool Backend::canSharedAlbums() const { return syncCapabilities().sharedAlbums; }
bool Backend::canPostFiles() const { return canSharedAlbums() && m_icloudSource && m_icloudSource->uploadPosts(); }
QVariantMap Backend::albumTarget() const { return writeTarget(canAlbums()); }

bool Backend::idleInhibited() const { return m_idleInhibitor && m_idleInhibitor->active(); }

void Backend::setThumbnailViewport(int tiles, int tilePixels) {
    if (tiles <= 0 || tilePixels <= 0)
        return;
    // Thumbnails decode to cover the square tile (KeepAspectRatioByExpanding), so a
    // 4:3 photo is ~1.33 tiles of pixels. Three viewports' worth lets scrolling back
    // about two screens come from memory.
    constexpr qint64 kViewports = 3;
    const qint64 tileBytes = qint64(qMin(tilePixels, 4096)) * qMin(tilePixels, 4096) * 4;
    const qint64 wanted = tileBytes * qMin(tiles, 10000) * kViewports * 4 / 3; // 4/3: aspect slack
    const qint64 budget = qBound(ThumbImageProvider::kMinThumbBudgetBytes, wanted,
                                 ThumbImageProvider::kMaxThumbBudgetBytes);
    const int oldTilePixels = m_thumbTilePixels;
    m_thumbTilePixels = tilePixels;
    m_thumbBudgetBytes = budget;
    if (!m_imageProvider)
        return;
    // Images decoded for the old tile size are never asked for again.
    if (oldTilePixels != 0 && oldTilePixels != tilePixels)
        m_imageProvider->dropThumbnailsOfSize(oldTilePixels);
    m_imageProvider->setThumbnailBudget(budget);
}

void Backend::releaseMemory() {
    m_previewWindowHidden = true;
    dropViewerReadAhead(); // the next step reads ahead again
    if (m_previews)
        m_previews->setEnabled(false);
    if (m_imageProvider)
        m_imageProvider->clearMemoryCache();
    if (m_mapTileProvider)
        m_mapTileProvider->clearMemoryCache();
    if (m_mapController && m_activeView != QLatin1String("map"))
        m_mapController->clear();
    auto locker = std::make_shared<QEventLoopLocker>();
    m_ioPool.start([locker] { memory::releaseFreeMemory(); });
}

void Backend::attachSource(ICloudSource *source) {
    connect(source, &ICloudSource::catalogChanged, this, [this](bool rowsDeleted, bool editFound) {
        const bool now = editFound && !isBusyPhase(m_syncPhase); // else the sync's idle shows it
        m_batchSinceIdle |= !now;
        if (m_townNames && m_opts.nameTowns && m_authState != QLatin1String("clearing_library"))
            m_townNames->consider();
        if (m_search) {
            m_search->catalogChanged(); // people, places, cameras
            m_searchToldOfBatch = true;
        }
        // A delta read finds new rows by rowid. Once a row is gone, SQLite can give its rowid
        // to the next insert (an upload placeholder replaced by its photo, then another), so
        // the new row hides below the last rowid read: read the whole view instead.
        // Nor does it find changed ones, as a photo whose edit a download found.
        if (rowsDeleted || now)
            m_pendingReload = std::max(m_pendingReload, ReloadKind::Verify);
        if (now && m_previews)
            m_previews->refresh();
        // Show the very first batch immediately; coalesce rapid crawl pages to
        // eliminate UI churn.
        if (!m_hasLoadedFirstBatch || m_rowModel.totalAssets() < 200) {
            m_hasLoadedFirstBatch = true;
            m_reloadCoalesceTimer.stop();
            reloadCatalog(ReloadKind::Delta);
        } else {
            scheduleCatalogReload();
        }
    });

    connect(source, &ICloudSource::assetReady, this,
            [this](const QString &sourceId, const QString &assetId, CacheTier tier, const QString &localPath) {
                // Deliver directly to the waiting QQuickImageResponse — do NOT reset or rebuild
                // the row Repeater, which would flicker sibling tiles!
                const QString key = sourceId + QLatin1Char('|') + assetId;
                if (tier == CacheTier::Thumb)
                    m_autoIndex->imageArrived();
                if (m_previews)
                    m_previews->assetReady(sourceId, assetId, tier, localPath);
                const bool deliveredToWaiter = m_imageProvider
                    ? m_imageProvider->onAssetReady(sourceId, assetId, tier, localPath)
                    : false;
                if (tier == CacheTier::Thumb && !deliveredToWaiter)
                    emit assetThumbReady(key);

                if (tier == CacheTier::Display && m_waitingClipboardKey == key) {
                    m_waitingClipboardKey.clear();
                    startAsyncClipboardCopy(sourceId, assetId, localPath);
                }
                onClipboardFile(key, tier, localPath, {});

                if (tier == CacheTier::Original && m_openWith.waitingKey == key) {
                    m_openWith.waitingKey.clear();
                    stageOpenWith(localPath);
                }

                if (isExportTier(tier)) {
                    for (const WaitingExport &item : takeWaitingExports(key, tier)) {
                        if (item.run->combinedPdf) {
                            addPdfDownload(item.run, item.pdfIndex, localPath);
                        } else if (item.run->options.format == exporting::Format::Original) {
                            copyExportFiles(item.run, {{localPath, item.destPath}});
                        } else {
                            convertExportItems(item.run, {{localPath, item.destPath, item.meta}});
                        }
                    }
                }

                onDragAssetReady(key, tier, localPath);

                if (m_viewerOpen && key == m_viewer.key
                    && (tier == CacheTier::Display || tier == CacheTier::Original)) {
                    if (tier == CacheTier::Display)
                        setViewerImageError({});
                    if (tier == CacheTier::Original && key == m_viewerOriginalKey) {
                        m_viewerOriginalLoading = false;
                        m_viewerOriginalReady = true;
                        m_viewerOriginalFailed = false;
                        emit viewerOriginalChanged();
                    }
                    scheduleViewerContentProbe();
                }

                // A slideshow shows the still: a clip that lands meanwhile isn't played.
                // A video playing from the loopback stream keeps playing: changing the player's
                // source restarts it, and cancelling would cut the stream it reads. The file is
                // cached now, so the next open plays it locally.
                const bool playingFromStream = m_viewerMediaUrl.startsWith(QLatin1String("http://127.0.0.1:"))
                    && m_waitingVideoKey == key;
                if (tier == CacheTier::Video && playingFromStream && m_viewerOpen && key == m_viewer.key) {
                    m_finishedStreamKey = key; // not a pending download any more: sign-out or offline leave it playing
                    m_finishedStreamPath = localPath;
                }
                if (tier == CacheTier::Video && m_viewerOpen && key == m_viewer.key && !m_slideshowRunning
                    && !playingFromStream) {
                    m_viewerMediaGen->fetch_add(1, std::memory_order_relaxed); // invalidate any cache-miss lookup still returning
                    m_viewerMediaChecking = false;
                    if (m_icloudSource)
                        m_icloudSource->cancelVideoStream();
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

                if (tier == CacheTier::Thumb
                    && (sourceId == QLatin1String("icloud") || sourceId == QLatin1String("icloud_shared"))) {
                    m_activeViewportThumbIds.remove(assetId);
                }

                // Disk-use totals are summed off the GUI thread by that pass: summing
                // cache_entries here took ~20 ms per download at 300k thumbnails.
                scheduleCacheLimitEnforce();
            });

    connect(source, &ICloudSource::assetProgress, this,
            [this](const QString &sourceId, const QString &assetId, CacheTier tier,
                   qint64 receivedBytes, qint64 totalBytes) {
                if (tier != CacheTier::Video || !m_viewerOpen)
                    return;
                const QString key = sourceId + QLatin1Char('|') + assetId;
                if (key != m_viewer.key)
                    return;
                m_viewerMediaReceivedBytes = qMax<qint64>(0, receivedBytes);
                m_viewerMediaTotalBytes = qMax<qint64>(0, totalBytes);
                emit viewerMediaChanged();
            });

    connect(source, &ICloudSource::assetFailed, this, &Backend::onAssetFailed);

    connect(source, &ICloudSource::syncProgress, this,
            [this](const QString &sourceId, int synced, int total, const QString &phase) {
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
                // When a sync finishes, flush any coalesced batch and read every row once:
                // updates and tombstones (favorites, deletes on the iPhone) keep their rowid,
                // so only this verify pass shows them. The media types backfill changes rows
                // between two idles, so the second verifies too if a batch came in between.
                // Each of these reads finds out first whether anything it shows was written since
                // its last one (CatalogDb::revision()), and else keeps what it has.
                if (phase == QLatin1String("idle") && m_previews)
                    m_previews->refresh();
                if (phase == QLatin1String("idle") && isBusyPhase(prevPhase))
                    m_autoIndex->consider();
                // What a pass over photos synced long ago stored (who added them, the direction) comes with no batch.
                // It runs between two idles.
                if (phase == QLatin1String("idle"))
                    forgetInfo(false);
                if (phase == QLatin1String("idle")
                    && (std::exchange(m_batchSinceIdle, false) || isBusyPhase(prevPhase))) {
                    m_reloadCoalesceTimer.stop();
                    // Album counts follow deletes and hides that only this pass shows.
                    if (m_loader)
                        m_loader->startAlbumsRead(m_library);
                    reloadCatalog(ReloadKind::Verify);
                    if (m_activeView == QLatin1String("map") && m_mapController)
                        m_mapController->loadFromCatalog(false, m_library);
                }
            });

    connect(source, &ICloudSource::syncOutcome, this, [this](bool ok) {
        m_syncOutcome = ok ? QStringLiteral("ok") : QStringLiteral("failed");
        if (ok)
            m_syncedAt = QDateTime::currentDateTimeUtc();
        emit syncOutcomeChanged();
    });

    connect(source, &ICloudSource::backgroundProgress, this, [this](const QString &phase, int done, int total) {
        const QString before = std::exchange(m_backgroundPhase, phase);
        m_backgroundDone = done;
        m_backgroundTotal = total;
        emit backgroundChanged();
        // The pictures of people, and the faces confirmed in Photos (#695), come after the sync's idle.
        // So do the keys of edited photos (#678), whose pictures the grid shows anew.
        const bool editsEnded = before == QLatin1String("edits") && phase != before;
        if (editsEnded || ((before == QLatin1String("people") || before == QLatin1String("faces")) && phase != before))
            m_autoIndex->consider();
        if (editsEnded) {
            if (m_previews)
                m_previews->refresh();
            reloadCatalog(ReloadKind::Verify);
        }
    });

    connect(source, &ICloudSource::authRequired, this, [this](const QString &state, const QString &hint) {
        const bool stateChanged = (m_authState != state);
        if (stateChanged && state == QLatin1String("clearing_library"))
            setLibraryRemovalPercent(0);
        if (state != QLatin1String("clearing_library") && m_removingBytes >= 0) {
            const qint64 freed = std::exchange(m_removingBytes, -1);
            if (state == QLatin1String("needs_login"))
                setNotice(freed > 0 ? tr("Library removed. %1 freed.").arg(QLocale().formattedDataSize(
                                          freed, 1, QLocale::DataSizeTraditionalFormat))
                                    : tr("Library removed from this computer."));
        }
        m_authState = state;
        if (m_previews) {
            if (state == QLatin1String("authenticated"))
                m_previews->setEnabled(!m_syncPaused && !m_previewWindowHidden && m_previewStorageAvailable);
            else
                m_previews->offline();
        }
        m_authHint = hint;
        if (m_icloudSource && (!m_icloudSource->appleId().isEmpty() || state == QLatin1String("needs_login")))
            m_appleId = m_icloudSource->appleId();
        if (stateChanged)
            appendDebugLog(QStringLiteral("Auth state -> %1").arg(state));
        const bool otherLibrary = state == QLatin1String("needs_login") || state == QLatin1String("account_mismatch")
            || state == QLatin1String("clearing_library");
        if (otherLibrary && !m_syncOutcome.isEmpty()) { // the next sync may be of another account
            m_syncOutcome.clear();
            m_syncedAt = {};
            emit syncOutcomeChanged();
        }
        emit authChanged();
        if (!canDownload())
            failUnavailableDownloads();
        if (stateChanged && state == QLatin1String("authenticated")) {
            requestMissingAlbumCovers();
            // The map asks once for each set of pins, and an ask made before iCloud was connected is dropped.
            if (m_activeView == QLatin1String("map") && m_mapController)
                m_mapController->requestThumbnailsAgain();
            m_autoIndex->consider(); // also when no sync follows
        }
    });

    connect(source, &ICloudSource::libraryRemovalProgress, this, &Backend::setLibraryRemovalPercent);

    connect(source, &ICloudSource::errorOccurred, this, [this, source](const QString &msg) {
        m_removingBytes = -1; // the removal failed, if one was running
        appendDebugLog(QStringLiteral("Source error: %1").arg(msg));
        setError(msg);
        // Only a sidecar error event keeps its reason for retranslation; process failures don't.
        m_errorFromICloud = !msg.isEmpty() && msg == source->retranslateLastError();
    });
}

void Backend::onAssetFailed(const QString &sourceId, const QString &assetId, CacheTier tier,
                            const QString &reason) {
    if (m_previews)
        m_previews->assetFailed(sourceId, assetId, tier);
    if (m_imageProvider)
        m_imageProvider->onAssetFailed(sourceId, assetId, tier, reason);

    const QString key = sourceId + QLatin1Char('|') + assetId;
    appendDebugLog(QStringLiteral("Download failed (%1 %2): %3")
                       .arg(key, cacheTierName(tier),
                            reason.isEmpty() ? QStringLiteral("unknown error") : reason));

    if (tier == CacheTier::Display && m_waitingClipboardKey == key) {
        m_waitingClipboardKey.clear();
        setError(!reason.isEmpty() ? reason : tr("Couldn’t copy this photo."));
    }
    onClipboardFile(key, tier, {}, reason.isEmpty() ? tr("Download failed.") : reason);
    if (isExportTier(tier)) {
        for (const WaitingExport &item : takeWaitingExports(key, tier)) {
            const QString err = reason.isEmpty() ? tr("Download failed.") : reason;
            if (item.run->combinedPdf) {
                if (item.pdfIndex >= 0 && item.pdfIndex < item.run->pdfFailed.size())
                    item.run->pdfFailed[item.pdfIndex] = true;
                if (item.run->firstError.isEmpty())
                    item.run->firstError = err;
                ++item.run->failed;
                --item.run->pdfWaiting;
                writeCombinedPdfIfReady(item.run);
            } else {
                finishExportFiles(item.run, {item.destPath}, 1, err);
            }
        }
    }
    if (tier == CacheTier::Original && m_openWith.waitingKey == key)
        failOpenWith(reason.isEmpty() ? tr("Download failed.") : reason);
    onDragAssetFailed(key, tier, reason);
    if (tier == CacheTier::Display && m_viewerOpen && key == m_viewer.key)
        setViewerImageError(reason.isEmpty() ? tr("Couldn’t load this photo.") : reason);
    if (tier == CacheTier::Original && m_viewerOriginalLoading && key == m_viewerOriginalKey) {
        // Keep the display image. No error dialog: offline and a failed original
        // must not loop or block zoom (#10).
        m_viewerOriginalLoading = false;
        m_viewerOriginalFailed = true;
        emit viewerOriginalChanged();
    }
    if (tier == CacheTier::Thumb
        && (sourceId == QLatin1String("icloud") || sourceId == QLatin1String("icloud_shared"))) {
        m_activeViewportThumbIds.remove(assetId);
    }
    if (tier == CacheTier::Video && m_viewerOpen && key == m_viewer.key) {
        m_waitingVideoKey.clear();
        m_waitingVideoSourceId.clear();
        m_waitingVideoAssetId.clear();
        const auto cur = currentViewerLightAsset();
        const bool showErr = m_pendingLivePlay || m_viewerMediaLoading
            || (cur && cur->isVideo());
        m_viewerMediaLoading = false;
        m_viewerMediaReceivedBytes = 0;
        m_viewerMediaTotalBytes = 0;
        m_pendingLivePlay = false;
        m_viewerLivePlaying = false;
        if (showErr)
            m_viewerMediaError = reason.isEmpty() ? tr("Couldn’t load this video.") : reason;
        emit viewerMediaChanged();
    }
}

void Backend::failPendingTransfersForSource(const QString &sourceId) {
    ++m_transferSessionGen;
    QStringList failedDisplayKeys;
    if (m_imageProvider)
        failedDisplayKeys = m_imageProvider->failAllWaitersForSource(sourceId);

    const QString prefix = sourceId + QLatin1Char('|');
    if (m_viewerOpen && failedDisplayKeys.contains(m_viewer.key))
        setViewerImageError(unavailableDownloadReason(CacheTier::Display));

    if (m_viewerOriginalLoading && m_viewerOriginalKey.startsWith(prefix)) {
        m_viewerOriginalLoading = false;
        m_viewerOriginalFailed = true;
        emit viewerOriginalChanged();
    }

    if (m_waitingClipboardKey.startsWith(prefix)) {
        m_waitingClipboardKey.clear();
        setError(tr("The copy was interrupted. Try again."));
    }
    failClipboardFiles(prefix, tr("The copy was interrupted. Try again."));

    if (m_dragOut.active) {
        for (auto it = m_dragOut.pending.cbegin(); it != m_dragOut.pending.cend(); ++it) {
            if (it.key().startsWith(prefix)) {
                failDragOut(tr("The drag was interrupted. Try again."));
                break;
            }
        }
    }

    if (m_waitingVideoKey.startsWith(prefix) && m_waitingVideoKey == m_finishedStreamKey) {
        // The download behind the stream finished and the file is cached, but the stream is gone:
        // the sidecar exited, or closed it on sign-out. Play the file: the player starts over
        // (a rare case), but the viewer neither goes blank nor shows an error.
        const QString cached = m_finishedStreamPath;
        if (m_viewerOpen && m_viewer.key == m_waitingVideoKey && !cached.isEmpty()) {
            cancelViewerVideoRequest();
            m_viewerMediaUrl = QUrl::fromLocalFile(cached).toString();
            m_viewerMediaError.clear();
            emit viewerMediaChanged();
            return;
        }
    }
    if (m_waitingVideoKey.startsWith(prefix)) {
        const auto cur = currentViewerLightAsset();
        const bool showErr = m_viewerOpen && m_viewer.key == m_waitingVideoKey
            && (m_pendingLivePlay || m_viewerMediaLoading
                || (cur && cur->isVideo()));
        m_waitingVideoKey.clear();
        m_waitingVideoSourceId.clear();
        m_waitingVideoAssetId.clear();
        m_viewerMediaLoading = false;
        m_viewerMediaReceivedBytes = 0;
        m_viewerMediaTotalBytes = 0;
        m_pendingLivePlay = false;
        m_viewerLivePlaying = false;
        if (showErr)
            m_viewerMediaError = tr("The video download was interrupted. Try again.");
        emit viewerMediaChanged();
    }
}

ICloudSource *Backend::sourceForId(const QString &sourceId) const {
    if (sourceId == QLatin1String("icloud") || sourceId == QLatin1String("icloud_shared"))
        return m_icloudSource.get();
    return nullptr;
}

void Backend::requestAssetFromSource(const QString &sourceId, const QString &assetId,
                                     CacheTier tier, bool highPriority) {
    ICloudSource *src = sourceForId(sourceId);
    if (!src || assetId.isEmpty())
        return;
    // Ended here, under the asset's own source: a Shared Album photo's waiters are keyed
    // icloud_shared|id, and only this side knows which source it asked for.
    if (!downloadCanArrive(tier)) {
        onAssetFailed(sourceId, assetId, tier, unavailableDownloadReason(tier));
        return;
    }
    src->requestAsset(assetId, tier, highPriority);
}

// Without a sidecar nothing arrives. Without a usable session, the sidecar holds what it is
// asked for until the next sign-in: thumbnails may wait for that and arrive with it, but a
// drag, a copy, the viewer or an export is someone waiting, so those end now and say why.
bool Backend::downloadCanArrive(CacheTier tier) const {
    if (!m_icloudSource || !m_icloudSource->isRunning())
        return false;
    return tier == CacheTier::Thumb || tier == CacheTier::PreviewSource || canDownload();
}

bool Backend::transferWaitsFor(const QString &key, CacheTier tier) const {
    if (isExportTier(tier) && m_exportLookupKeys.contains(key))
        return true;
    for (auto it = m_waitingExportFiles.constFind(key); it != m_waitingExportFiles.cend() && it.key() == key; ++it) {
        if (it->tier == tier)
            return true;
    }
    if (tier == CacheTier::Original && (m_openWith.waitingKey == key || m_openWith.lookupKey == key))
        return true;
    if (key == m_waitingClipboardKey && tier == CacheTier::Display)
        return true;
    if (const auto file = m_clipboardPending.constFind(key);
        file != m_clipboardPending.cend() && m_clipboardFiles.at(file.value()).fetchTier == tier)
        return true;
    if (key == m_clipboardLookupKey && tier == m_clipboardLookupTier)
        return true;
    if (m_dragOut.active && !m_dragOut.lookupKey.isEmpty()
        && m_dragOut.lookupKey == key && m_dragOut.lookupTier == tier)
        return true;
    const auto drag = m_dragOut.pending.constFind(key);
    if (drag == m_dragOut.pending.cend())
        return false;
    const int idx = drag.value();
    return idx >= 0 && idx < m_dragOut.sources.size() && m_dragOut.sources.at(idx).fetchTier == tier;
}

// Cancels a download only if nothing else waits for it: an image of the same photo (the
// viewer's, a slideshow's), the zoomed viewer's original, the viewer's clip, a copy or a drag-out.
void Backend::cancelUnlessAwaited(const QString &sourceId, const QString &assetId, CacheTier tier) {
    const QString key = sourceId + QLatin1Char('|') + assetId;
    if ((m_imageProvider && m_imageProvider->hasLiveWaiter(sourceId, assetId, tier))
        || transferWaitsFor(key, tier)
        || (tier == CacheTier::Original && m_viewerOriginalLoading && key == m_viewerOriginalKey)
        || (tier == CacheTier::Video && key == m_waitingVideoKey))
        return;
    cancelAssetFromSource(sourceId, assetId, tier);
}

void Backend::cancelAssetFromSource(const QString &sourceId, const QString &assetId, CacheTier tier) {
    if (ICloudSource *src = sourceForId(sourceId))
        src->cancelAssetRequests({assetId}, tier);
}

void Backend::scheduleCatalogReload() {
    if (!m_reloadCoalesceTimer.isActive())
        m_reloadCoalesceTimer.start();
}

CatalogFilter Backend::currentFilter() const {
    CatalogFilter f;
    f.library = m_library;
    f.sourceId = m_activeSourceId;
    f.favoritesOnly = (m_activeView == QLatin1String("favorites"));
    f.mediaKinds = mediaKindForView(m_activeView);
    if (m_activeView == QLatin1String("recent"))
        f.addedSinceMs = m_recentSinceMs;
    if (m_activeView == QLatin1String("people")) { // no photos
        static const auto kNone = std::make_shared<const SearchHits>();
        f.hits = kNone;
    }
    f.editedOnly = (m_activeView == QLatin1String("edited"));
    f.heldDeletionsOnly = (m_activeView == QLatin1String("deletions"));
    f.deletedOnly = (m_activeView == QLatin1String("deleted"));
    if (m_activeView == QLatin1String("album")) {
        f.albumSourceId = m_activeAlbumSourceId;
        f.albumId = m_activeAlbumId;
    }
    applySearchFilter(&f, m_activeSearch);
    return f;
}

void Backend::applySearchFilter(CatalogFilter *filter, const SearchResultPtr &search) const {
    if (!search)
        return;
    filter->hits = search->hits;
    if (const SearchChip *date = search->query.date()) {
        filter->firstDay = date->firstDay;
        filter->lastDay = date->lastDay;
    }
    if (!search->hits) {
        for (const SearchChip &chip : search->query.chips) {
            if (chip.kind == SearchChip::MediaType && chip.id == SearchChip::kFavorites)
                filter->favoritesOnly = true;
            else if (chip.kind == SearchChip::MediaType)
                filter->mediaKinds = chip.id;
        }
    }
}

void Backend::reloadCatalog(ReloadKind kind) {
    if (!m_loader || kind == ReloadKind::None)
        return;
    if (m_parked.snapshot)
        m_parked.missed = std::max({m_parked.missed, m_pendingReload, std::min(kind, ReloadKind::Verify)});
    if (kind == ReloadKind::Full) {
        // A new generation: anything still running for the old view stops and is ignored.
        if (std::exchange(m_pendingSearch, nullptr))
            m_search->show(m_activeSearch);
        ++m_loadGeneration;
        m_loader->cancelBefore(m_loadGeneration);
        m_pendingReload = ReloadKind::None;
        m_loadInFlight = true;
        m_snapshotComplete = false;
        m_keepPlace = false;
        if (!std::exchange(m_awaitingFirstPart, true))
            emit viewLoadingChanged();
        m_loader->startFullLoad(m_loadGeneration, currentFilter(), m_rowModel.newCutoffEpochMs(), m_recentSinceMs);
        return;
    }
    m_pendingReload = std::max(m_pendingReload, kind);
    startNextReload();
}

void Backend::startNextReload() {
    // One read at a time, and none until the snapshot is complete (the GUI still fills it).
    if (!m_loader || m_loadInFlight || !m_snapshotComplete || m_pendingReload == ReloadKind::None)
        return;
    const bool verify = m_pendingReload == ReloadKind::Verify;
    m_pendingReload = ReloadKind::None;
    m_loadInFlight = true;
    m_loader->startUpdate(m_loadGeneration, currentFilter(), m_rowModel.newCutoffEpochMs(), m_recentSinceMs,
                          m_rowModel.snapshot(), verify);
}

void Backend::updateRecentCutoff() {
    // Recently Added's window moves at midnight. Checked when the user comes back (focus,
    // R, picking the row) rather than on a timer: Chitra does nothing while idle.
    const qint64 since = recentlyAddedSinceMs(m_opts.today ? m_opts.today() : QDate::currentDate());
    if (since == m_recentSinceMs)
        return;
    m_recentSinceMs = since;
    // Recently Deleted counts days from today: its badges read deletedDaysLeft() again.
    if (m_activeView == QLatin1String("deleted"))
        emit catalogUpdated();
    // The Recently Added grid itself needs a new filter; elsewhere only its count changes.
    reloadCatalog(m_activeView == QLatin1String("recent") ? ReloadKind::Full : ReloadKind::Verify);
}

void Backend::onLoaderMessage(CatalogLoader::Message &&msg) {
    if (msg.kind == CatalogLoader::Message::Kind::Albums) {
        // Albums aren't tied to the view being loaded.
        if (!msg.error.isEmpty()) {
            appendDebugLog(QStringLiteral("Album list read failed: %1").arg(msg.error));
            return;
        }
        m_albumsRead = true;
        // The names of albums a search can find; their photos came with the catalog batches that told of them.
        const auto names = [](const QVector<AlbumInfo> &albums) {
            QStringList out;
            for (const AlbumInfo &album : albums)
                out << album.albumId + QLatin1Char('\n') + album.title;
            return out;
        };
        const QStringList before = names(m_albums);
        m_albums = std::move(msg.albums);
        dropDeletedAlbums(); // this read may have begun before the deletion
        if (m_info)
            m_info->albumsCounted();
        if (m_search && names(m_albums) != before)
            m_search->catalogChanged();
        ++m_coverLookup; // what is still being looked up is for the list before
        rebuildAlbumsLists();
        m_albumRemoval->recheck(); // the album it asks about may be gone
        if (m_waitingAlbumAdds > 0)
            emit albumWaitingChanged(); // the title of the album they wait for may have come or changed
        openNewAlbum();
        // Also for the first list: when the session came before it, covers weren't checked then.
        requestMissingAlbumCovers();
        return;
    }
    if (msg.generation != m_loadGeneration)
        return;
    if (msg.kind == CatalogLoader::Message::Kind::FirstPart || msg.kind == CatalogLoader::Message::Kind::Update)
        m_hasIndex = msg.hasIndex;
    switch (msg.kind) {
    case CatalogLoader::Message::Kind::FirstPart: {
        const SearchResultPtr committed = m_pendingSearch;
        if (m_pendingSearch)
            commitSearch();
        if (std::exchange(m_keepPlace, false) && !m_navPending.active) {
            const NavEntry here = captureNav();
            m_navPending.active = true;
            m_navPending.top = here.top;
            m_navPending.topInDay = here.topInDay;
            m_navPending.topIsHeader = here.topIsHeader;
            m_navPending.topOffset = here.topOffset;
            m_navPending.focus = here.focus;
            m_navPending.topYear = here.topYear;
            m_navPending.topMonth = here.topMonth;
        }
        m_snapshotComplete = msg.snapshot && msg.snapshot->fullyLoaded();
        replaceSnapshot(std::move(msg.snapshot));
        // A filter for the view finds its photos here: the first is the picture of its recent search.
        if (committed && !committed->hits && m_search && m_rowModel.loadedCount() > 0)
            m_search->viewFiltered(committed, m_rowModel.compositeKeyAt(0));
        applyCounts(msg.counts, true);
        reconcileFavoriteWrite();
        rebuildSummariesIfActive();
        m_awaitingFirstPart = false;
        emit viewLoadingChanged();
        if (m_navPending.active)
            resolveNavPending(m_snapshotComplete);
        else
            emit scrollToRowRequested(0);
        break;
    }
    case CatalogLoader::Message::Kind::Chunk: {
        m_rowModel.fillLoaded(msg.from, *msg.snapshot);
        if (m_selectAll) { // the new photos are selected too
            ++m_selectionRevision;
            emit selectionChanged();
        }
        // Focus moved onto a photo that hadn't loaded yet (End, a scrubber jump): it has a key now.
        // Tell the Info panel and the favorite/delete targets, which saw no photo then.
        if (!m_focused.isValid() && m_rowModel.isLoaded(m_focusedIndex)) {
            m_focused = m_rowModel.locatorAt(m_focusedIndex);
            emit focusChanged();
        }
        resolveNavPending(false);
        break;
    }
    case CatalogLoader::Message::Kind::LoadDone:
        m_loadInFlight = false;
        m_snapshotComplete = true;
        rebuildSummariesIfActive();
        resolveNavPending(true);
        if (!std::exchange(m_autoIndexStarted, true))
            updateAutoIndex(); // not before: nothing competes with the first photos on screen
        if (!msg.consistent)
            m_pendingReload = ReloadKind::Verify;
        reconcileFavoriteWrite();
        startNextReload();
        break;
    case CatalogLoader::Message::Kind::Update: {
        m_loadInFlight = false;
        if (msg.changed)
            m_rowModel.applyUpdate(std::move(msg.snapshot), msg.runs, msg.reset);
        else
            m_rowModel.adoptEquivalentSnapshot(std::move(msg.snapshot));
        if (msg.editedChanged) {
            // An edited_checksum change without a thumbnail or flag change still invalidates
            // display pixels cached or being read ahead for the old edit (#537).
            dropViewerReadAhead();
            if (m_imageProvider)
                m_imageProvider->releaseDisplayCache();
            if (m_viewerOpen)
                scheduleViewerContentProbe();
        }
        applyCounts(msg.counts, msg.changed);
        reconcileFavoriteWrite();
        if (msg.changed) {
            forgetLooks();
            rebuildSummariesIfActive();
        }
        startNextReload();
        break;
    }
    case CatalogLoader::Message::Kind::Albums: // handled above
        break;
    case CatalogLoader::Message::Kind::Failed:
        m_loadInFlight = false;
        if (std::exchange(m_pendingSearch, nullptr)) {
            cancelSearch();
            reloadCatalog(ReloadKind::Full); // its read stopped the one of the grid that is still there
            m_keepPlace = true;
        }
        if (std::exchange(m_awaitingFirstPart, false))
            emit viewLoadingChanged();
        appendDebugLog(QStringLiteral("Catalog read failed: %1").arg(msg.error));
        if (m_favoriteAcknowledged)
            clearFavoriteWrite();
        break;
    }
}

void Backend::applyCounts(const CatalogCounts &counts, bool assetsChanged) {
    m_countsLoaded = true;
    m_counts = counts;
    const bool countsChanged = (counts.all != m_allCount) || (counts.wholeLibrary != m_wholeLibraryCount)
        || (counts.favorites != m_favoritesCount)
        || (counts.geo != m_geoCount)
        || (counts.mediaKinds != m_mediaKindCounts)
        || (counts.recent != m_recentCount) || (counts.edited != m_editedCount)
        || (counts.people != m_namedPeople)
        || (counts.deleted != m_deletedCount) || (counts.deletedExpiry != m_deletedExpiry);
    // Changed by another program than sync, or by sync if Search wasn't told yet: once for each batch.
    if (countsChanged && m_search && !m_searchToldOfBatch)
        m_search->catalogChanged();
    m_searchToldOfBatch = false;
    m_allCount = counts.all;
    m_wholeLibraryCount = counts.wholeLibrary;
    if (std::exchange(m_hasSharedLibrary, counts.hasSharedLibrary) != counts.hasSharedLibrary)
        emit libraryChanged();
    m_favoritesCount = counts.favorites;
    m_geoCount = counts.geo;
    m_mediaKindCounts = counts.mediaKinds;
    m_recentCount = counts.recent;
    m_editedCount = counts.edited;
    m_deletedCount = counts.deleted;
    m_deletedExpiry = counts.deletedExpiry;
    if (counts.people != m_namedPeople) {
        m_namedPeople = counts.people;
        if (m_search)
            m_search->setNamed(m_namedPeople);
        forgetInfo();
        if (m_people) {
            m_people->setNamed(m_namedPeople);
            if (m_activeView == QLatin1String("people") || m_people->isOpening())
                m_people->refresh();
        }
    }
    // A read started before the cutoff moved still counts photos that were seen since.
    const int newPhotos = counts.newestAddedMs > m_rowModel.newCutoffEpochMs() ? counts.newSince : 0;
    if (newPhotos != m_newPhotoCount || counts.newestAddedMs != m_newestAddedMs) {
        m_newPhotoCount = newPhotos;
        m_newestAddedMs = counts.newestAddedMs;
        emit newPhotosChanged();
    }

    rebuildSourcesList(counts.sources);
    const QString prevViewerKey = m_viewerReplacedKey.isEmpty() ? m_viewer.key : std::exchange(m_viewerReplacedKey, {});
    const bool prevViewerOpen = m_viewerOpen;
    const RemapResult remap = remapKeysAfterReload(assetsChanged);

    if (prevViewerOpen && assetsChanged)
        dropViewerReadAhead(); // the neighbours may have changed
    if (prevViewerOpen && m_viewerOpen && m_viewer.key != prevViewerKey)
        noteViewerPhoto(false);
    else if (prevViewerOpen && !m_viewerOpen) {
        resetViewerZoomFetch();
        endSlideshow();
    }

    if (prevViewerOpen && (!m_viewerOpen || m_viewer.key != prevViewerKey))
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
    if (remap.reopenViewerIndex >= 0 && !m_viewerOpen && m_rowModel.isLoaded(remap.reopenViewerIndex))
        openViewerAt(remap.reopenViewerIndex);
}

int Backend::findPendingUploadTarget(const QString &targetKey, const AssetLocator &hint) const {
    if (targetKey.isEmpty())
        return -1;
    // Reuse the placeholder's date/capture hint for O(log N) binary search before falling back
    // to a scan when iCloud reports a different capture date.
    return m_rowModel.findAsset(AssetLocator{targetKey, hint.localDay, hint.captureEpochMs}, true);
}

void Backend::noteExplicitSelectionEdit(const QString &key) {
    if (m_pendingUploadSelections.isEmpty())
        return;
    if (!key.isEmpty())
        m_explicitSelectionEdits.insert(key);
    for (auto &e : m_pendingUploadSelections)
        e.anchor = false;
}

void Backend::clearPendingUploadSelections() {
    m_pendingUploadSelections.clear();
    m_explicitSelectionEdits.clear();
}

Backend::RemapResult Backend::remapKeysAfterReload(bool assetsChanged) {
    RemapResult res;
    const int oldFocusedIndex = m_focusedIndex;
    const AssetLocator oldFocused = m_focused;
    const QString oldFocusedKey = m_focused.key;
    const bool oldFocusPicked = m_focusPicked;
    const bool oldViewerOpen = m_viewerOpen;
    const int oldViewerIndex = m_viewerIndex;
    const AssetLocator oldViewer = m_viewer;
    const QString oldViewerKey = m_viewer.key;
    const AssetLocator oldAnchor = m_lastSelectedAnchor;
    const QString oldAnchorKey = m_lastSelectedAnchor.key;

    QSet<QString> retiredTerminalKeys;
    const auto isTrackableUpload = [&](const QString &key) {
        if (!key.startsWith(QLatin1String("upload|u")))
            return false;
        if (m_terminalUploadKeys.contains(key)) {
            retiredTerminalKeys.insert(key);
            return false;
        }
        return true;
    };
    const auto retireTerminals = [&] {
        for (const QString &key : std::as_const(retiredTerminalKeys))
            m_terminalUploadKeys.remove(key);
    };
    const auto rememberPendingSelection = [&](const QString &uploadKey, const AssetLocator &hint,
                                              bool hasKey, bool excluded, bool anchor) {
        for (auto &e : m_pendingUploadSelections) {
            if (e.uploadKey == uploadKey) {
                if (hasKey) {
                    e.hasKey = true;
                    e.excluded = excluded;
                }
                e.anchor = e.anchor || anchor;
                return;
            }
        }
        m_pendingUploadSelections.push_back({uploadKey, {}, hint, hasKey, excluded, anchor});
    };

    const int n = m_rowModel.totalAssets();
    if (n == 0) {
        if (isTrackableUpload(oldFocusedKey) && !m_pendingUploadFocus.active())
            m_pendingUploadFocus = {oldFocusedKey, {}, oldFocused, oldFocusPicked};
        if (oldViewerOpen && m_mapViewerAssets.isEmpty()) {
            if (m_pendingUploadViewer.active())
                m_pendingUploadViewer.reopen = true;
            else if (isTrackableUpload(oldViewerKey))
                m_pendingUploadViewer = {oldViewerKey, {}, oldViewer, true};
        }
        for (auto it = m_selectedKeys.cbegin(); it != m_selectedKeys.cend(); ++it) {
            if (isTrackableUpload(it.key()))
                rememberPendingSelection(it.key(), it.value(), true, m_selectAll, it.key() == oldAnchorKey);
        }
        if (isTrackableUpload(oldAnchorKey))
            rememberPendingSelection(oldAnchorKey, oldAnchor, false, m_selectAll, true);
        retireTerminals();
        m_focusedIndex = -1;
        m_focused = {};
        m_focusPicked = false;
        if (!m_selectedKeys.isEmpty() || m_selectAll) {
            m_selectedKeys.clear();
            m_selectAll = false;
            m_lastSelectedAnchor = {};
            ++m_selectionRevision;
            res.selectionChanged = true;
        }
        if (m_viewerOpen && m_mapViewerAssets.isEmpty()) {
            m_viewerOpen = false;
            m_viewerIndex = -1;
            m_viewer = {};
            // As closeViewer() does: its decoded images are tens of MB each.
            dropViewerReadAhead();
            if (m_imageProvider)
                m_imageProvider->releaseDisplayCache();
        }
        res.focusChanged = (m_focusedIndex != oldFocusedIndex || m_focused.key != oldFocusedKey);
        res.viewerChanged = (m_viewerOpen != oldViewerOpen || m_viewerIndex != oldViewerIndex || m_viewer.key != oldViewerKey);
        return res;
    }

    // Remap focus by key (binary search from where it was) so it never drifts when new photos
    // arrive above it.
    const int focusedIdx = m_focused.isValid() ? m_rowModel.findAsset(m_focused) : -1;
    if (focusedIdx >= 0) {
        m_focusedIndex = focusedIdx;
        if (m_pendingUploadFocus.active() && m_focused.key == m_pendingUploadFocus.targetKey)
            m_pendingUploadFocus = {};
    } else {
        m_focusedIndex = (m_focusedIndex < 0) ? 0 : qBound(0, m_focusedIndex, n - 1);
    }
    if (focusedIdx < 0 && m_focused.isValid())
        m_focusPicked = false; // its photo is gone: this is the next one
    m_focused = m_rowModel.locatorAt(m_focusedIndex);
    if (focusedIdx < 0 && isTrackableUpload(oldFocusedKey) && !m_pendingUploadFocus.active())
        m_pendingUploadFocus = {oldFocusedKey, {}, oldFocused, oldFocusPicked};
    if (m_pendingUploadFocus.active() && !m_pendingUploadFocus.targetKey.isEmpty()) {
        const int targetIdx = findPendingUploadTarget(m_pendingUploadFocus.targetKey, m_pendingUploadFocus.hint);
        if (targetIdx >= 0) {
            m_focusedIndex = targetIdx;
            m_focused = m_rowModel.locatorAt(targetIdx);
            m_focusPicked = m_pendingUploadFocus.picked;
            m_pendingUploadFocus = {};
        }
    }
    res.focusChanged = (m_focusedIndex != oldFocusedIndex || m_focused.key != oldFocusedKey);

    // Remap the viewer by key so the open photo never jumps to a different photo mid-sync.
    // When viewing photos opened from the Map, keep m_mapViewerAssets independent of the grid.
    if (m_viewerOpen && m_mapViewerAssets.isEmpty()) {
        const int idx = m_viewer.isValid() ? m_rowModel.findAsset(m_viewer) : -1;
        m_viewerIndex = (idx >= 0) ? idx : qBound(0, m_viewerIndex, n - 1);
        m_viewer = m_rowModel.locatorAt(m_viewerIndex);
        if (idx >= 0 && m_pendingUploadViewer.active() && m_viewer.key == m_pendingUploadViewer.targetKey)
            m_pendingUploadViewer = {};
        else if (idx < 0 && isTrackableUpload(oldViewerKey) && !m_pendingUploadViewer.active())
            m_pendingUploadViewer = {oldViewerKey, {}, oldViewer, false};
    }
    if (m_pendingUploadViewer.active() && !m_pendingUploadViewer.targetKey.isEmpty()) {
        const int targetIdx = findPendingUploadTarget(m_pendingUploadViewer.targetKey, m_pendingUploadViewer.hint);
        if (targetIdx >= 0) {
            if (m_viewerOpen && m_mapViewerAssets.isEmpty()) {
                m_viewerIndex = targetIdx;
                m_viewer = m_rowModel.locatorAt(targetIdx);
                m_pendingUploadViewer = {};
            } else if (m_pendingUploadViewer.reopen && !m_viewerOpen) {
                res.reopenViewerIndex = targetIdx;
                m_pendingUploadViewer = {};
            }
        }
    }
    res.viewerChanged = (m_viewerOpen != oldViewerOpen
                         || m_viewerIndex != oldViewerIndex
                         || m_viewer.key != oldViewerKey
                         || (m_viewerOpen && m_mapViewerAssets.isEmpty() && assetsChanged));

    // Prune selected (or, after Select All, deselected) photos that left the view; refresh
    // where the others now sit.
    bool pruned = false;
    if (assetsChanged) {
        for (auto it = m_selectedKeys.begin(); it != m_selectedKeys.end();) {
            const int idx = m_rowModel.findAsset(it.value());
            if (idx < 0) {
                if (isTrackableUpload(it.key()))
                    rememberPendingSelection(it.key(), it.value(), true, m_selectAll, it.key() == oldAnchorKey);
                it = m_selectedKeys.erase(it);
                pruned = true;
            } else {
                it.value() = m_rowModel.locatorAt(idx);
                ++it;
            }
        }
    }
    retireTerminals();
    if (!m_pendingUploadSelections.isEmpty()) {
        for (auto it = m_pendingUploadSelections.begin(); it != m_pendingUploadSelections.end();) {
            if (it->targetKey.isEmpty()) {
                ++it;
                continue;
            }
            if (m_explicitSelectionEdits.contains(it->targetKey)) {
                it = m_pendingUploadSelections.erase(it);
                continue;
            }
            const int targetIdx = findPendingUploadTarget(it->targetKey, it->hint);
            if (targetIdx < 0) {
                ++it;
                continue;
            }
            const AssetLocator toLoc = m_rowModel.locatorAt(targetIdx);
            if (it->hasKey && it->excluded == m_selectAll && !m_selectedKeys.contains(it->targetKey)) {
                m_selectedKeys.insert(it->targetKey, toLoc);
                pruned = true;
            }
            if (it->anchor && (m_lastSelectedAnchor.key == it->uploadKey || !m_lastSelectedAnchor.isValid()))
                m_lastSelectedAnchor = toLoc;
            it = m_pendingUploadSelections.erase(it);
        }
        if (m_pendingUploadSelections.isEmpty())
            m_explicitSelectionEdits.clear();
    }
    const bool hadSelection = !m_selectedKeys.isEmpty() || m_selectAll;
    if (assetsChanged)
        dropEmptySelectAll(); // the photos left over may all be ones taken out of a Select All
    if (pruned || (assetsChanged && hadSelection)) {
        ++m_selectionRevision;
        res.selectionChanged = true;
    }
    return res;
}

void Backend::rebuildSourcesList(const QVector<SourceInfo> &sources) {
    QVariantList list;
    for (const SourceInfo &s : sources) {
        // Files waiting to upload are placeholders in the library, not a place to browse.
        if (s.kind == QLatin1String("upload"))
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

void Backend::setAlbumSortOrder(const QString &order) {
    const QString normalized = normalizeAlbumSortOrder(order);
    if (m_albumSortOrder == normalized)
        return;
    m_albumSortOrder = normalized;
    m_settings->setValue(QStringLiteral("albums/sort_order"), m_albumSortOrder);
    rebuildAlbumsLists();
    emit albumSortOrderChanged();
}

void Backend::requestMissingAlbumCovers() {
    if (!m_icloudSource || !m_icloudSource->isRunning() || m_authState != QLatin1String("authenticated"))
        return;
    QList<QPair<QString, QString>> covers;
    for (const AlbumInfo &a : std::as_const(m_albums)) {
        if (a.kind == QLatin1String("folder") || a.coverAssetId.isEmpty())
            continue;
        if (a.sourceId != QLatin1String("icloud") && a.sourceId != QLatin1String("icloud_shared"))
            continue;
        covers.push_back({a.sourceId, a.coverAssetId});
    }
    requestMissingThumbs(m_ioPool, m_coverLookup, std::move(covers), false);
}

// Each photo costs a catalog query and a file check.
void Backend::requestMissingThumbs(QThreadPool &pool, std::atomic<int> &latest,
                                   QList<QPair<QString, QString>> photos, bool highPriority) {
    const int lookup = ++latest;
    if (photos.isEmpty())
        return;
    // ~Backend waits for both pools before anything used here goes, and drops what they posted.
    pool.start([this, &latest, lookup, photos = std::move(photos), highPriority] {
        QStringList missing;
        for (const auto &[sourceId, assetId] : photos) {
            if (m_stopping.load() || latest.load() != lookup)
                return;
            if (missing.contains(assetId))
                continue;
            const auto asset = m_db.getAsset(sourceId, assetId);
            if (!asset)
                continue;
            if (m_cache.lookupPath(asset->thumbChecksum.isEmpty() ? asset->compositeKey() : asset->thumbChecksum,
                                   CacheTier::Thumb, false).isEmpty())
                missing.push_back(assetId);
        }
        if (!missing.isEmpty())
            QMetaObject::invokeMethod(this, [this, &latest, lookup, missing, highPriority] {
                // The session may have gone too while they were looked up.
                if (latest.load() == lookup && m_icloudSource && m_icloudSource->isRunning()
                    && m_authState == QLatin1String("authenticated"))
                    m_icloudSource->requestAssets(missing, CacheTier::Thumb, highPriority);
            }, Qt::QueuedConnection);
    });
}

void Backend::rebuildAlbumsLists() {
    const QVector<AlbumInfo> &all = m_albums;

    QHash<QString, AlbumInfo> userById;
    QHash<QString, QVector<QString>> childrenByParent;
    QVector<QString> userOrder;
    QVector<AlbumInfo> sharedInfos;

    auto makeCoverUrl = [](const QString &sourceId, const QString &coverAssetId) -> QString {
        if (coverAssetId.isEmpty())
            return QString();
        const QString key = sourceId + QLatin1Char('|') + coverAssetId;
        const QString encoded = QString::fromUtf8(QUrl::toPercentEncoding(key));
        return QStringLiteral("image://chitra/thumb/") + encoded;
    };

    for (const AlbumInfo &a : all) {
        if (a.kind == QLatin1String("shared") || a.sourceId == QLatin1String("icloud_shared")) {
            sharedInfos.push_back(a);
            if (m_activeView == QLatin1String("album")
                && m_activeAlbumSourceId == a.sourceId && m_activeAlbumId == a.albumId
                && m_activeAlbumTitle != a.title) {
                m_activeAlbumTitle = a.title;
                emit viewChanged();
            }
        } else {
            userById.insert(a.albumId, a);
            userOrder.push_back(a.albumId);
            if (m_activeView == QLatin1String("album")
                && m_activeAlbumSourceId == a.sourceId && m_activeAlbumId == a.albumId
                && m_activeAlbumTitle != a.title) {
                m_activeAlbumTitle = a.title;
                emit viewChanged();
            }
        }
    }

    struct SortMetrics {
        int count = 0;
        qint64 lastUpdated = 0;
        qint64 remoteUpdated = 0;
        int position = 0;
        QString title;
        QString albumId;
    };

    const QString sortMode = m_albumSortOrder;
    auto lessThan = [&sortMode](const SortMetrics &lhs, const SortMetrics &rhs) -> bool {
        const int cmpTitle = QString::compare(lhs.title, rhs.title, Qt::CaseInsensitive);
        if (sortMode == QLatin1String("count")) {
            if (lhs.count != rhs.count)
                return lhs.count > rhs.count;
            if (lhs.lastUpdated != rhs.lastUpdated)
                return lhs.lastUpdated > rhs.lastUpdated;
            if (cmpTitle != 0)
                return cmpTitle < 0;
            return lhs.albumId < rhs.albumId;
        }
        if (sortMode == QLatin1String("name_asc")) {
            if (cmpTitle != 0)
                return cmpTitle < 0;
            return lhs.albumId < rhs.albumId;
        }
        if (sortMode == QLatin1String("name_desc")) {
            if (cmpTitle != 0)
                return cmpTitle > 0;
            return lhs.albumId < rhs.albumId;
        }
        if (sortMode == QLatin1String("custom")) {
            if (lhs.position != rhs.position)
                return lhs.position < rhs.position;
            if (cmpTitle != 0)
                return cmpTitle < 0;
            return lhs.albumId < rhs.albumId;
        }
        // Default ("recent"): chronologically last updated, populated albums before empty ones.
        const bool lhsPop = lhs.count > 0;
        const bool rhsPop = rhs.count > 0;
        if (lhsPop != rhsPop)
            return lhsPop;
        if (lhs.lastUpdated != rhs.lastUpdated)
            return lhs.lastUpdated > rhs.lastUpdated;
        if (lhs.remoteUpdated != rhs.remoteUpdated)
            return lhs.remoteUpdated > rhs.remoteUpdated;
        if (cmpTitle != 0)
            return cmpTitle < 0;
        return lhs.albumId < rhs.albumId;
    };

    std::sort(sharedInfos.begin(), sharedInfos.end(), [&lessThan](const AlbumInfo &a, const AlbumInfo &b) {
        return lessThan(
            SortMetrics{a.itemCount, a.lastUpdatedEpochMs, a.remoteUpdatedEpochMs, a.position, a.title, a.albumId},
            SortMetrics{b.itemCount, b.lastUpdatedEpochMs, b.remoteUpdatedEpochMs, b.position, b.title, b.albumId});
    });

    QVector<AlbumRow> sharedList;
    m_postableAlbums.clear();
    sharedList.reserve(sharedInfos.size());
    for (const AlbumInfo &a : sharedInfos) {
        AlbumRow row;
        row.sourceId = a.sourceId;
        row.albumId = a.albumId;
        row.kind = QStringLiteral("shared");
        row.title = a.title;
        row.itemCount = a.itemCount;
        row.lastUpdatedEpochMs = a.lastUpdatedEpochMs;
        if (!a.coverAssetId.isEmpty())
            row.coverKey = a.sourceId + QLatin1Char('|') + a.coverAssetId;
        row.coverUrl = makeCoverUrl(a.sourceId, a.coverAssetId);
        row.canPost = a.canPost;
        if (a.canPost)
            m_postableAlbums.push_back(row);
        sharedList.push_back(std::move(row));
    }

    QVector<QString> roots;
    for (const QString &id : userOrder) {
        const AlbumInfo &a = userById[id];
        if (!a.parentId.isEmpty() && userById.contains(a.parentId) && a.parentId != a.albumId)
            childrenByParent[a.parentId].push_back(id);
        else
            roots.push_back(id);
    }

    // Aggregate folder metrics (sum of child counts, max of child activity timestamps)
    // so folders sort naturally alongside top-level albums under every sort mode.
    QHash<QString, SortMetrics> userMetrics;
    QSet<QString> computing;
    std::function<SortMetrics(const QString &, int)> computeMetrics = [&](const QString &id, int depth) -> SortMetrics {
        if (userMetrics.contains(id))
            return userMetrics.value(id);
        const AlbumInfo &a = userById[id];
        SortMetrics m{a.itemCount, a.lastUpdatedEpochMs, a.remoteUpdatedEpochMs, a.position, a.title, a.albumId};
        if (a.kind == QLatin1String("folder") && depth <= 16 && !computing.contains(id)) {
            computing.insert(id);
            for (const QString &childId : childrenByParent.value(id)) {
                const SortMetrics cm = computeMetrics(childId, depth + 1);
                m.count += cm.count;
                m.lastUpdated = qMax(m.lastUpdated, cm.lastUpdated);
                m.remoteUpdated = qMax(m.remoteUpdated, cm.remoteUpdated);
            }
            computing.remove(id);
        }
        userMetrics.insert(id, m);
        return m;
    };
    for (const QString &id : userOrder)
        computeMetrics(id, 0);

    auto sortIdList = [&userMetrics, &lessThan](QVector<QString> &ids) {
        std::sort(ids.begin(), ids.end(), [&userMetrics, &lessThan](const QString &lhs, const QString &rhs) {
            return lessThan(userMetrics.value(lhs), userMetrics.value(rhs));
        });
    };
    sortIdList(roots);
    for (auto it = childrenByParent.begin(); it != childrenByParent.end(); ++it)
        sortIdList(it.value());

    QVector<AlbumRow> userList;
    m_ownAlbums.clear();
    QSet<QString> visited;
    // shown: in the sidebar, not inside a closed folder.
    std::function<void(const QString &, int, bool)> visit = [&](const QString &id, int depth, bool shown) {
        if (visited.contains(id) || depth > 16)
            return;
        visited.insert(id);
        const AlbumInfo &a = userById[id];
        const QVector<QString> &kids = childrenByParent[id];
        const bool isFolder = (a.kind == QLatin1String("folder"));
        const bool expanded = isFolder && !m_collapsedFolders.contains(id);
        AlbumRow row;
        row.sourceId = a.sourceId;
        row.albumId = a.albumId;
        row.kind = a.kind;
        row.title = a.title;
        row.parentId = a.parentId;
        row.depth = depth;
        row.itemCount = a.itemCount;
        row.lastUpdatedEpochMs = a.lastUpdatedEpochMs;
        if (!a.coverAssetId.isEmpty())
            row.coverKey = a.sourceId + QLatin1Char('|') + a.coverAssetId;
        row.coverUrl = makeCoverUrl(a.sourceId, a.coverAssetId);
        row.expanded = expanded;
        row.hasChildren = !kids.isEmpty();
        if (a.kind == QLatin1String("album") && a.sourceId == QLatin1String("icloud"))
            m_ownAlbums.push_back(row);
        if (shown)
            userList.push_back(std::move(row));
        for (const QString &childId : kids)
            visit(childId, depth + 1, shown && (!isFolder || expanded));
    };
    for (const QString &rootId : roots)
        visit(rootId, 0, true);

    m_userAlbums.setRows(userList);
    m_sharedAlbums.setRows(sharedList);
}

void Backend::openNewAlbum() {
    if (m_albumToOpen.isEmpty() || !std::any_of(m_ownAlbums.cbegin(), m_ownAlbums.cend(), [this](const AlbumRow &a) {
            return a.albumId == m_albumToOpen;
        }))
        return;
    const QString albumId = std::exchange(m_albumToOpen, {});
    if (!m_viewerOpen)
        openAlbum(QStringLiteral("icloud"), albumId);
}

std::optional<LightAsset> Backend::currentViewerLightAsset() const {
    if (!m_viewerOpen || m_viewerIndex < 0)
        return std::nullopt;
    if (!m_mapViewerAssets.isEmpty()) {
        if (m_viewerIndex < m_mapViewerAssets.size())
            return m_mapViewerAssets.at(m_viewerIndex);
        return std::nullopt;
    }
    if (!m_rowModel.isLoaded(m_viewerIndex))
        return std::nullopt;
    return m_rowModel.assetDetail(m_viewerIndex);
}

void Backend::scheduleInfoUpdate() {
    if (m_infoUpdatePending)
        return;
    m_infoUpdatePending = true;
    QMetaObject::invokeMethod(
        this,
        [this] {
            m_infoUpdatePending = false;
            updateInfoSubject();
        },
        Qt::QueuedConnection);
}

void Backend::forgetInfo(bool summary) {
    if (!m_info)
        return;
    m_info->forget(summary);
    if (summary)
        m_infoSelectionRevision = -1;
    scheduleInfoUpdate();
}

void Backend::updateInfoSubject() {
    if (!m_info || m_reformattingDates)
        return;
    const int summarised = std::exchange(m_infoSelectionRevision, -1);
    auto loadedAt = [this](int idx) -> std::optional<LightAsset> {
        if (idx < 0)
            return std::nullopt;
        if (!m_mapViewerAssets.isEmpty() && m_viewerOpen)
            return idx < m_mapViewerAssets.size() ? std::optional<LightAsset>(m_mapViewerAssets.at(idx)) : std::nullopt;
        if (idx >= m_rowModel.totalAssets() || !m_rowModel.isLoaded(idx))
            return std::nullopt;
        return m_rowModel.assetDetail(idx);
    };
    auto describe = [&](int idx) {
        const auto asset = loadedAt(idx);
        if (!asset) {
            m_info->clearSubject();
            return;
        }
        QVector<LightAsset> neighbours;
        for (int n : {idx + 1, idx - 1})
            if (const auto a = loadedAt(n))
                neighbours.push_back(*a);
        m_info->setSubject(*asset, neighbours, true);
    };

    // The viewer header always shows the place; the grid needs details only with the drawer open.
    if (m_viewerOpen) {
        describe(m_viewerIndex);
        return;
    }
    if (!m_info->isOpen() || m_activeView == QLatin1String("map")) {
        m_info->clearSubject();
        return;
    }
    if (selectedCount() > 1) {
        // Moving the focus doesn't change the selection: don't rebuild a summary of 300k photos.
        m_infoSelectionRevision = m_selectionRevision;
        if (summarised == m_selectionRevision)
            return;
        const QList<int> indices = selectedIndices();
        GridPhotos photos;
        photos.text = m_rowModel.snapshot()->text;
        photos.items.reserve(indices.size());
        for (int idx : indices)
            photos.items.push_back(m_rowModel.assetRef(idx));
        m_info->setSelection(photos);
        return;
    }
    // One selected photo is the subject wherever the focus is: Select Day on a day of one
    // photo, or taking photos out again, leaves the focus on a photo that isn't selected.
    if (selectedCount() == 1) {
        // After Select All the keys are the photos taken out, and the one left is found by
        // elimination: once per selection, not on every move of the focus.
        if (m_selectAll && m_infoSoleRevision != m_selectionRevision) {
            const QList<int> left = selectedIndices();
            m_infoSole = left.size() == 1 ? m_rowModel.locatorAt(left.first()) : AssetLocator{};
            m_infoSoleRevision = m_selectionRevision;
        }
        const int sole = m_rowModel.findAsset(m_selectAll ? m_infoSole : *m_selectedKeys.cbegin());
        if (sole >= 0 && m_rowModel.isLoaded(sole)) {
            describe(sole);
            return;
        }
    }
    describe(m_focusedIndex);
}

namespace {
QString viewerImageUrl(const LightAsset &a, const QString &tier) {
    const QString encodedKey = QString::fromUtf8(QUrl::toPercentEncoding(a.compositeKey()));
    const QString revPart = a.thumbChecksum.isEmpty()
        ? QStringLiteral("0")
        : QString::fromUtf8(QUrl::toPercentEncoding(tier == QLatin1String("thumb") ? a.thumbChecksum
                                                                                   : a.thumbChecksum.left(16)));
    return QStringLiteral("image://chitra/%1/%2?r=%3").arg(tier, encodedKey, revPart);
}
} // namespace

QVariantMap Backend::lightAssetToViewerMap(const LightAsset &a) {
    const QString key = a.compositeKey();
    const QString thumbUrl = viewerImageUrl(a, QStringLiteral("thumb"));
    const QString displayUrl = viewerImageUrl(a, QStringLiteral("display"));
    const QDateTime dt = captureTime(a.captureEpochMs, a.tzOffsetSec);
    return QVariantMap{
        {QStringLiteral("flatIndex"), -1},
        {QStringLiteral("sourceId"), a.sourceId},
        {QStringLiteral("assetId"), a.assetId},
        {QStringLiteral("compositeKey"), key},
        {QStringLiteral("filename"), a.filename},
        {QStringLiteral("localDay"), a.localDay},
        {QStringLiteral("width"), a.width},
        {QStringLiteral("height"), a.height},
        {QStringLiteral("isFavorite"), a.isFavorite()},
        {QStringLiteral("isVideo"), a.isVideo()},
        {QStringLiteral("isLivePhoto"), a.isLivePhoto()},
        {QStringLiteral("isEdited"), a.isEdited()},
        {QStringLiteral("isShared"), a.isShared()},
        {QStringLiteral("isNew"), false},
        {QStringLiteral("thumbUrl"), thumbUrl},
        {QStringLiteral("displayUrl"), displayUrl},
        {QStringLiteral("dateText"), QLocale().toString(dt, QLocale::ShortFormat)},
    };
}

QVariantMap Backend::viewerAsset() const {
    if (!m_viewerOpen || m_viewerIndex < 0)
        return {};
    if (!m_mapViewerAssets.isEmpty()) {
        if (m_viewerIndex >= m_mapViewerAssets.size())
            return {};
        QVariantMap result = lightAssetToViewerMap(m_mapViewerAssets.at(m_viewerIndex));
        result.insert(QStringLiteral("isFavorite"), m_rowModel.favoriteValue(
            result.value(QStringLiteral("compositeKey")).toString(), result.value(QStringLiteral("isFavorite")).toBool()));
        return result;
    }
    if (m_viewerIndex >= m_rowModel.totalAssets())
        return {};
    return m_rowModel.assetAt(m_viewerIndex);
}

const Backend::SelectionWrite &Backend::selectionWrite() const {
    if (m_selectionWrite.revision == m_selectionRevision)
        return m_selectionWrite;
    m_selectionWrite = {};
    m_selectionWrite.revision = m_selectionRevision;
    if (selectedCount() > kMaxAssetWrite) // known from the count: never walks a whole library
        return m_selectionWrite;
    for (int idx : selectedIndices()) {
        const GridPhoto asset = m_rowModel.assetRef(idx);
        const bool post = asset.source() == std::string_view("icloud_shared");
        if (!post && asset.source() != std::string_view("icloud")) // files still uploading
            continue;
        const AssetLocator locator = m_rowModel.locatorAt(idx);
        if (post) {
            m_selectionWrite.posts.push_back(locator);
            continue;
        }
        m_selectionWrite.assets.push_back(locator);
        if (!m_rowModel.favoriteValue(locator.key, asset.isFavorite()))
            m_selectionWrite.notFavorite.push_back(locator);
    }
    return m_selectionWrite;
}

QVariantMap Backend::writeTarget(bool capable, bool posts) const {
    const bool ofSelection = !m_viewerOpen && selectedCount() > 0;
    QVariantMap asset;
    int count = 0;
    bool here = m_activeView != QLatin1String("deleted"); // read-only: iCloud refuses changes to a deleted record
    if (ofSelection) {
        const SelectionWrite &photos = selectionWrite();
        const QVector<AssetLocator> &assets = posts ? photos.posts : photos.assets;
        count = int(assets.size());
        if (count > 0) {
            asset = m_rowModel.assetAt(m_rowModel.findAsset(assets.first()));
            asset.insert(QStringLiteral("isFavorite"), photos.notFavorite.isEmpty());
        }
        // Posts of Shared Albums take no other change, whether opened as an album or from Sources.
        here = here && (posts || (m_activeSourceId != QLatin1String("icloud_shared") && !sharedAlbumOpen()));
    } else {
        // Years and Months show cards: the photo last focused in the grid isn't on screen, so
        // nothing is done to it (#604).
        const QString granularity = gridGranularity();
        const bool cards = granularity == QLatin1String("years") || granularity == QLatin1String("months");
        if (m_viewerOpen)
            asset = viewerAsset();
        else if (!cards)
            asset = m_rowModel.assetAt(m_focusedIndex);
        here = here && asset.value(QStringLiteral("sourceId")).toString()
                == (posts ? QLatin1String("icloud_shared") : QLatin1String("icloud"))
            && !asset.value(QStringLiteral("assetId")).toString().isEmpty();
        count = here ? 1 : 0;
    }
    const bool available = m_icloudWrites && capable && here && (m_viewerOpen || m_activeView != QLatin1String("map"));
    asset.insert(QStringLiteral("available"), available);
    asset.insert(QStringLiteral("enabled"), available && count > 0 && m_favoriteAssets.isEmpty() && m_deleteKeys.isEmpty()
                                              && !removingFromAlbum());
    asset.insert(QStringLiteral("count"), count);
    asset.insert(QStringLiteral("tooMany"), ofSelection && selectedCount() > kMaxAssetWrite);
    asset.insert(QStringLiteral("limit"), kMaxAssetWrite);
    return asset;
}

QVariantMap Backend::favoriteTarget() const {
    QVariantMap asset = writeTarget(canFavorite());
    asset.insert(QStringLiteral("pending"), m_favoriteAssets.contains(asset.value(QStringLiteral("compositeKey")).toString()));
    return asset;
}

void Backend::toggleFavorite() {
    const QVariantMap target = favoriteTarget();
    if (!target.value(QStringLiteral("enabled")).toBool() || !m_icloudSource)
        return;
    const bool favorite = !target.value(QStringLiteral("isFavorite")).toBool();
    const bool ofSelection = !m_viewerOpen && selectedCount() > 0;
    // Of a mixed selection, only those that aren't favorites yet.
    const QVector<AssetLocator> assets = !ofSelection ? QVector<AssetLocator>{m_viewerOpen ? m_viewer : m_focused}
                                         : favorite   ? selectionWrite().notFavorite
                                                      : selectionWrite().assets;
    if (!m_icloudSource->setFavorite(assetIds(assets), favorite))
        return;
    m_writeSkipped = ofSelection ? selectedCount() - int(selectionWrite().assets.size()) : 0;
    for (const AssetLocator &asset : assets)
        m_favoriteAssets.insert(asset.key, asset);
    m_favoriteValue = favorite;
    m_favoriteAcknowledged = false;
    m_favoriteSelection = ofSelection ? m_selectionRevision : -1;
    favoriteWriteChanged();
}

// Shows m_favoriteAssets as m_favoriteValue, and every other photo as the catalog has it.
void Backend::favoriteWriteChanged() {
    const QList<QString> keys = m_favoriteAssets.keys();
    m_rowModel.setFavoriteOverrides(QSet<QString>(keys.cbegin(), keys.cend()), m_favoriteValue);
    m_selectionWrite.revision = -1;
    emit viewerChanged();
    emit favoriteChanged();
    emit deleteChanged();
}

void Backend::clearFavoriteWrite() {
    m_favoriteAssets.clear();
    m_favoriteAcknowledged = false;
    favoriteWriteChanged();
}

void Backend::reconcileFavoriteWrite() {
    if (m_favoriteAssets.isEmpty() || !m_favoriteAcknowledged)
        return;
    for (const AssetLocator &asset : std::as_const(m_favoriteAssets)) {
        const int i = m_rowModel.findAsset(asset, m_favoriteAssets.size() == 1);
        if (i >= 0 ? m_rowModel.assetRef(i).isFavorite() != m_favoriteValue : !m_snapshotComplete)
            return;
    }
    clearFavoriteWrite();
}

QVariantMap Backend::deleteTarget() const {
    QVariantMap asset = writeTarget(canDelete());
    asset.insert(QStringLiteral("pending"), m_deleteKeys.contains(asset.value(QStringLiteral("compositeKey")).toString()));
    return asset;
}

QVariantMap Backend::removalTarget() const {
    const bool shared = sharedAlbumOpen();
    if (albumShown().isEmpty()) // nothing to look up while the focus moves through other views
        return {{QStringLiteral("available"), false}, {QStringLiteral("enabled"), false},
                {QStringLiteral("shared"), false}, {QStringLiteral("count"), 0}};
    QVariantMap asset = writeTarget(shared ? canSharedAlbums() : canAlbums(), shared);
    asset.insert(QStringLiteral("shared"), shared);
    asset.insert(QStringLiteral("albumId"), m_activeAlbumId);
    asset.insert(QStringLiteral("albumTitle"), m_activeAlbumTitle.isEmpty() ? tr("Untitled Album") : m_activeAlbumTitle);
    return asset;
}

QStringList Backend::deletableIds() const {
    const QVariantMap target = deleteTarget();
    if (!target.value(QStringLiteral("enabled")).toBool())
        return {};
    if (!m_viewerOpen && selectedCount() > 0)
        return assetIds(selectionWrite().assets);
    return {target.value(QStringLiteral("assetId")).toString()};
}

void Backend::deleteAssets(const QStringList &assetIds) {
    if (!m_icloudSource || !m_deleteKeys.isEmpty() || !m_favoriteAssets.isEmpty()
        || !m_icloudSource->deleteAssets(assetIds))
        return;
    for (const QString &id : assetIds)
        m_deleteKeys.insert(QStringLiteral("icloud|") + id);
    if (assetIds.size() == 1) {
        const QString key = QStringLiteral("icloud|") + assetIds.first();
        const QVariantMap cur = m_viewerOpen ? viewerAsset() : m_rowModel.assetAt(m_focusedIndex);
        if (cur.value(QStringLiteral("compositeKey")).toString() == key)
            m_deleteIsVideo = cur.value(QStringLiteral("isVideo")).toBool();
        else if (const int idx = m_rowModel.indexForKey(key); idx >= 0)
            m_deleteIsVideo = m_rowModel.assetRef(idx).isVideo();
    }
    const bool ofSelection = !m_viewerOpen && selectedCount() > 0;
    m_writeSkipped = ofSelection ? qMax(0, selectedCount() - int(assetIds.size())) : 0;
    m_deleteSelection = ofSelection ? m_selectionRevision : -1;
    emit deleteChanged();
    emit favoriteChanged();
}

void Backend::movePast(const QSet<QString> &gone, int selection) {
    // Where the selection was what to delete or remove, nothing of it is left to act on, unless some
    // failed or the user selected others meanwhile: those stay selected.
    if (m_selectionRevision == selection)
        clearSelection();
    else
        deselect(gone.values());
    // Focus moves to the next photo that stays, else the one before. (For one photo the reload does that.)
    if (gone.size() > 1 && gone.contains(m_focused.key)) {
        int next = m_focusedIndex;
        while (m_rowModel.isLoaded(next) && gone.contains(m_rowModel.compositeKeyAt(next)))
            ++next;
        if (!m_rowModel.isLoaded(next)) {
            next = m_focusedIndex;
            while (next > 0 && gone.contains(m_rowModel.compositeKeyAt(next)))
                --next;
        }
        setFocusedIndex(next);
    }
}

// Unlike deleted photos, these are still in the library and may be open or in history there; a post isn't anywhere.
// An open viewer moves on with the reload.
void Backend::onRemovalFinished(const QString &albumId, bool shared, const QStringList &ids, bool all) {
    QSet<QString> gone;
    for (const QString &id : ids)
        gone.insert((shared ? QStringLiteral("icloud_shared|") : QStringLiteral("icloud|")) + id);
    if (!gone.isEmpty() && m_activeView == QLatin1String("album") && m_activeAlbumId == albumId
        && sharedAlbumOpen() == shared)
        movePast(gone, all ? m_removalSelection : -1);
    if (shared && !gone.isEmpty()) {
        for (const QString &key : std::as_const(gone))
            m_nav.pruneAsset(key);
        emit navigationChanged();
    }
    reloadCatalog(ReloadKind::Verify);
}

bool Backend::sharedAlbumOpen() const {
    return m_activeView == QLatin1String("album") && m_activeAlbumSourceId == QLatin1String("icloud_shared");
}

void Backend::deleteAlbum(const QString &albumId) {
    const auto album = std::find_if(m_albums.cbegin(), m_albums.cend(), [&](const AlbumInfo &a) {
        return a.albumId == albumId && a.sourceId == QLatin1String("icloud") && a.kind == QLatin1String("album");
    });
    if (deletingAlbum() || !m_icloudSource || album == m_albums.cend())
        return;
    m_albumDeletion = m_icloudSource->deleteAlbum(albumId);
    if (!deletingAlbum())
        return;
    m_deletingAlbumTitle = album->title.isEmpty() ? tr("Untitled Album") : shortAlbumTitle(album->title);
    emit deletingAlbumChanged();
}

void Backend::onAlbumDeleted(int requestId, const QString &albumId, bool ok, const QString &code) {
    if (!deletingAlbum() || requestId != m_albumDeletion)
        return;
    m_albumDeletion = 0;
    const QString title = std::exchange(m_deletingAlbumTitle, {});
    emit deletingAlbumChanged();
    if (!ok) {
        const QString problem = code == QLatin1String("not_confirmed")
            ? tr("iCloud didn’t confirm deleting “%1”. Check your albums before trying again.").arg(title)
            : tr("Couldn’t delete “%1”. Try again.").arg(title);
        // After what else is said about a sidecar that stopped, which would replace it.
        QMetaObject::invokeMethod(this, [this, problem] { setError(problem); }, Qt::QueuedConnection);
        return;
    }
    // Out of the list before it is read again, so that Back and Forward pass it by from now on.
    m_deletedAlbums.insert(albumId);
    dropDeletedAlbums();
    rebuildAlbumsLists();
    if (m_activeView == QLatin1String("album") && m_activeAlbumId == albumId)
        setView(QStringLiteral("all"));
    setNotice(tr("Deleted “%1”.").arg(title));
}

void Backend::dropDeletedAlbums() {
    m_albums.removeIf([this](const AlbumInfo &a) {
        return a.sourceId == QLatin1String("icloud") && m_deletedAlbums.contains(a.albumId);
    });
}

int Backend::cacheLimitGb() const {
    if (!m_cacheLimitFixedBytes)
        return 0;
    return qMax(1, qRound(double(*m_cacheLimitFixedBytes) / double(cachelimit::kGiB)));
}

void Backend::setCacheLimitGb(int gb) {
    const int wanted = gb <= 0 ? 0 : qMin(gb, cachelimit::kMaxFixedGb);
    if (wanted == cacheLimitGb())
        return;
    saveSetting(QStringLiteral("cache.limit_gb"), wanted > 0 ? QVariant(double(wanted)) : QVariant());
    m_cacheLimitFixedBytes = cachelimit::fixedBytes(wanted);
    m_cacheLimitUnknown = false; // the user just chose it
    emit cacheChanged();
    runCacheLimitEnforce();
}

double Backend::cacheLimitInForceGb() const {
    return double(m_cacheLimit.limitBytes) / double(cachelimit::kGiB);
}

// While config.toml can't be read, the user's limit isn't known and Auto could be far
// below it: only the low-disk guard evicts, under the largest limit there can be.
std::optional<qint64> Backend::enforcedLimitBytes() const {
    return m_cacheLimitUnknown ? cachelimit::fixedBytes(cachelimit::kMaxFixedGb) : m_cacheLimitFixedBytes;
}

void Backend::scheduleCacheLimitEnforce() {
    if (!m_budgetTimer.isActive())
        m_budgetTimer.start();
}

void Backend::runCacheLimitEnforce() {
    // The demo's media can't be fetched again: nothing of it is ever evicted.
    if (!m_db.isOpen() || m_opts.demo)
        return;
    if (m_budgetEnforceRunning) {
        m_budgetEnforcePending = true;
        return;
    }
    m_budgetEnforceRunning = true;
    m_budgetEnforcePending = false;
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const QString dbPath = m_db.dbPath();
    const QString dataDir = m_opts.dataDir;
    const std::optional<qint64> fixedLimit = enforcedLimitBytes();
    const std::atomic<bool> *stopping = &m_stopping; // ~Backend waits for m_ioPool
    m_ioPool.start([self, locker, dbPath, dataDir, fixedLimit, stopping] {
        if (!self)
            return;
        const auto [usage, limit, evicted, cap] =
            enforceCacheLimit(self->m_cache, dbPath, dataDir, fixedLimit, stopping);
        QMetaObject::invokeMethod(
            self.data(),
            [self, evicted = evicted, cap = cap, usage = usage, limit = limit, locker] {
                if (!self)
                    return;
                self->m_budgetEnforceRunning = false;
                if (cap.ran && cap.keptSinceDay > 0 && cap.keptSinceDay != self->m_thumbKeptSinceDay) {
                    self->m_thumbKeptSinceDay = cap.keptSinceDay;
                    emit self->cacheChanged();
                }
                if (usage.ok && cap.error.isEmpty())
                    self->m_initialCacheLimitEnforced = true;
                self->applyCacheStats(usage, limit);
                if (evicted > 0) {
                    self->appendDebugLog(
                        QStringLiteral("Cache limit: evicted %1 cached original/display/video files (Tier 2 budget %2 MB).")
                            .arg(evicted)
                            .arg(double(limit.tier2BudgetBytes) / (1024.0 * 1024.0), 0, 'f', 1));
                }
                if (cap.evicted > 0) {
                    self->appendDebugLog(
                        QStringLiteral("Cache limit: removed %1 of the oldest thumbnails (%2 MB); kept from %3.")
                            .arg(cap.evicted)
                            .arg(double(cap.evictedBytes) / (1024.0 * 1024.0), 0, 'f', 1)
                            .arg(cap.keptSinceDay));
                }
                if (!cap.error.isEmpty())
                    self->appendDebugLog(QStringLiteral("Cache limit: %1").arg(cap.error));
                if (self->m_budgetEnforcePending) {
                    self->m_budgetEnforcePending = false;
                    self->scheduleCacheLimitEnforce();
                }
            },
            Qt::QueuedConnection);
    });
}

void Backend::clearOriginalsCache() {
    if (!m_db.isOpen() || m_opts.demo)
        return;
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const QString dbPath = m_db.dbPath();
    const QString cacheRoot = m_cache.cacheRoot();
    const std::optional<qint64> fixedLimit = enforcedLimitBytes();
    m_ioPool.start([self, locker, dbPath, cacheRoot, fixedLimit] {
        if (!self)
            return;
        const int removed = self->m_cache.clearOriginalsTier();
        const ThumbnailDiskUsage usage = ThumbnailCap::measure(dbPath);
        const CacheLimit limit = cacheLimitFor(fixedLimit, cacheRoot, usage);
        QMetaObject::invokeMethod(
            self.data(),
            [self, removed, usage, limit, locker] {
                if (!self)
                    return;
                self->applyCacheStats(usage, limit);
                self->appendDebugLog(QStringLiteral("Cleared originals cache (%1 files removed).").arg(removed));
                self->setNotice(tr("Downloaded photos cleared. Thumbnails were kept."));
            },
            Qt::QueuedConnection);
    });
}

void Backend::refreshCacheStats() {
    if (!m_db.isOpen())
        return;
    // Never deliver a pre-eviction measurement before startup enforcement completes (and retry
    // enforcement if an earlier startup pass failed).
    if (!m_opts.demo && !m_initialCacheLimitEnforced) {
        runCacheLimitEnforce();
        return;
    }
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const QString dbPath = m_db.dbPath();
    const QString cacheRoot = m_cache.cacheRoot();
    const std::optional<qint64> fixedLimit = enforcedLimitBytes();
    m_ioPool.start([self, locker, dbPath, cacheRoot, fixedLimit] {
        const ThumbnailDiskUsage usage = ThumbnailCap::measure(dbPath);
        const CacheLimit limit = cacheLimitFor(fixedLimit, cacheRoot, usage);
        QMetaObject::invokeMethod(
            self.data(),
            [self, usage, limit, locker] {
                if (self)
                    self->applyCacheStats(usage, limit);
            },
            Qt::QueuedConnection);
    });
}

void Backend::applyCacheStats(const ThumbnailDiskUsage &usage, const CacheLimit &limit) {
    const bool limitChanged = limit.limitBytes != m_cacheLimit.limitBytes || limit.lowDisk != m_cacheLimit.lowDisk;
    m_cacheLimit = limit;
    if (limitChanged && m_autoIndex->waitingFor() == QLatin1String("room"))
        m_autoIndex->consider();
    if (!usage.ok) {
        if (limitChanged)
            emit cacheChanged();
        return;
    }
    if (m_initialCacheLimitEnforced) {
        m_previewStorageAvailable = usage.previewBytes < limit.limitBytes;
        if (m_previews)
            m_previews->setEnabled(m_previewStorageAvailable && !m_previewWindowHidden && !m_syncPaused
                                  && m_authState == QLatin1String("authenticated"));
    }
    if (!limitChanged && usage.thumbBytes == m_lastThumbBytes && usage.thumbFiles == m_thumbFiles
        && usage.previewBytes == m_lastPreviewBytes && usage.previewFiles == m_previewFiles
        && usage.originalsBytes == m_lastOriginalsBytes)
        return;
    m_lastThumbBytes = usage.thumbBytes;
    m_thumbFiles = usage.thumbFiles;
    m_lastPreviewBytes = usage.previewBytes;
    m_previewFiles = usage.previewFiles;
    m_lastOriginalsBytes = usage.originalsBytes;
    emit cacheChanged();
}

bool Backend::previewPreparationEnabled() const {
    return m_previews && m_previews->isEnabled();
}

// Last values summed off the GUI thread (refreshCacheStats or a cache-limit pass).
double Backend::cacheThumbMb() const {
    return static_cast<double>(qMax<qint64>(0, m_lastThumbBytes) + m_lastPreviewBytes) / (1024.0 * 1024.0);
}

double Backend::cacheOriginalsMb() const {
    return static_cast<double>(qMax<qint64>(0, m_lastOriginalsBytes)) / (1024.0 * 1024.0);
}

double Backend::thumbnailProjectedMb() const {
    const double thumbs = m_thumbFiles > 0 ? double(m_lastThumbBytes) / m_thumbFiles * qMax(m_wholeLibraryCount, m_thumbFiles) : 0;
    const double previews = m_previewFiles > 0 ? double(m_lastPreviewBytes) / m_previewFiles * qMax(m_wholeLibraryCount, m_previewFiles) : 0;
    return (thumbs + previews) / (1024.0 * 1024.0);
}

QDate Backend::thumbnailsKeptSince() const {
    if (m_thumbKeptSinceDay <= 0)
        return {};
    return QDate(m_thumbKeptSinceDay / 10000, (m_thumbKeptSinceDay / 100) % 100, m_thumbKeptSinceDay % 100);
}

int Backend::deletedDaysLeft(const QString &compositeKey) const {
    const qint64 expiryMs = m_deletedExpiry.value(compositeKey, 0);
    if (expiryMs <= 0)
        return -1;
    const QDate today = m_opts.today ? m_opts.today() : QDate::currentDate();
    const qint64 days = today.daysTo(QDateTime::fromMSecsSinceEpoch(expiryMs).date());
    // What iCloud's dateExpunged holds is not verified against a live account (#24): only a
    // date within the time iCloud keeps deleted photos (30 days, "up to 40") is shown.
    return days >= 1 && days <= kMaxDeletedDaysLeft ? int(days) : -1;
}

void Backend::setView(const QString &view) {
    if (view == QLatin1String("map")) {
        openMap();
        return;
    }
    if (view == QLatin1String("people")) {
        cancelSearch();
        if (m_activeView == view) {
            people()->refresh();
            emit searchLeft();
        } else
            people()->open(); // showPeople() when it is ready
        return;
    }
    const bool known = view == QLatin1String("favorites") || view == QLatin1String("recent")
        || view == QLatin1String("edited") || view == QLatin1String("deletions") || view == QLatin1String("deleted")
        || mediaKindForView(view) != 0;
    const QString normalized = known ? view : QStringLiteral("all");
    // Media types, Recently Added, Edited and Recently Deleted span the whole library, like their sidebar
    // counts, so they drop a source.
    const QString sourceId = isLibraryWideView(normalized) ? QString() : m_activeSourceId;
    if (normalized == QLatin1String("recent"))
        updateRecentCutoff();
    if (m_activeView == normalized && m_activeAlbumId.isEmpty() && m_activeSourceId == sourceId) {
        cancelSearch(); // staying is a choice too
        emit searchLeft();
        return;
    }
    const NavEntry leaving = captureNav();
    applyGridView(normalized, sourceId, {}, {}, {});
    commitNavigation(leaving);
}

void Backend::showSource(const QString &sourceId) {
    if (m_activeView == QLatin1String("all") && m_activeSourceId == sourceId) {
        cancelSearch(); // staying is a choice too
        emit searchLeft();
        return;
    }
    const NavEntry leaving = captureNav();
    applyGridView(QStringLiteral("all"), sourceId, {}, {}, {});
    commitNavigation(leaving);
}

bool Backend::syncStopped() const {
    return m_icloudSource && m_icloudSource->endedUnexpectedly();
}

QString Backend::library() const {
    return m_hasSharedLibrary ? libraryKey(m_library) : libraryKey(Library::Both);
}

void Backend::saveLibrary(Library library) {
    m_library = library;
    if (m_info)
        m_info->setLibrary(library);
    if (m_search)
        m_search->setLibrary(library);
    if (m_people)
        m_people->setLibrary(library, m_activeView == QLatin1String("people"));
    endRunningSearch();
    m_settings->setValue(QStringLiteral("ui/library"), libraryKey(library));
    emit libraryChanged();
}

void Backend::setLibrary(const QString &key) {
    const Library library = libraryFromKey(key);
    if (!m_hasSharedLibrary || library == m_library)
        return;
    // Not a history step: like the zoom, the choice stays put while Back and Forward move.
    const bool inMap = m_activeView == QLatin1String("map");
    const NavEntry here = captureNav();
    // Someone looking at the newest photos keeps looking at the newest ones.
    const bool rows = gridGranularity() == QLatin1String("days") || gridGranularity() == QLatin1String("all");
    const bool atNewest = rows && !m_navPending.active && m_viewportTopRow <= 0 && m_focusedIndex <= 0 && !m_viewerOpen;
    saveLibrary(library);
    if (m_loader)
        m_loader->startAlbumsRead(m_library);
    if (inMap) {
        closeViewer();
        clearSelection();
        if (m_mapController) {
            m_mapController->closeDrawer();
            m_mapController->loadFromCatalog(false, m_library);
        }
        reloadCatalog(ReloadKind::Full); // the sidebar's counts
        return;
    }
    if (m_activeView == QLatin1String("people")) {
        m_parked = {};
        cancelSearch();
        people()->refresh();
        reloadCatalog(ReloadKind::Verify); // the sidebar's counts
        return;
    }
    if (m_activeView == QLatin1String("search")) {
        m_parked = {};
        closeViewer();
        search()->rerun(); // which photos are the best depends on the library
        return;
    }
    applyGridView(m_activeView, m_activeSourceId, m_activeAlbumSourceId, m_activeAlbumId, m_activeAlbumTitle);
    if (atNewest)
        return;
    // Land on the same date: the photo itself if this library has it, else the nearest.
    m_navPending.active = true;
    m_navPending.top = here.viewerInGrid ? here.viewer : here.top;
    m_navPending.topInDay = here.viewerInGrid ? -1 : here.topInDay;
    m_navPending.topIsHeader = here.viewerInGrid || here.topIsHeader;
    m_navPending.topOffset = here.viewerInGrid ? 0 : here.topOffset;
    m_navPending.focus = here.viewerInGrid ? here.viewer : here.focus;
    m_navPending.topYear = here.topYear;
    m_navPending.topMonth = here.topMonth;
}

void Backend::cycleLibrary(bool announce) {
    setLibrary(libraryKey(m_library == Library::Both       ? Library::Personal
                          : m_library == Library::Personal ? Library::Shared
                                                           : Library::Both));
    if (announce && m_hasSharedLibrary)
        setNotice(m_library == Library::Both       ? tr("Both Libraries")
                  : m_library == Library::Personal ? tr("Personal Library")
                                                   : tr("Shared Library"));
}

void Backend::openAlbum(const QString &sourceId, const QString &albumId) {
    if (albumId.isEmpty())
        return;
    const QString src = sourceId.isEmpty() ? QStringLiteral("icloud") : sourceId;
    if (m_activeView == QLatin1String("album") && m_activeAlbumSourceId == src && m_activeAlbumId == albumId) {
        cancelSearch(); // staying is a choice too
        emit searchLeft();
        if (m_viewerOpen) { // from the Info panel
            const NavEntry leaving = captureNav();
            closeViewer();
            commitNavigation(leaving);
        }
        return;
    }
    QString title = albumId;
    for (const AlbumInfo &a : std::as_const(m_albums)) {
        if (a.sourceId == src && a.albumId == albumId) {
            if (a.kind == QLatin1String("folder")) {
                toggleAlbumFolder(albumId);
                return;
            }
            title = a.title;
            break;
        }
    }
    const NavEntry leaving = captureNav();
    applyGridView(QStringLiteral("album"), {}, src, albumId, title);
    commitNavigation(leaving);
}

void Backend::applyGridView(const QString &view, const QString &sourceId, const QString &albumSourceId,
                            const QString &albumId, const QString &albumTitle, SearchResultPtr search) {
    const bool ofSource = !m_activeSourceId.isEmpty(); // the sidebar has its numbers
    switchGridView(view, sourceId, albumSourceId, albumId, albumTitle, std::move(search));
    if (view == QLatin1String("people"))
        showSnapshot(makeSnapshot(), m_counts,
                     std::max(missedByGrid(), ofSource ? ReloadKind::Delta : ReloadKind::None)); // there are no photos to read
    else if (!restoreParkedGrid())
        reloadCatalog(ReloadKind::Full);
    emit viewChanged();
}

void Backend::switchGridView(const QString &view, const QString &sourceId, const QString &albumSourceId,
                             const QString &albumId, const QString &albumTitle, SearchResultPtr search) {
    retireSeenPhotos();
    const bool leavingMap = (m_activeView == QLatin1String("map"));
    m_activeView = view;
    m_activeSourceId = sourceId;
    m_activeAlbumSourceId = albumSourceId;
    m_activeAlbumId = albumId;
    m_activeAlbumTitle = albumTitle;
    m_activeSearch = std::move(search);
    cancelSearch();
    if (leavingMap && m_mapController)
        m_mapController->clear();
    m_navPending = {};
    m_viewportTopRow = -1;
    m_viewportTopOffset = 0;
    cancelActiveViewportThumbs();
    clearSelection();
    closeViewer();
    m_focusedIndex = -1;
    m_focused = {};
    m_focusPicked = false;
    m_pendingUploadFocus = {};
    m_pendingUploadViewer = {};
    m_pendingUploadSelections.clear();
    m_explicitSelectionEdits.clear();
}

SearchController *Backend::search() {
    if (!m_search) {
        m_search = std::make_unique<SearchController>(IndexQuestion::Paths{m_opts.dataDir, m_opts.cacheDir, m_opts.demo}, this);
        m_search->setLibrary(m_library);
        m_search->setNamed(m_namedPeople);
        connect(m_search.get(), &SearchController::superseded, this, [this] {
            if (m_people)
                m_people->cancelOpening(); // the last thing asked for counts
            dropPendingSearch();
        });
        connect(m_search.get(), &SearchController::found, this, &Backend::showSearch);
        connect(m_search.get(), &SearchController::emptied, this, &Backend::endSearch);
        connect(m_search.get(), &SearchController::resultChanged, this, [this] { doubtIndex(m_search->problem()); });
        connect(m_search.get(), &SearchController::logged, this, &Backend::appendDebugLog);
        QQmlEngine::setObjectOwnership(m_search.get(), QQmlEngine::CppOwnership);
        emit searchCreated();
    }
    return m_search.get();
}

PeopleController *Backend::people() {
    if (!m_people) {
        m_people = std::make_unique<PeopleController>(IndexQuestion::Paths{m_opts.dataDir, m_opts.cacheDir, m_opts.demo}, this);
        m_people->setLibrary(m_library);
        m_people->setNamed(m_namedPeople);
        connect(m_people.get(), &PeopleController::ready, this, &Backend::showPeople);
        connect(m_people.get(), &PeopleController::answerChanged, this, [this] { doubtIndex(m_people->problem()); });
        connect(m_people.get(), &PeopleController::openingChanged, this, &Backend::peopleOpeningChanged);
        connect(m_people.get(), &PeopleController::logged, this, &Backend::appendDebugLog);
        QQmlEngine::setObjectOwnership(m_people.get(), QQmlEngine::CppOwnership);
    }
    return m_people.get();
}

IndexJob *Backend::indexJob() {
    if (!m_indexJob) {
        m_indexJob = std::make_unique<IndexJob>(IndexQuestion::Paths{m_opts.dataDir, m_opts.cacheDir, m_opts.demo}, m_opts.program,
                                                [this] { return canDownload() && downloadCanArrive(CacheTier::Display); },
                                                [this] { return m_authState != QLatin1String("clearing_library"); });
        connect(m_indexJob.get(), &IndexJob::runningChanged, this, &Backend::indexRunningChanged);
        connect(m_indexJob.get(), &IndexJob::logged, this, &Backend::appendDebugLog);
        connect(m_indexJob.get(), &IndexJob::ended, this, [this](const QString &message, bool failed) {
            // What runs by itself reports in the cloud's menu and in Search, but for the day it is ready.
            const bool quiet = m_autoIndex->isWorking() && !m_indexJob->wasStopped() && (failed || !m_indexJob->wasSetup());
            if (!quiet && !m_autoIndex->isInterrupting()) {
                if (failed)
                    setError(message);
                else
                    setNotice(message);
            }
            // Whoever waited for it gets an answer: a search without photos, and People.
            if (m_search && m_search->isRunning())
                m_search->runAgain(); // it may have read the index before
            else if (m_activeView == QLatin1String("search") && m_rowModel.totalAssets() == 0)
                m_search->rerun();
            if (m_people)
                m_people->refresh(); // also for Esc from one of them
            if (m_search)
                m_search->indexChanged(); // the shelf's people
            forgetInfo();
            // The covers of Years and Months on screen stay; the next to be made have the new scores.
            m_hasIndex = true; // it may have made one
            const bool waiting = m_looksState == Looks::Reading;
            forgetLooks();
            if (waiting)
                rebuildSummariesIfActive();
        });
        m_autoIndex->watch(m_indexJob.get());
        QQmlEngine::setObjectOwnership(m_indexJob.get(), QQmlEngine::CppOwnership);
    }
    return m_indexJob.get();
}

QObject *Backend::autoIndexObject() const {
    return m_autoIndex.get();
}

void Backend::updateAutoIndex() {
    if (m_autoIndexStarted && m_opts.autoIndex && !m_opts.demo)
        m_autoIndex->setMode(m_config.value(QStringLiteral("search.index")).toString());
}

// Someone looks for what the index doesn't have, although there was nothing left to do for it.
void Backend::doubtIndex(const QString &problem) {
    static const QStringList kMissing{QStringLiteral("no-index"), QStringLiteral("other-version"), QStringLiteral("no-runtime"),
                                      QStringLiteral("no-text"), QStringLiteral("no-faces"), QStringLiteral("not-indexed")};
    if (kMissing.contains(problem))
        m_autoIndex->doubt();
}

void Backend::whenIndexStopped(std::function<void()> then) {
    m_autoIndex->cancel();
    // Then the one without the window, should it not be gone yet. In ~Backend it is by the time that is null.
    auto alone = [this, then = std::move(then)] { m_autoIndex ? m_autoIndex->whenAlone(then) : then(); };
    if (m_indexJob)
        m_indexJob->stopThen(std::move(alone));
    else
        alone();
}

bool Backend::isIndexRunning() const {
    return m_indexJob && m_indexJob->isRunning();
}

QObject *Backend::indexJobObject() {
    return indexJob();
}

QObject *Backend::peopleObject() {
    return people();
}

int Backend::peopleCount() const {
    return int(std::count_if(m_namedPeople.begin(), m_namedPeople.end(), [](const NamedPerson &person) { return !person.pet; }));
}

bool Backend::isPeopleOpening() const {
    return m_people && m_people->isOpening();
}

void Backend::showPeople() {
    const NavEntry leaving = captureNav();
    parkGrid();
    applyGridView(QStringLiteral("people"), {}, {}, {}, {});
    commitNavigation(leaving);
}

void Backend::openPerson(const QString &personId, const QString &name) {
    search()->openPerson(personId, name);
}

void Backend::openTogether(const QVariantList &people) {
    search()->openTogether(people);
}

void Backend::openTown(const QString &town, int firstDay, int lastDay) {
    search()->openTown(town, firstDay, lastDay);
}

bool Backend::canFindSimilar(const QString &compositeKey) const {
    // Shared Albums, files still uploading and what was deleted aren't in the index.
    return m_hasIndex && !m_opts.demo && m_activeView != QLatin1String("deleted") && compositeKey.startsWith(QLatin1String("icloud|"));
}

void Backend::findSimilar(const QString &compositeKey) {
    const qsizetype bar = compositeKey.indexOf(QLatin1Char('|'));
    if (canFindSimilar(compositeKey))
        search()->openSimilar(compositeKey.left(bar), compositeKey.mid(bar + 1));
}

void Backend::openTextLink(const QString &address) {
    // It comes from a photo: nothing that would start a program or open a file.
    const QUrl url(address, QUrl::StrictMode);
    static const QStringList kSchemes{QStringLiteral("http"), QStringLiteral("https"), QStringLiteral("mailto")};
    if (!url.isValid() || !kSchemes.contains(url.scheme()))
        return;
    if (!openInDefaultApp(url))
        setError(tr("Couldn’t open the link. Is there an app for it?"));
}

QObject *Backend::searchObject() {
    return search();
}

void Backend::showSearch(SearchResultPtr result) {
    if (!m_loader)
        return;
    CatalogFilter filter;
    filter.library = m_library;
    applySearchFilter(&filter, result);
    // Whether the photos in memory are the catalog's, the grid's and those parked for it.
    const bool settled = catalogSettled() && m_parked.missed == ReloadKind::None;
    // The grid on screen stays as it is, and so does everything about the view, until these
    // photos arrive. A read for it is stopped: remember that it still needs one.
    if (m_loadInFlight || m_pendingReload != ReloadKind::None)
        m_parked.missed = ReloadKind::Verify;
    ++m_loadGeneration;
    m_loader->cancelBefore(m_loadGeneration);
    m_pendingReload = ReloadKind::None;
    m_loadInFlight = true;
    m_pendingSearch = std::move(result);

    // The whole library in memory, on screen or parked, while it is the catalog's: otherwise the catalog has what it
    // lacks, and is read.
    SnapshotPtr base;
    if (settled) {
        CatalogFilter whole;
        whole.library = m_library;
        if (m_activeView == QLatin1String("all") && currentFilter() == whole
            && m_snapshotComplete && m_rowModel.snapshot() && m_rowModel.snapshot()->fullyLoaded()) {
            base = m_rowModel.snapshot();
        } else if (m_parked.snapshot && m_parked.snapshot->fullyLoaded() && m_parked.filter == whole) {
            base = m_parked.snapshot;
        }
        if (base && !base->daysMonotonic())
            base.reset();
    }

    // Date-only search over an already-loaded whole-library snapshot: slice its sorted days in
    // RAM (sub-ms, zero SQLite queries, shared GridText arenas) while keeping the exact async
    // delivery contract so callers that cancel during SearchController::found still supersede it.
    if (base && !filter.hits && !filter.favoritesOnly && filter.mediaKinds == 0 && (filter.firstDay > 0 || filter.lastDay > 0)) {
        SnapshotPtr sliced = sliceDays(*base, filter.firstDay, filter.lastDay);
        CatalogCounts counts = m_counts;
        const int generation = m_loadGeneration;
        QMetaObject::invokeMethod(this, [this, generation, sliced = std::move(sliced), counts = std::move(counts)]() mutable {
            if (generation != m_loadGeneration)
                return;
            CatalogLoader::Message first;
            first.kind = CatalogLoader::Message::Kind::FirstPart;
            first.generation = generation;
            first.snapshot = std::move(sliced);
            first.counts = std::move(counts);
            first.hasIndex = m_hasIndex; // the catalog wasn't read
            onLoaderMessage(std::move(first));
            if (generation != m_loadGeneration)
                return;
            CatalogLoader::Message done;
            done.kind = CatalogLoader::Message::Kind::LoadDone;
            done.generation = generation;
            done.consistent = true;
            onLoaderMessage(std::move(done));
        }, Qt::QueuedConnection);
        return;
    }
    // The photos a search found, picked from that library on the loader's thread instead of read back one by one
    // (#862): 18 ms instead of 530 for 174,000 of 300,000. A ranked search keeps the order of its ranking, but one
    // with photos around a town only (#894) has nothing ranked to keep.
    if (base && filter.hits && (!filter.hits->ranked || filter.hits->keys.size() == 0)) {
        m_loader->startSearchInMemory(m_loadGeneration, filter, std::move(base), m_counts, m_rowModel.newCutoffEpochMs(), m_recentSinceMs);
        return;
    }

    m_loader->startFullLoad(m_loadGeneration, filter, m_rowModel.newCutoffEpochMs(), m_recentSinceMs);
}

void Backend::commitSearch() {
    const SearchResultPtr result = std::exchange(m_pendingSearch, nullptr);
    const bool dated = !result->hits || !result->hits->ranked;
    // Days of a few photos each: the years and months the user may have been in say little.
    const bool toDays = dated && (m_gridGranularity == QLatin1String("years") || m_gridGranularity == QLatin1String("months"));
    if (m_activeView == QLatin1String("search") && !result->opened) { // a search changed is still one step of history
        switchGridView(m_activeView, {}, {}, {}, {}, result);
        emit viewChanged();
    } else {
        const NavEntry leaving = captureNav();
        parkGrid();
        switchGridView(QStringLiteral("search"), {}, {}, {}, {}, result);
        emit viewChanged();
        commitNavigation(leaving);
    }
    if (toDays)
        applyGridGranularity(QStringLiteral("days"));
}

void Backend::parkGrid() {
    if (m_activeView == QLatin1String("search") || m_activeView == QLatin1String("people"))
        return; // the grid from before them stays parked
    const CatalogFilter filter = currentFilter();
    // Recently Deleted needs more than its photos (deletedDaysLeft), and Places has no grid.
    if (!m_snapshotComplete || filter.deletedOnly || filter.heldDeletionsOnly || m_activeView == QLatin1String("map"))
        return;
    m_parked.snapshot = m_rowModel.snapshot();
    m_parked.filter = filter;
    m_parked.counts = m_counts;
    m_parked.missed = std::max(m_parked.missed, m_pendingReload);
}

// Nothing the app was told of is still to be read into the grid and its counts: no batch from
// sync waits for its reload or for the pass that follows a sync (rows that changed keep their
// rowid, and only that pass reads them), and no read runs or is due.
bool Backend::catalogSettled() const {
    return m_countsLoaded && !m_loadInFlight && m_pendingReload == ReloadKind::None && !m_batchSinceIdle
        && !m_reloadCoalesceTimer.isActive();
}

Backend::ReloadKind Backend::missedByGrid() const {
    return m_loadInFlight ? ReloadKind::Verify : m_pendingReload;
}

void Backend::cancelSearch() {
    if (m_people)
        m_people->cancelOpening();
    dropPendingSearch();
    if (m_search)
        m_search->show(m_activeSearch);
}

void Backend::endRunningSearch() {
    if (m_pendingSearch || (m_search && m_search->isRunning()) || (m_people && m_people->isOpening())) {
        cancelSearch();
        emit searchLeft();
    }
}

void Backend::dropPendingSearch() {
    if (std::exchange(m_pendingSearch, nullptr)) {
        // Its photos won't be shown: let the grid catch up on what it missed.
        ++m_loadGeneration;
        if (m_loader)
            m_loader->cancelBefore(m_loadGeneration);
        m_loadInFlight = false;
        const ReloadKind missed = std::exchange(m_parked.missed, ReloadKind::None);
        if (!m_snapshotComplete) {
            reloadCatalog(ReloadKind::Full);
            m_keepPlace = true;
        } else {
            reloadCatalog(missed);
        }
    }
}

void Backend::endSearch() {
    if (m_activeView == QLatin1String("search"))
        leaveSearch();
    else
        cancelSearch();
}

bool Backend::isSearchFromPeople() const {
    if (m_activeView != QLatin1String("search"))
        return false;
    for (int steps = 1; const NavEntry *e = m_nav.previous(steps); ++steps) { // as leaveSearch() goes
        if (e->view != QLatin1String("search") && navEntryReachable(*e))
            return e->view == QLatin1String("people");
    }
    return false;
}

void Backend::leaveSearch() {
    const bool inPeople = m_activeView == QLatin1String("people");
    if ((!inPeople && m_activeView != QLatin1String("search")) || (inPeople && m_search && m_search->isRunning())) {
        cancelSearch();
        return;
    }
    // Past other places in the same search (a photo opened from it), and out of People past
    // those who were looked at from there.
    const auto passes = [&](const NavEntry &e) {
        return e.view == QLatin1String("search") || (inPeople && e.view == QLatin1String("people")) || !navEntryReachable(e);
    };
    const NavEntry leaving = captureNav();
    std::optional<NavEntry> target = m_nav.back(leaving);
    while (target && passes(*target))
        target = m_nav.back(*target);
    if (target) {
        restoreNav(*target, leaving);
        emit navigationChanged();
        return;
    }
    applyGridView(QStringLiteral("all"), {}, {}, {}, {});
    commitNavigation(leaving);
}

bool Backend::restoreParkedGrid() {
    if (m_activeView == QLatin1String("search") || m_activeView == QLatin1String("people"))
        return false; // still in the search, or back in it
    ParkedGrid parked = std::exchange(m_parked, {});
    parked.missed = std::max(parked.missed, m_pendingReload);
    if (!parked.snapshot || !m_loader || !(parked.filter == currentFilter()))
        return false;
    // Those read for the search are newer, but a source has its own of these.
    CatalogCounts counts = m_counts;
    if (!parked.filter.sourceId.isEmpty()) {
        counts.all = parked.counts.all;
        counts.wholeLibrary = parked.counts.wholeLibrary;
        counts.favorites = parked.counts.favorites;
        counts.newSince = parked.counts.newSince;
        counts.newestAddedMs = parked.counts.newestAddedMs;
    }
    showSnapshot(parked.snapshot, counts, parked.missed);
    return true;
}

void Backend::showSnapshot(SnapshotPtr snapshot, const CatalogCounts &counts, ReloadKind missed) {
    ++m_loadGeneration;
    if (m_loader)
        m_loader->cancelBefore(m_loadGeneration);
    m_loadInFlight = false;
    m_snapshotComplete = true;
    m_pendingReload = ReloadKind::None;
    if (std::exchange(m_awaitingFirstPart, false))
        emit viewLoadingChanged();
    replaceSnapshot(std::move(snapshot));
    applyCounts(counts, true);
    rebuildSummariesIfActive();
    emit focusChanged();
    emit scrollToRowRequested(0);
    reloadCatalog(missed);
}

void Backend::replaceSnapshot(SnapshotPtr snapshot) {
    const QString before = gridGranularity();
    m_rowModel.resetSnapshot(std::move(snapshot));
    forgetLooks();
    m_summariesOf.clear(); // the cards are of other photos
    if (gridGranularity() != before)
        emit gridGranularityChanged();
}

void Backend::toggleAlbumFolder(const QString &albumId) {
    if (albumId.isEmpty())
        return;
    if (m_collapsedFolders.contains(albumId))
        m_collapsedFolders.remove(albumId);
    else
        m_collapsedFolders.insert(albumId);
    rebuildAlbumsLists();
}

void Backend::openMap() {
    if (m_activeView == QLatin1String("map"))
        return;
    const NavEntry leaving = captureNav();
    openMapView(true);
    commitNavigation(leaving);
}

void Backend::showOnMap(double latitude, double longitude) {
    const NavEntry leaving = captureNav();
    if (m_activeView == QLatin1String("map"))
        closeViewer(); // a photo opened from Places
    else
        openMapView(false); // a fit to all photos would land after, and undo, the jump
    if (m_mapController)
        m_mapController->jumpToPlace(latitude, longitude, kShowOnMapZoom);
    commitNavigation(leaving, true);
}

void Backend::copyInfoCoordinates() {
    if (m_info && m_info->copyCoordinates())
        setNotice(tr("Copied coordinates"));
}

void Backend::copyInfoText(const QString &text) {
    auto *mime = new QMimeData;
    mime->setText(text); // and never as HTML, whatever it looks like
    QGuiApplication::clipboard()->setMimeData(mime);
    setNotice(tr("Copied text"));
}

void Backend::openMapView(bool autoFit) {
    retireSeenPhotos();
    m_navPending = {};
    m_parked = {};
    m_activeView = QStringLiteral("map");
    m_activeSearch.reset();
    cancelSearch();
    m_activeSourceId.clear();
    m_activeAlbumSourceId.clear();
    m_activeAlbumId.clear();
    m_activeAlbumTitle.clear();
    cancelActiveViewportThumbs();
    clearSelection();
    closeViewer();
    if (m_mapController)
        m_mapController->loadFromCatalog(autoFit, m_library);
    emit viewChanged();
}

void Backend::openViewer(int flatIndex) {
    // A photo still loading at startup has nothing to show yet.
    if (!m_rowModel.isLoaded(flatIndex))
        return;
    const NavEntry leaving = captureNav();
    openViewerAt(flatIndex);
    commitNavigation(leaving);
}

void Backend::openViewerAt(int flatIndex) {
    cancelSearch(); // it would close the photo when it is done
    m_mapViewerAssets.clear();
    m_viewerDetached = false;
    cancelActiveViewportThumbs();
    m_viewerOpen = true;
    m_viewerIndex = flatIndex;
    m_viewerStepDirection = 1;
    m_focusedIndex = flatIndex;

    const GridPhoto a = m_rowModel.assetRef(flatIndex);
    m_viewer = m_rowModel.locatorAt(flatIndex);
    m_focused = m_viewer;
    m_focusPicked = true;
    m_pendingUploadFocus = {};
    m_pendingUploadViewer = {};

    if (canDownload())
        requestAssetFromSource(a.sourceId(), a.assetId(), CacheTier::Display, true);

    noteViewerPhoto();
    prepareViewerMedia();
    emit viewerChanged();
    emit focusChanged();
}

void Backend::openViewerForKeys(const QStringList &compositeKeys, int startIndex) {
    if (compositeKeys.isEmpty())
        return;
    QVector<LightAsset> loaded;
    loaded.reserve(compositeKeys.size());
    int mappedStart = 0;
    for (int i = 0; i < compositeKeys.size(); ++i) {
        const QString &key = compositeKeys.at(i);
        const int sep = key.indexOf(QLatin1Char('|'));
        if (sep <= 0)
            continue;
        const QString sid = key.left(sep);
        const QString aid = key.mid(sep + 1);
        if (auto asset = m_db.getAsset(sid, aid)) {
            if (i == startIndex)
                mappedStart = int(loaded.size());
            loaded.push_back(std::move(*asset));
        }
    }
    if (loaded.isEmpty())
        return;
    const NavEntry leaving = captureNav();
    showViewerAssets(std::move(loaded), mappedStart, false);
    commitNavigation(leaving);
}

void Backend::serve(SingleInstance *instance) {
    connect(instance, &SingleInstance::openRequested, this, &Backend::openUris);
    if (!m_albumProposal) { // the catalog couldn't be opened: whoever asks still gets an answer
        connect(instance, &SingleInstance::albumProposed, this,
                [](const QString &title, const QStringList &ids, const QString &, const SingleInstance::ProposalAnswer &answer) {
                    answer(QString::fromUtf8(
                        QJsonDocument(QJsonObject{{QStringLiteral("outcome"), QStringLiteral("unavailable")},
                                                  {QStringLiteral("reason"), QStringLiteral("no_library")},
                                                  {QStringLiteral("title"), title},
                                                  {QStringLiteral("requested"), ids.size()},
                                                  {QStringLiteral("added"), 0},
                                                  {QStringLiteral("skipped"), QJsonArray()},
                                                  {QStringLiteral("message"),
                                                   QStringLiteral("Chitra could not open the photo library")}})
                            .toJson(QJsonDocument::Compact)));
                });
        return;
    }
    connect(instance, &SingleInstance::albumProposed, m_albumProposal.get(), &AlbumProposal::propose);
    // The window comes forward for a question, not for a proposal that was refused.
    connect(m_albumProposal.get(), &AlbumProposal::asked, instance, &SingleInstance::activateRequested);
}

void Backend::openUris(const QStringList &uris) {
    for (const QString &uri : uris) {
        const QString key = showUriKey(uri);
        // Any program can send one, so `chitra show` having checked isn't enough.
        if (!m_db.mayLeaveApp(key.section(QLatin1Char('|'), 0, 0), key.section(QLatin1Char('|'), 1)))
            continue;
        endSlideshow(); // someone asked for this photo, not the next one
        openViewerForKeys({key});
        return;
    }
}

void Backend::showViewerAssets(QVector<LightAsset> assets, int index, bool detached) {
    if (assets.isEmpty())
        return;
    cancelSearch();
    m_mapViewerAssets = std::move(assets);
    m_viewerDetached = detached;
    m_viewerOpen = true;
    m_viewerIndex = qBound(0, index, int(m_mapViewerAssets.size()) - 1);
    const LightAsset &a = m_mapViewerAssets.at(m_viewerIndex);
    m_viewer = AssetLocator{a.compositeKey(), a.localDay, a.captureEpochMs};

    if (canDownload())
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);

    noteViewerPhoto();
    prepareViewerMedia();
    emit viewerChanged();
}

void Backend::requestMapThumbnails(const QStringList &compositeKeys, bool drawer) {
    if (!m_icloudSource || !m_icloudSource->isRunning() || compositeKeys.isEmpty())
        return;
    QList<QPair<QString, QString>> photos;
    for (const QString &key : compositeKeys) {
        const int sep = key.indexOf(QLatin1Char('|'));
        if (sep <= 0)
            continue;
        const QString sid = key.left(sep);
        if (sid == QLatin1String("icloud") || sid == QLatin1String("icloud_shared"))
            photos.push_back({sid, key.mid(sep + 1)});
    }
    // On screen now, so not behind exports on m_ioPool.
    requestMissingThumbs(m_viewportPool, drawer ? m_mapDrawerLookup : m_mapLookup, std::move(photos), true);
}

void Backend::closeViewer() {
    // Clear any armed post-empty-reload reopen even when the viewer is already closed (e.g. switching to Places).
    m_pendingUploadViewer = {};
    if (!m_viewerOpen)
        return;
    resetViewerZoomFetch();
    m_viewerOpen = false;
    // Whatever closes the viewer ends the slideshow in it; the viewer is already closed when
    // that is announced, so its images don't reload on the way out.
    endSlideshow();
    m_viewer = {};
    m_mapViewerAssets.clear();
    m_viewerDetached = false;
    m_viewerContentW = 0;
    m_viewerContentH = 0;
    m_viewerDisplayW = 0;
    m_viewerDisplayH = 0;
    setViewerImageError({});
    clearViewerMedia(true);
    dropViewerReadAhead();
    // Full-size viewer images are tens of MB each; reopening decodes from the disk cache.
    if (m_imageProvider)
        m_imageProvider->releaseDisplayCache();
    emit viewerContentChanged();
    emit viewerOriginalChanged();
    emit viewerChanged();
}

void Backend::resetViewerZoomFetch() {
    if (m_viewerOriginalLoading && !m_viewerOriginalKey.isEmpty()) {
        // The same original download may be an export, a copy or a drag-out. Cancelling it
        // here would fail that transfer too.
        if (!transferWaitsFor(m_viewerOriginalKey, CacheTier::Original)) {
            const int sep = m_viewerOriginalKey.indexOf(QLatin1Char('|'));
            if (sep > 0)
                cancelAssetFromSource(m_viewerOriginalKey.left(sep), m_viewerOriginalKey.mid(sep + 1),
                                      CacheTier::Original);
        }
    }
    m_viewerOriginalLoading = false;
    m_viewerOriginalChecking = false;
    m_viewerOriginalReady = false;
    m_viewerOriginalFailed = false;
    m_viewerOriginalKey.clear();
    ++m_viewerProbeGen;
    ++m_viewerOriginalGen;
}

void Backend::noteViewerPhoto(bool userStep) {
    resetViewerZoomFetch();
    setViewerImageError({});
    const auto asset = currentViewerLightAsset();
    m_viewerContentW = asset ? qMax(0, asset->width) : 0;
    m_viewerContentH = asset ? qMax(0, asset->height) : 0;
    m_viewerDisplayW = 0;
    m_viewerDisplayH = 0;
    // The previous photo's open HEIC and decoded tiles (up to 64 MiB) are no use now.
    m_ioPool.start([] { region::releaseCaches(); });
    dropViewerReadAhead();
    if (m_viewerOpen) {
        scheduleViewerContentProbe();
        // Only a step of the user's reads ahead: a sync that replaced the photo may come
        // while the window is hidden.
        if (userStep)
            m_viewerPrefetchTimer.start();
    }
    emit viewerContentChanged();
    emit viewerOriginalChanged();
}

// Once the viewer has settled on a photo: the next and previous photos, in the order the
// viewer steps through (the grid's sort, album or filter), from the rows in memory, which
// every reload refreshes. Not in a Places list: it keeps copies of its photos from when
// it opened. Videos are skipped: the player replaces their still, and their data is far
// too big to fetch on a guess.
void Backend::readViewerNeighboursAhead() {
    const auto current = currentViewerLightAsset();
    // A slideshow reads its own next photo ahead, at the screen's size.
    if (!current || !m_imageProvider || !m_mapViewerAssets.isEmpty() || m_slideshowRunning)
        return;
    QVector<ThumbImageProvider::DisplayPrefetch> neighbours;
    // The way the user is stepping first: with large images only that one fits.
    for (const int delta : {m_viewerStepDirection, -m_viewerStepDirection}) {
        const int i = m_viewerIndex + delta;
        if (!m_rowModel.isLoaded(i))
            continue;
        LightAsset asset = m_rowModel.assetDetail(i);
        if (!asset.isVideo())
            neighbours.push_back({viewerImageUrl(asset, QStringLiteral("display")), std::move(asset)});
    }
    m_imageProvider->prefetchDisplay(viewerImageUrl(*current, QStringLiteral("display")), neighbours);
}

// The one place the read-ahead pair is dropped: every step, reload, close and hide.
void Backend::dropViewerReadAhead() {
    m_viewerPrefetchTimer.stop();
    if (m_imageProvider)
        m_imageProvider->prefetchDisplay({}, {});
}

bool Backend::viewerReadAheadPending() const {
    return m_viewerPrefetchTimer.isActive() || (m_imageProvider && m_imageProvider->readAheadPending());
}

void Backend::scheduleViewerContentProbe() {
    const auto asset = currentViewerLightAsset();
    if (!asset || !m_viewerOpen)
        return;
    const int gen = ++m_viewerProbeGen;
    const QSize meta(asset->width, asset->height);
    const bool edited = asset->isEdited();
    QPointer<Backend> self(this);
    // ~Backend waits for m_ioPool before m_cache goes away.
    const CacheManager *cache = &m_cache;
    m_ioPool.start([self, cache, gen, meta, edited, a = *asset] {
        if (!self)
            return;
        const CacheManager::ViewerPaths paths = cache->lookupViewerPaths(a.sourceId, a.assetId);
        const QString &displayPath = paths.displayPath;
        const QString originalPath = edited ? QString() : paths.originalPath;
        const QSize display = displayPath.isEmpty() ? QSize() : region::orientedSize(displayPath);
        const QSize original = originalPath.isEmpty() ? QSize() : region::orientedSize(originalPath);
        QSize content = meta;
        if (edited && display.isValid()) {
            content = display;
        } else if (original.isValid()) {
            content = original;
        } else if (display.isValid() && meta.width() > 0 && meta.height() > 0
                   && display.width() > 0 && display.height() > 0) {
            const double metaRatio = double(meta.width()) / meta.height();
            const double dispRatio = double(display.width()) / display.height();
            const double swapped = double(meta.height()) / meta.width();
            if (std::abs(swapped - dispRatio) + 0.02 < std::abs(metaRatio - dispRatio))
                content = meta.transposed();
        } else if (display.isValid()) {
            content = display;
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, gen, content, display] {
                if (!self || gen != self->m_viewerProbeGen || !self->m_viewerOpen)
                    return;
                const int cw = content.isValid() ? content.width() : self->m_viewerContentW;
                const int ch = content.isValid() ? content.height() : self->m_viewerContentH;
                const int dw = display.isValid() ? display.width() : self->m_viewerDisplayW;
                const int dh = display.isValid() ? display.height() : self->m_viewerDisplayH;
                if (cw == self->m_viewerContentW && ch == self->m_viewerContentH
                    && dw == self->m_viewerDisplayW && dh == self->m_viewerDisplayH)
                    return;
                self->m_viewerContentW = cw;
                self->m_viewerContentH = ch;
                self->m_viewerDisplayW = dw;
                self->m_viewerDisplayH = dh;
                emit self->viewerContentChanged();
            },
            Qt::QueuedConnection);
    });
}

void Backend::requestViewerOriginal() {
    const auto asset = currentViewerLightAsset();
    // A file waiting to upload has no original in iCloud yet; the viewer shows the file itself.
    if (!asset || asset->isEdited() || asset->isVideo() || asset->sourceId == QLatin1String("upload"))
        return;
    const QString key = asset->compositeKey();
    if (m_viewerOriginalKey == key
        && (m_viewerOriginalFailed || m_viewerOriginalReady || m_viewerOriginalLoading || m_viewerOriginalChecking))
        return;
    m_viewerOriginalKey = key;
    m_viewerOriginalChecking = true;
    m_viewerOriginalLoading = false;
    m_viewerOriginalReady = false;
    m_viewerOriginalFailed = false;
    const int gen = ++m_viewerOriginalGen;
    QPointer<Backend> self(this);
    const CacheManager *cache = &m_cache;
    // Whether the original is already cached is a catalog query plus a stat(): off the
    // GUI thread. libheif loads right after, while the download (if any) runs.
    m_ioPool.start([self, cache, gen, a = *asset] {
        if (!self)
            return;
        const QString path = cache->lookupViewerPaths(a.sourceId, a.assetId).originalPath;
        QMetaObject::invokeMethod(
            self.data(),
            [self, gen, cached = !path.isEmpty(), a] {
                if (!self || gen != self->m_viewerOriginalGen || !self->m_viewerOpen)
                    return;
                self->m_viewerOriginalChecking = false;
                if (cached) {
                    self->m_viewerOriginalReady = true;
                    emit self->viewerOriginalChanged();
                    self->scheduleViewerContentProbe();
                    return;
                }
                if (!self->m_icloudSource || !self->m_icloudSource->isRunning() || !self->canDownload()) {
                    self->m_viewerOriginalFailed = true;
                    emit self->viewerOriginalChanged();
                    return;
                }
                self->m_viewerOriginalLoading = true;
                emit self->viewerOriginalChanged();
                // A sidecar that is already gone fails this synchronously, before we return.
                self->requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Original, true);
            },
            Qt::QueuedConnection);
        region::preloadHeif();
    });
}

void Backend::stepViewer(int delta, bool picked) {
    if (!m_viewerOpen)
        return;
    m_viewerStepDirection = delta < 0 ? -1 : 1;
    if (!m_mapViewerAssets.isEmpty()) {
        const int next = qBound(0, m_viewerIndex + delta, int(m_mapViewerAssets.size()) - 1);
        if (next == m_viewerIndex)
            return;
        m_viewerIndex = next;
        const LightAsset &a = m_mapViewerAssets.at(next);
        m_viewer = AssetLocator{a.compositeKey(), a.localDay, a.captureEpochMs};
        if (canDownload())
            requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Display, true);
        noteViewerPhoto();
        prepareViewerMedia();
        emit viewerChanged();
        return;
    }
    if (m_rowModel.totalAssets() == 0)
        return;
    const int next = qBound(0, m_viewerIndex + delta, m_rowModel.totalAssets() - 1);
    if (next == m_viewerIndex || !m_rowModel.isLoaded(next))
        return;
    m_viewerIndex = next;
    m_focusedIndex = next;

    const GridPhoto a = m_rowModel.assetRef(next);
    m_viewer = m_rowModel.locatorAt(next);
    m_focused = m_viewer;
    m_focusPicked = picked;
    m_pendingUploadFocus = {};
    m_pendingUploadViewer = {};
    if (canDownload())
        requestAssetFromSource(a.sourceId(), a.assetId(), CacheTier::Display, true);

    noteViewerPhoto();
    prepareViewerMedia();
    emit viewerChanged();
    emit focusChanged();
    const int row = m_rowModel.rowForAssetIndex(next);
    if (row >= 0)
        emit scrollToRowRequested(row);
}

QVariantMap Backend::viewerAssetAt(int index) const {
    if (!m_viewerOpen)
        return {};
    if (!m_mapViewerAssets.isEmpty()) {
        if (index < 0 || index >= m_mapViewerAssets.size())
            return {};
        return lightAssetToViewerMap(m_mapViewerAssets.at(index));
    }
    return m_rowModel.isLoaded(index) ? m_rowModel.assetAt(index) : QVariantMap();
}

int Backend::slideshowIntervalMs() const {
    return qRound(m_config.value(QStringLiteral("slideshow.interval_s")).toDouble() * 1000);
}

void Backend::startSlideshow() {
    if (m_slideshowRunning)
        return;
    // Set first, so the viewer opened below never starts fetching a video's clip.
    m_slideshowRunning = true;
    m_slideshowOpenedViewer = !m_viewerOpen;
    if (m_slideshowOpenedViewer) {
        // Where Return would open the viewer; no history step, as the slideshow isn't a place.
        // A focused photo not read from the catalog yet (just after End) can't start one.
        const int start = m_focusedIndex >= 0 ? m_focusedIndex : 0;
        if (m_activeView == QLatin1String("map") || !m_rowModel.isLoaded(start)) {
            m_slideshowRunning = false;
            return;
        }
        openViewerAt(start);
    } else {
        // The slideshow shows the display image: a zoomed photo's original isn't needed, nor
        // the viewer's read-ahead.
        resetViewerZoomFetch();
        dropViewerReadAhead();
        emit viewerOriginalChanged();
        clearViewerMedia(true);
    }
    if (!m_opts.portalService.isEmpty()) {
        m_idleInhibitor = std::make_unique<IdleInhibitor>(QDBusConnection::sessionBus(), m_opts.portalService,
                                                          tr("Slideshow"));
    }
    emit slideshowChanged();
}

void Backend::stopSlideshow(const QString &notice) {
    if (!m_slideshowRunning)
        return;
    if (m_slideshowOpenedViewer) {
        closeViewer(); // the grid already follows the photo the slideshow stopped on
    } else {
        endSlideshow();
        prepareViewerMedia();
    }
    if (!notice.isEmpty())
        setNotice(notice);
}

void Backend::endSlideshow() {
    if (!m_slideshowRunning)
        return;
    m_slideshowRunning = false;
    m_idleInhibitor.reset(); // releases the inhibition, also one the portal hasn't granted yet
    emit slideshowChanged();
}

namespace {
// Runs on m_ioPool: grid snapshots omit original/edited checksums (#537).
QString resolveVideoFileOnWorker(const CatalogDb &db, const CacheManager &cache,
                                 const QString &sourceId, const QString &assetId, bool isVideo) {
    const QString key = sourceId + QLatin1Char('|') + assetId;
    if (const QString cached = cache.lookupPath(key, CacheTier::Video); !cached.isEmpty())
        return cached;
    if (isVideo) {
        if (const auto full = db.getAsset(sourceId, assetId); full && !full->originalChecksum.isEmpty()) {
            if (const QString orig = cache.lookupPath(full->originalChecksum, CacheTier::Original); !orig.isEmpty())
                return orig;
        }
        if (const QString orig = cache.lookupPath(key, CacheTier::Original); !orig.isEmpty())
            return orig;
    }
    return {};
}

// Notes the file as used, so that making room for the export's downloads doesn't evict it first.
QString resolveExportableFileOnWorker(const CatalogDb &db, const CacheManager &cache,
                                      const LightAsset &asset, const CatalogDb *reader = nullptr) {
    const CatalogDb &readDb = reader ? *reader : db;
    const auto stored = readDb.getAsset(asset.sourceId, asset.assetId);
    const QString &origChecksum = stored ? stored->originalChecksum : asset.originalChecksum;
    if (!origChecksum.isEmpty()) {
        if (const QString p = cache.lookupPath(origChecksum, CacheTier::Original, true, reader); !p.isEmpty())
            return p;
    }
    return cache.lookupPath(asset.compositeKey(), CacheTier::Original, true, reader);
}

struct ResolvedConvertSource {
    QString path;
    CacheTier tier = CacheTier::Original;
    QStringList exifFallbackPaths;
};

// The export's own copy of a combined PDF's page (a reflink where the disk can), or the cached
// file itself when it can't be made.
QString stagePdfPage(const QTemporaryDir &dir, int index, const QString &srcPath) {
    if (srcPath.isEmpty() || !dir.isValid())
        return srcPath;
    const QString dest = dir.filePath(QString::number(index) + QLatin1Char('.') + QFileInfo(srcPath).suffix());
    return dragout::placeFile(srcPath, dest, nullptr) ? dest : srcPath;
}

// Picks the best source for a converted export (JPEG, PNG, TIFF, PDF):
//  - edited photos use Edited, their full-size picture as Apple Photos rendered it;
//  - those this computer can't read (RAW or HEIC without their plugin) use Display;
//  - the others use Original (full resolution), falling back to a cached Display if a
//    Shared Album item has no original checksum;
//  - collects all other cached renditions (Original, Display, Thumb) in priority order as
//    EXIF fallback candidates without triggering downloads or altering Display pixels.
ResolvedConvertSource resolveConvertedSourceOnWorker(const CatalogDb &db, const CacheManager &cache,
                                                     const LightAsset &asset, bool wantExif,
                                                     const CatalogDb *reader = nullptr) {
    ResolvedConvertSource out;
    const CatalogDb &readDb = reader ? *reader : db;
    const auto stored = readDb.getAsset(asset.sourceId, asset.assetId);
    const QString key = asset.compositeKey();
    const QString &origCs = stored ? stored->originalChecksum : asset.originalChecksum;
    const QString &editCs = stored ? stored->editedChecksum : asset.editedChecksum;
    const QString &thumbCs = stored ? stored->thumbChecksum : asset.thumbChecksum;
    const bool edited = stored ? stored->isEdited() : asset.isEdited();
    const bool rendered = edited || !exporting::canDecode(stored ? stored->filename : asset.filename);

    const auto lookupTier = [&](const QString &cs, CacheTier tier) -> QString {
        if (!cs.isEmpty()) {
            if (const QString p = cache.lookupPath(cs, tier, true, reader); !p.isEmpty())
                return p;
        }
        return cache.lookupPath(key, tier, true, reader);
    };

    if (rendered) {
        out.tier = edited ? CacheTier::Edited : CacheTier::Display;
        out.path = lookupTier(editCs, out.tier);
    } else {
        out.tier = CacheTier::Original;
        out.path = lookupTier(origCs, CacheTier::Original);
        if (out.path.isEmpty() && asset.sourceId == QLatin1String("icloud_shared") && origCs.isEmpty()) {
            if (const QString disp = lookupTier(editCs, CacheTier::Display); !disp.isEmpty()) {
                out.tier = CacheTier::Display;
                out.path = disp;
            }
        }
    }

    if (wantExif) {
        const auto addFallback = [&](const QString &p) {
            if (!p.isEmpty() && p != out.path && !out.exifFallbackPaths.contains(p))
                out.exifFallbackPaths.push_back(p);
        };
        if (rendered) {
            addFallback(lookupTier(origCs, CacheTier::Original));
            addFallback(lookupTier(editCs, CacheTier::Display));
            addFallback(lookupTier(thumbCs, CacheTier::Thumb));
        } else {
            addFallback(lookupTier(editCs, CacheTier::Display));
            addFallback(lookupTier(thumbCs, CacheTier::Thumb));
        }
    }
    return out;
}

void createOpenWithCopyOnWorker(const QString &root, const QString &srcPath, const QString &name,
                                QString *copyOut, QString *errOut, QDBusUnixFileDescriptor *fdOut) {
    handout::prune(root);
    *copyOut = handout::create(root, srcPath, name, errOut);
    if (QFile file(*copyOut); !copyOut->isEmpty() && file.open(QIODevice::ReadOnly))
        fdOut->setFileDescriptor(file.handle());
}

struct ClipboardStaged {
    QList<QUrl> urls;
    QString err;
    bool outdated = false;
};

ClipboardStaged stageClipboardFilesOnWorker(const QVector<dragout::Source> &sources, const QString &root,
                                            int id, const std::atomic<int> *newest,
                                            const std::atomic<int> *removals, int before,
                                            QMutex *staging) {
    ClipboardStaged out;
    const auto outdated = [&] { return id != newest->load() || before != removals->load(); };
    // One at a time: an older copy must not sweep away the files a newer one has just put down.
    const QMutexLocker oneAtATime(staging);
    if (outdated()) {
        out.outdated = true;
        return out;
    }
    const QString batchDir = QDir(root).filePath(
        QStringLiteral("%1-%2").arg(QDateTime::currentMSecsSinceEpoch()).arg(id));
    out.urls = dragout::stageFiles(sources, batchDir, &out.err, outdated);
    if (outdated()) { // the sidecar may have emptied the folder already
        QDir(batchDir).removeRecursively();
        out.outdated = true;
        return out;
    }
    // The copy before this one goes only now, and only if this one has files to take its
    // place: until then, and after a copy that failed, the clipboard still names its files.
    const QFileInfoList batches = QDir(root).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QFileInfo &batch : batches) {
        if (out.urls.isEmpty() == (batch.absoluteFilePath() == batchDir))
            QDir(batch.absoluteFilePath()).removeRecursively();
    }
    return out;
}

// The file that goes with a copied picture, for a file manager: the one a drag gives if it is here, else shownPath,
// which the picture was read from, so that a copy never waits for a second download. No URL if it can't be written.
ClipboardStaged stageClipboardPictureOnWorker(const LightAsset &asset, const QString &shownPath,
                                              const CacheManager &cache, const QString &root, int id,
                                              const std::atomic<int> *newest, const std::atomic<int> *removals,
                                              int before, QMutex *staging) {
    dragout::Source src = dragout::resolveSource(asset, cache);
    if (src.path.isEmpty())
        src.path = shownPath;
    return stageClipboardFilesOnWorker({src}, root, id, newest, removals, before, staging);
}

QList<int> selectedIndicesInSnapshot(const CatalogSnapshot &snap, bool selectAll,
                                     const QHash<QString, AssetLocator> &selectedKeys,
                                     const std::function<bool()> &stop) {
    if (snap.ranked) {
        // Ranked searches have no date order, so resolve in one linear pass instead of O(K*N).
        QList<int> indices;
        indices.reserve(selectAll ? snap.loaded : selectedKeys.size());
        for (int i = 0; i < snap.loaded; ++i) {
            if (stop())
                return {};
            const bool inKeys = selectedKeys.contains(snap.photo(i).compositeKey());
            if (selectAll ? !inKeys : inKeys)
                indices.push_back(i);
        }
        return indices;
    }
    QList<int> keyed;
    keyed.reserve(selectedKeys.size());
    for (const AssetLocator &locator : selectedKeys) {
        if (stop())
            return {};
        const int idx = PhotoRowModel::findAssetInSnapshot(snap, locator);
        if (idx >= 0 && idx < snap.loaded)
            keyed.push_back(idx);
    }
    std::sort(keyed.begin(), keyed.end());
    if (!selectAll)
        return keyed;
    QList<int> indices;
    const int n = snap.loaded;
    indices.reserve(n);
    auto out = keyed.cbegin();
    for (int i = 0; i < n; ++i) {
        if (out != keyed.cend() && *out == i)
            ++out;
        else
            indices.push_back(i);
    }
    return indices;
}
} // namespace

void Backend::cancelViewerVideoRequest() {
    m_finishedStreamKey.clear();
    m_finishedStreamPath.clear();
    if (m_waitingVideoKey.isEmpty())
        return;
    if (m_icloudSource)
        m_icloudSource->cancelVideoStream();
    // A copy or drag-out of the same video still wants the download.
    if (!transferWaitsFor(m_waitingVideoSourceId + QLatin1Char('|') + m_waitingVideoAssetId, CacheTier::Video))
        cancelAssetFromSource(m_waitingVideoSourceId, m_waitingVideoAssetId, CacheTier::Video);
    m_waitingVideoKey.clear();
    m_waitingVideoSourceId.clear();
    m_waitingVideoAssetId.clear();
}

void Backend::clearViewerMedia(bool cancelPending) {
    m_viewerMediaGen->fetch_add(1, std::memory_order_relaxed);
    m_viewerMediaChecking = false;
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
    ++m_viewportLookupGen; // an in-flight lookup is for a viewport nobody wants any more
    m_viewportPending.reset();
    if (m_activeViewportThumbIds.isEmpty())
        return;
    if (m_icloudSource && m_icloudSource->isRunning()) {
        m_icloudSource->cancelAssetRequests({m_activeViewportThumbIds.cbegin(), m_activeViewportThumbIds.cend()},
                                            CacheTier::Thumb);
    }
    m_activeViewportThumbIds.clear();
}

void Backend::prepareViewerMedia() {
    clearViewerMedia(true);
    if (m_slideshowRunning) // a slideshow shows the still: no clip to play or fetch
        return;
    const auto maybeAsset = currentViewerLightAsset();
    if (!maybeAsset)
        return;

    const LightAsset &a = *maybeAsset;
    if (!a.isVideo() && !a.isLivePhoto())
        return;

    startViewerMediaLookup(a, false);
}

void Backend::startViewerMediaLookup(const LightAsset &a, bool wantLivePlay) {
    const int sessionGen = m_transferSessionGen;
    if (a.sourceId == QLatin1String("upload")) { // still waiting to upload: play the file itself
        if (wantLivePlay)
            m_pendingLivePlay = true;
        finishViewerMediaLookup(a, m_uploads->pathForAsset(a.assetId), sessionGen);
        return;
    }
    const std::shared_ptr<std::atomic<int>> genToken = m_viewerMediaGen;
    const int gen = genToken->fetch_add(1, std::memory_order_relaxed) + 1;
    m_viewerMediaChecking = true;
    if (wantLivePlay) {
        m_pendingLivePlay = true;
        m_viewerMediaError.clear();
    }
    QPointer<Backend> self(this);
    // Use m_viewportPool so cached video playback never waits behind large file copies on m_ioPool.
    // ~Backend waits for m_viewportPool before m_db and m_cache go away.
    const CatalogDb *db = &m_db;
    const CacheManager *cache = &m_cache;
    m_viewportPool.start([self, db, cache, genToken, gen, sessionGen, a] {
        if (!self || genToken->load(std::memory_order_relaxed) != gen)
            return;
        const QString existing = resolveVideoFileOnWorker(*db, *cache, a.sourceId, a.assetId, a.isVideo());
        if (genToken->load(std::memory_order_relaxed) != gen)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, genToken, gen, sessionGen, a, existing] {
                if (!self || gen != genToken->load(std::memory_order_relaxed) || !self->m_viewerOpen
                    || self->m_slideshowRunning)
                    return;
                self->m_viewerMediaChecking = false;
                if (existing.isEmpty() && !self->m_viewerMediaUrl.isEmpty())
                    return; // assetReady already installed a playback URL
                self->finishViewerMediaLookup(a, existing, sessionGen);
            },
            Qt::QueuedConnection);
    });
}

void Backend::finishViewerMediaLookup(const LightAsset &a, const QString &existing, int sessionGen) {
    if (!existing.isEmpty()) {
        m_viewerMediaUrl = QUrl::fromLocalFile(existing).toString();
        m_viewerMediaError.clear();
        m_viewerMediaLoading = false;
        if (m_pendingLivePlay) {
            m_pendingLivePlay = false;
            m_viewerLivePlaying = true;
        }
        emit viewerMediaChanged();
        return;
    }

    const bool retired = sessionGen != m_transferSessionGen;
    if (a.isVideo()) {
        if (!retired && m_icloudSource && m_icloudSource->isRunning() && canDownload()) {
            m_viewerMediaLoading = true;
            m_waitingVideoKey = a.compositeKey();
            m_waitingVideoSourceId = a.sourceId;
            m_waitingVideoAssetId = a.assetId;
            if (!m_icloudSource->requestVideoStream(a.assetId))
                requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Video, true);
        } else {
            m_viewerMediaError = retired ? tr("The video download was interrupted. Try again.")
                                         : unavailableDownloadReason(CacheTier::Video);
        }
        emit viewerMediaChanged();
        return;
    }

    if (m_pendingLivePlay) {
        if (!retired && m_icloudSource && m_icloudSource->isRunning() && canDownload()) {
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
            m_pendingLivePlay = false;
            m_viewerMediaLoading = false;
            m_viewerMediaError = retired ? tr("The video download was interrupted. Try again.")
                                         : unavailableDownloadReason(CacheTier::Video);
        }
        emit viewerMediaChanged();
        return;
    }

    // Live Photo: silently prefetch the small companion clip when online so press-and-hold
    // or Shift+Space starts immediately, without showing a spinner until requested.
    if (!retired && a.isLivePhoto() && m_icloudSource && m_icloudSource->isRunning()
        && m_authState == QLatin1String("authenticated")) {
        m_waitingVideoKey = a.compositeKey();
        m_waitingVideoSourceId = a.sourceId;
        m_waitingVideoAssetId = a.assetId;
        requestAssetFromSource(a.sourceId, a.assetId, CacheTier::Video, true);
    }
}

void Backend::clearViewerImageError() {
    setViewerImageError({});
}

void Backend::setViewerImageError(const QString &error) {
    if (m_viewerImageError == error)
        return;
    m_viewerImageError = error;
    emit viewerImageErrorChanged();
}

QString Backend::unavailableDownloadReason(CacheTier tier) const {
    if (!m_icloudSource || !m_icloudSource->isRunning() || m_authState == QLatin1String("offline")) {
        if (tier == CacheTier::Video) {
            const auto a = currentViewerLightAsset();
            if (a && a->isLivePhoto() && !a->isVideo())
                return tr("This Live Photo isn’t downloaded, and iCloud can’t be reached.");
            return tr("This video isn’t downloaded, and iCloud can’t be reached.");
        }
        return tr("This photo isn’t downloaded, and iCloud can’t be reached.");
    }
    return noDownloadReason();
}

// Why something can't be downloaded now, for what needs a file that isn't here.
QString Backend::noDownloadReason() const {
    if (canDownload()) // under a session that has ended since
        return tr("The download was interrupted. Try again.");
    const bool signIn = m_authState == QLatin1String("needs_login") || m_authState == QLatin1String("session_expired")
        || m_authState == QLatin1String("needs_2fa");
    if (signIn)
        return tr("Sign in to iCloud to download this.");
    // iCloud answers, but the user has to do something there first: the menu says what.
    if (m_authState == QLatin1String("account_mismatch") || m_authState == QLatin1String("adp_blocked"))
        return tr("iCloud needs attention. Open the iCloud menu to continue.");
    return tr("Can’t reach iCloud right now.");
}

// What someone is waiting on while the session resumes waits with it; when it turns out to be
// gone, those downloads won't arrive until the next sign-in, so they end now. Thumbnails keep
// waiting in the sidecar and arrive with that sign-in.
void Backend::failUnavailableDownloads() {
    ++m_transferSessionGen;
    failWaitingExports();
    if (!m_waitingClipboardKey.isEmpty()) {
        m_waitingClipboardKey.clear();
        setError(unavailableDownloadReason(CacheTier::Display));
    }
    failClipboardFiles({}, unavailableDownloadReason(CacheTier::Video));
    if (!m_openWith.waitingKey.isEmpty())
        failOpenWith(noDownloadReason());
    if (m_dragOut.active && !m_dragOut.pending.isEmpty())
        failDragOut(unavailableDownloadReason(CacheTier::Original));
    if (m_viewerOriginalLoading) {
        m_viewerOriginalLoading = false;
        m_viewerOriginalFailed = true;
        emit viewerOriginalChanged();
    }
    if (!m_waitingVideoKey.isEmpty() && m_waitingVideoKey != m_finishedStreamKey
        && (m_waitingVideoSourceId == QLatin1String("icloud")
            || m_waitingVideoSourceId == QLatin1String("icloud_shared"))) {
        if (m_icloudSource)
            m_icloudSource->cancelVideoStream();
        const auto cur = currentViewerLightAsset();
        const bool showErr = m_viewerOpen && m_viewer.key == m_waitingVideoKey
            && (m_pendingLivePlay || m_viewerMediaLoading || (cur && cur->isVideo()));
        m_waitingVideoKey.clear();
        m_waitingVideoSourceId.clear();
        m_waitingVideoAssetId.clear();
        m_viewerMediaLoading = false;
        m_viewerMediaReceivedBytes = 0;
        m_viewerMediaTotalBytes = 0;
        m_pendingLivePlay = false;
        m_viewerLivePlaying = false;
        if (showErr)
            m_viewerMediaError = tr("The video download was interrupted. Try again.");
        emit viewerMediaChanged();
    }
    if (m_imageProvider) {
        const QString reason = unavailableDownloadReason(CacheTier::Display);
        QStringList failed = m_imageProvider->failWaitersForSourceTier(
            QStringLiteral("icloud"), CacheTier::Display, reason);
        failed += m_imageProvider->failWaitersForSourceTier(
            QStringLiteral("icloud_shared"), CacheTier::Display, reason);
        if (m_viewerOpen && failed.contains(m_viewer.key))
            setViewerImageError(reason);
    }
}

void Backend::retryViewerMedia() {
    const auto a = currentViewerLightAsset();
    if (!a)
        return;
    if (a->isVideo())
        prepareViewerMedia();
    else if (a->isLivePhoto())
        startLivePhotoPlayback();
}

void Backend::fallbackViewerStream() {
    if (!m_viewerOpen || !m_viewerMediaUrl.startsWith(QLatin1String("http://127.0.0.1:"))
        || m_waitingVideoKey != m_viewer.key)
        return;
    m_icloudSource->cancelVideoStream();
    m_finishedStreamKey.clear();
    m_viewerMediaUrl.clear();
    m_viewerMediaError.clear();
    if (m_icloudSource->isRunning() && canDownload()) {
        m_viewerMediaLoading = true;
        requestAssetFromSource(m_waitingVideoSourceId, m_waitingVideoAssetId, CacheTier::Video, true);
    } else {
        m_waitingVideoKey.clear();
        m_waitingVideoSourceId.clear();
        m_waitingVideoAssetId.clear();
        m_viewerMediaLoading = false;
        m_viewerMediaError = unavailableDownloadReason(CacheTier::Video);
    }
    emit viewerMediaChanged();
}

void Backend::startLivePhotoPlayback() {
    const auto maybeAsset = currentViewerLightAsset();
    if (!maybeAsset)
        return;
    const LightAsset &a = *maybeAsset;
    if (!a.isLivePhoto() || a.isVideo())
        return;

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
    if (m_viewerMediaChecking) {
        m_pendingLivePlay = true;
        m_viewerMediaError.clear();
        return;
    }
    if (m_waitingVideoKey == a.compositeKey() && m_icloudSource && m_icloudSource->isRunning() && canDownload()) {
        m_pendingLivePlay = true;
        m_viewerMediaLoading = true;
        m_viewerMediaError.clear();
        emit viewerMediaChanged();
        return;
    }
    startViewerMediaLookup(a, true);
}

void Backend::stopLivePhotoPlayback() {
    if (!m_viewerLivePlaying && !m_pendingLivePlay && !m_viewerMediaLoading)
        return;
    m_viewerLivePlaying = false;
    m_pendingLivePlay = false;
    if (m_viewerOpen && m_rowModel.isLoaded(m_viewerIndex)
        && !m_rowModel.assetRef(m_viewerIndex).isVideo()) {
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
    // Any explicit focus action supersedes a displaced placeholder waiting for upload_state done.
    m_pendingUploadFocus = {};
    // Before its photo has loaded (startup), focus is kept by index and keyed once it arrives.
    const AssetLocator locator = m_rowModel.locatorAt(clamped);
    if (m_focusedIndex == clamped && m_focused.key == locator.key)
        return;
    m_focusedIndex = clamped;
    m_focused = locator;
    m_focusPicked = false;
    const int row = m_rowModel.rowForAssetIndex(clamped);
    if (row >= 0)
        updateActiveMonthForRow(row);
    emit focusChanged();
}

void Backend::pickIndex(int flatIndex) {
    setFocusedIndex(flatIndex);
    m_focusPicked = true;
}

void Backend::moveFocus(int delta) {
    if (m_rowModel.totalAssets() == 0)
        return;
    const int next = qBound(0, (m_focusedIndex < 0 ? 0 : m_focusedIndex) + delta, m_rowModel.totalAssets() - 1);
    pickIndex(next);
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
    pickIndex(next);
    const int row = m_rowModel.rowForAssetIndex(next);
    if (row >= 0)
        emit scrollToRowRequested(row);
}

void Backend::moveFocusPage(int deltaPages) {
    moveFocusRow(deltaPages * 5);
}

void Backend::moveFocusHome(bool picked) {
    if (m_rowModel.totalAssets() == 0)
        return;
    pickIndex(0);
    m_focusPicked = picked;
    updateActiveMonthForRow(0);
    emit scrollToRowRequested(0);
}

void Backend::moveFocusEnd() {
    const int total = m_rowModel.totalAssets();
    if (total == 0)
        return;
    pickIndex(total - 1);
    const int lastRow = m_rowModel.rowCount() - 1;
    if (lastRow >= 0) {
        updateActiveMonthForRow(lastRow);
        emit scrollToRowRequested(lastRow);
    }
}

int Backend::jumpToYearMonth(int year, int month) {
    const int rowCount = m_rowModel.rowCount();
    if (rowCount == 0)
        return -1;
    endRunningSearch();
    emit searchLeft();
    const int row = qBound(0, m_rowModel.firstRowForYearMonth(year, month), rowCount - 1);
    // The month's first photo, not its first row's: in All, a row can start in the month before.
    const int first = m_rowModel.firstIndexForYearMonth(year, month);
    if (first >= 0)
        setFocusedIndex(first);
    m_focusPicked = false;
    return row;
}

int Backend::jumpToYear(int year) {
    const int rowCount = m_rowModel.rowCount();
    if (rowCount == 0)
        return -1;
    endRunningSearch();
    emit searchLeft();
    const int row = qBound(0, m_rowModel.firstRowForYear(year), rowCount - 1);
    // The year's first photo, as for a month.
    const int first = m_rowModel.firstIndexForYear(year);
    if (first >= 0)
        setFocusedIndex(first);
    m_focusPicked = false;
    return row;
}

int Backend::jumpToNearby() {
    const int row = m_rowModel.nearbyHeadingRow();
    if (row < 0)
        return -1;
    endRunningSearch();
    emit searchLeft();
    setFocusedIndex(m_rowModel.snapshot()->nearbyFrom);
    m_focusPicked = false;
    return row;
}

QVariantMap Backend::describeDate(const QString &text) const {
    const QLocale locale;
    const DateQuery query = parseDateQuery(text, locale);
    return {{QStringLiteral("valid"), query.isValid()},
            {QStringLiteral("error"), query.kind == DateQuery::Unrecognized || query.kind == DateQuery::Invalid},
            {QStringLiteral("text"), describeDateQuery(query, locale)}};
}

bool Backend::goToDate(const QString &text) {
    const QLocale locale;
    const DateQuery query = parseDateQuery(text, locale);
    if (!query.isValid() || m_awaitingFirstPart)
        return false;
    // The last jump's notice no longer applies. A new one waits while an error (an export's
    // failures) is up: it would replace the error unread.
    if (!m_dateNotice.isEmpty() && m_noticeMessage == m_dateNotice) {
        m_noticeTimer.stop();
        m_noticeMessage.clear();
        emit noticeChanged();
    }
    const auto notify = [this](const QString &message) {
        m_dateNotice = message;
        if (m_errorMessage.isEmpty() && m_exportFailures.isEmpty())
            setNotice(message);
    };
    bool earlier = false;
    const int index = m_rowModel.indexOnOrAfterDay(query.firstLocalDay(), &earlier);
    if (index < 0) {
        notify(tr("No photos here have a date."));
        return true;
    }
    recordNavigation();
    // Years and Months have no single photo to focus: open the day, as a month card does.
    if (gridGranularity() == QLatin1String("years") || gridGranularity() == QLatin1String("months"))
        setGridGranularity(QStringLiteral("days"));
    setFocusedIndex(index);
    m_focusPicked = false;
    int row = m_rowModel.rowForAssetIndex(index);
    if (row > 0 && m_rowModel.rowAt(row - 1).isHeader)
        --row; // the day's heading at the top
    m_viewportTopRow = row;
    m_viewportTopOffset = 0;
    // The grid prioritises the thumbnails it then shows (viewportPrioTimer), as after any jump.
    emit navigationPositionRequested(row, 0, 0, true);

    const int day = m_rowModel.localDayAt(index);
    if (day < query.firstLocalDay() || day > query.lastLocalDay()) {
        const QString landed = locale.toString(QDate(day / 10000, day / 100 % 100, day % 100), QLocale::LongFormat);
        const QString asked = describeDateQuery(query, locale);
        notify(earlier ? tr("No photos from %1 or later. Showing the closest earlier day, %2.").arg(asked, landed)
                       : tr("No photos from %1. Showing the next day with photos, %2.").arg(asked, landed));
    }
    return true;
}

void Backend::setGridGranularity(const QString &granularity) {
    if (!m_rowModel.ranked())
        applyGridGranularity(granularity);
}

void Backend::applyGridGranularity(const QString &granularity) {
    const QString norm = (granularity == QLatin1String("years")
                          || granularity == QLatin1String("months")
                          || granularity == QLatin1String("all"))
        ? granularity
        : QStringLiteral("days");
    if (m_gridGranularity == norm)
        return;
    m_gridGranularity = norm;
    // (also while a search's photos are on screen, which it doesn't change)
    m_rowModel.setDenseMode(norm == QLatin1String("all"));
    if (norm == QLatin1String("years") || norm == QLatin1String("months"))
        cancelActiveViewportThumbs(); // the grid is hidden: a lookup in flight is for nobody
    rebuildSummariesIfActive();
    emit gridGranularityChanged();
}

void Backend::setDaysTileZoom(double zoom) {
    const double clamped = grid::clampZoom(zoom);
    if (std::abs(m_daysTileZoom - clamped) < 1e-4)
        return;
    m_daysTileZoom = clamped;
    m_settings->setValue(QStringLiteral("ui/days_tile_zoom"), clamped);
    emit tileZoomChanged();
}

void Backend::setAllTileZoom(double zoom) {
    const double clamped = grid::clampZoom(zoom);
    if (std::abs(m_allTileZoom - clamped) < 1e-4)
        return;
    m_allTileZoom = clamped;
    m_settings->setValue(QStringLiteral("ui/all_tile_zoom"), clamped);
    emit tileZoomChanged();
}

void Backend::resetTileZoom(const QString &mode) {
    if (mode == QLatin1String("all"))
        setAllTileZoom(1.0);
    else
        setDaysTileZoom(1.0);
}

void Backend::setSidebarWidth(int width) {
    const int clamped = width > 0 ? qBound(180, width, 400) : 0;
    if (m_sidebarWidth == clamped)
        return;
    m_sidebarWidth = clamped;
    m_settings->setValue(QStringLiteral("ui/sidebar_width"), clamped);
    emit sidebarWidthChanged();
}

void Backend::resetSidebarWidth() {
    setSidebarWidth(0);
}

QVariantMap Backend::computeGridLayout(bool dense, double usableWidth, double screenWidth, double dpr, double zoom) const {
    return grid::toVariantMap(grid::computeMetrics(dense, usableWidth, screenWidth, dpr, zoom));
}

int Backend::steppedGridColumns(int currentColumns, int dir, int minColumns, int maxColumns,
                                int autoColumns) const {
    return grid::steppedColumns(currentColumns, dir, minColumns, maxColumns, autoColumns);
}

double Backend::zoomForGridColumns(bool dense, int columns, double usableWidth, double screenWidth, double dpr) const {
    return grid::zoomForColumns(dense, columns, usableWidth, screenWidth, dpr);
}

QVariantMap Backend::computeMonthCardLayout(double usableWidth, double screenWidth, double dpr) const {
    return grid::toVariantMap(grid::computeMonthCards(usableWidth, screenWidth, dpr));
}

QVariantMap Backend::computeYearCardLayout(double usableWidth) const {
    return grid::toVariantMap(grid::computeYearCards(usableWidth));
}

void Backend::setTimelineStyle(const QString &style) {
    const QString norm = (style == QLatin1String("heatmap"))
        ? QStringLiteral("heatmap")
        : QStringLiteral("fisheye");
    if (m_timelineStyle == norm)
        return;
    m_timelineStyle = norm;
    m_settings->setValue(QStringLiteral("ui/timeline_style"), norm);
    emit timelineStyleChanged();
}

void Backend::toggleTimelineStyle() {
    setTimelineStyle(m_timelineStyle == QLatin1String("heatmap") ? QStringLiteral("fisheye") : QStringLiteral("heatmap"));
}

void Backend::setHeatmapPinned(bool pinned) {
    if (m_heatmapPinned == pinned)
        return;
    m_heatmapPinned = pinned;
    m_settings->setValue(QStringLiteral("ui/heatmap_pinned"), pinned);
    emit heatmapPinnedChanged();
}

void Backend::setMediaTypesOpen(bool open) {
    if (m_mediaTypesOpen == open)
        return;
    m_mediaTypesOpen = open;
    m_settings->setValue(QStringLiteral("ui/media_types_open"), open);
    emit sidebarSectionsChanged();
}

void Backend::setUtilitiesOpen(bool open) {
    if (m_utilitiesOpen == open)
        return;
    m_utilitiesOpen = open;
    m_settings->setValue(QStringLiteral("ui/utilities_open"), open);
    emit sidebarSectionsChanged();
}

void Backend::rebuildSummariesIfActive() {
    const QString shown = gridGranularity();
    const bool years = shown == QLatin1String("years");
    if (!years && shown != QLatin1String("months")) {
        forgetLooks();
        m_summariesOf.clear();
        if (!m_yearSummaries.isEmpty() || !m_monthSummaries.isEmpty()) {
            m_yearSummaries.clear();
            m_monthSummaries.clear();
            emit summariesChanged();
        }
        return;
    }
    if (m_looksState == Looks::None)
        readLooks();
    // No picture shows only to be replaced by a better one: new cards have none until it is known how the photos
    // look, and those on screen stay as they are.
    const bool known = m_looksState == Looks::Known;
    if (!known && m_summariesOf == shown)
        return;
    m_summariesOf = shown;
    m_yearSummaries = years ? m_rowModel.buildYearSummaries(&m_looks, known) : QVariantList();
    m_monthSummaries = years ? QVariantList() : m_rowModel.buildMonthSummaries(&m_looks, known);
    emit summariesChanged();
}

void Backend::readLooks() {
    if (m_opts.demo || !m_hasIndex) {
        m_looksState = Looks::Known;
        return;
    }
    const SnapshotPtr snapshot = m_rowModel.snapshot();
    if (!snapshot || !m_snapshotComplete)
        return; // this thread still fills it, so no other may read it: LoadDone comes here again
    m_looksState = Looks::Reading;
    m_ioPool.start([this, read = ++m_looksRead, snapshot, dataDir = m_opts.dataDir] { // ~Backend waits for m_ioPool
        const auto stopped = [this, read] { return read != m_looksRead || m_stopping; };
        IndexReader index(dataDir);
        index.setStop(stopped);
        std::vector<PhotoLook> looks;
        if (index.open(false)) {
            PhotoKeys photos;
            for (int i = 0; i < snapshot->loaded; ++i) {
                const GridPhoto photo = snapshot->photo(i);
                photos.add(photo.source(), photo.field(GridText::AssetId));
            }
            index.readLooks(photos, &looks);
        }
        if (stopped())
            return;
        QMetaObject::invokeMethod(this, [this, read, looks = std::move(looks)]() mutable {
            if (read != m_looksRead)
                return;
            m_looks = std::move(looks);
            m_looksState = Looks::Known;
            rebuildSummariesIfActive();
        }, Qt::QueuedConnection);
    });
}

void Backend::forgetLooks() {
    ++m_looksRead;
    m_looksState = Looks::None;
    m_looks = {};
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
    if (!m_rowModel.isLoaded(flatIndex))
        return;
    const AssetLocator locator = m_rowModel.locatorAt(flatIndex);
    noteExplicitSelectionEdit(locator.key);
    if (m_selectedKeys.contains(locator.key))
        m_selectedKeys.remove(locator.key);
    else
        m_selectedKeys.insert(locator.key, locator);
    m_lastSelectedAnchor = locator;
    dropEmptySelectAll();
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::toggleSelectedWithCurrent(int flatIndex) {
    if (selectedCount() == 0 && m_focusPicked && m_focused.isValid()
        && flatIndex != m_focusedIndex && m_rowModel.isLoaded(flatIndex)) {
        noteExplicitSelectionEdit(m_focused.key);
        m_selectedKeys.insert(m_focused.key, m_focused);
    }
    toggleSelected(flatIndex);
}

void Backend::selectRangeTo(int flatIndex) {
    if (!m_rowModel.isLoaded(flatIndex))
        return;
    clearPendingUploadSelections();
    int anchor = m_lastSelectedAnchor.isValid() ? m_rowModel.findAsset(m_lastSelectedAnchor) : m_focusedIndex;
    if (anchor < 0)
        anchor = qMax(0, m_focusedIndex);
    const int lo = qMin(anchor, flatIndex);
    const int hi = qMax(anchor, flatIndex);
    for (int i = lo; i <= hi; ++i) {
        if (m_rowModel.isLoaded(i)) {
            const AssetLocator locator = m_rowModel.locatorAt(i);
            if (m_selectAll)
                m_selectedKeys.remove(locator.key);
            else
                m_selectedKeys.insert(locator.key, locator);
        }
    }
    m_lastSelectedAnchor = m_rowModel.locatorAt(flatIndex);
    dropEmptySelectAll();
    ++m_selectionRevision;
    emit selectionChanged();
}

bool Backend::isDaySelected(int localDay) const {
    const DayGroup day = m_rowModel.dayGroup(localDay);
    if (localDay <= 0 || day.count == 0 || !m_rowModel.isLoaded(day.first + day.count - 1))
        return false;
    if (m_selectedKeys.isEmpty())
        return m_selectAll;
    if (!m_selectAll && m_selectedKeys.size() < day.count)
        return false;
    for (int i = day.first; i < day.first + day.count; ++i) {
        if (!isSelected(i))
            return false;
    }
    return true;
}

void Backend::toggleDaySelected(int localDay) {
    const DayGroup day = m_rowModel.dayGroup(localDay);
    if (localDay <= 0 || day.count == 0 || !m_rowModel.isLoaded(day.first + day.count - 1))
        return;
    clearPendingUploadSelections();
    const bool select = !isDaySelected(localDay);
    for (int i = day.first; i < day.first + day.count; ++i) {
        const AssetLocator locator = m_rowModel.locatorAt(i);
        if (select != m_selectAll)
            m_selectedKeys.insert(locator.key, locator);
        else
            m_selectedKeys.remove(locator.key);
    }
    m_lastSelectedAnchor = m_rowModel.locatorAt(day.first);
    dropEmptySelectAll();
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::selectAll() {
    clearPendingUploadSelections();
    if (m_rowModel.loadedCount() == 0 || (m_selectAll && m_selectedKeys.isEmpty()))
        return;
    m_selectAll = true;
    m_selectedKeys.clear();
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::clearSelection() {
    clearPendingUploadSelections();
    if (m_selectedKeys.isEmpty() && !m_selectAll)
        return;
    m_selectAll = false;
    m_selectedKeys.clear();
    m_lastSelectedAnchor = {};
    ++m_selectionRevision;
    emit selectionChanged();
}

void Backend::deselect(const QStringList &keys) {
    if (m_selectAll) // its keys are the photos taken out; those gone from the view leave by themselves
        return;
    const auto before = m_selectedKeys.size();
    for (const QString &key : keys)
        m_selectedKeys.remove(key);
    if (m_selectedKeys.size() == before)
        return;
    ++m_selectionRevision;
    emit selectionChanged();
}

// For photos that stay in the view: after Select All they join the ones taken out.
void Backend::deselectKept(const QHash<QString, AssetLocator> &assets) {
    if (!m_selectAll) {
        deselect(assets.keys());
        return;
    }
    if (assets.isEmpty())
        return;
    m_selectedKeys.insert(assets);
    dropEmptySelectAll();
    ++m_selectionRevision;
    emit selectionChanged();
}

bool Backend::isSelected(int flatIndex) const {
    if (!m_rowModel.isLoaded(flatIndex))
        return false;
    if (m_selectedKeys.isEmpty())
        return m_selectAll;
    return m_selectAll != m_selectedKeys.contains(m_rowModel.compositeKeyAt(flatIndex));
}

void Backend::dropEmptySelectAll() {
    if (m_selectAll && selectedCount() == 0) {
        m_selectAll = false;
        m_selectedKeys.clear();
    }
}

QList<int> Backend::selectedIndices() const {
    // The keyed photos in grid order: the selection, or after Select All the ones taken out.
    QList<int> keyed;
    for (const AssetLocator &locator : std::as_const(m_selectedKeys)) {
        const int idx = m_rowModel.findAsset(locator);
        if (idx >= 0 && m_rowModel.isLoaded(idx))
            keyed.push_back(idx);
    }
    std::sort(keyed.begin(), keyed.end());
    if (!m_selectAll)
        return keyed;
    QList<int> indices;
    const int n = m_rowModel.loadedCount();
    indices.reserve(n);
    auto out = keyed.cbegin();
    for (int i = 0; i < n; ++i) {
        if (out != keyed.cend() && *out == i)
            ++out;
        else
            indices.push_back(i);
    }
    return indices;
}

void Backend::prioritizeViewport(int firstRow, int lastRow) {
    const int rowCount = m_rowModel.rowCount();
    if (rowCount == 0)
        return;

    const int lo = qBound(0, firstRow, rowCount - 1);
    const int hi = qBound(lo, lastRow, rowCount - 1);
    updateActiveMonthForRow(lo);

    if (!m_icloudSource || !m_icloudSource->isRunning())
        return;

    // Only in-memory reads here: the catalog and file checks for "is this thumbnail
    // cached yet" run on m_ioPool (#338).
    QList<ViewportThumbCandidate> candidates;
    for (int r = lo; r <= hi; ++r) {
        const PhotoRowModel::GridRow row = m_rowModel.rowAt(r);
        if (row.isHeader)
            continue;
        for (int k = 0; k < row.count; ++k) {
            const int idx = row.startIndex + k;
            if (!m_rowModel.isLoaded(idx))
                continue;
            const GridPhoto a = m_rowModel.assetRef(idx);
            const std::string_view srcId = a.source();
            if (srcId != "icloud" && srcId != "icloud_shared")
                continue;
            const QString thumbChecksum = a.string(GridText::ThumbChecksum);
            candidates.push_back({a.assetId(), thumbChecksum.isEmpty() ? a.compositeKey() : thumbChecksum});
        }
    }

    // A newer viewport replaces the one a lookup is still working for.
    const int gen = ++m_viewportLookupGen;
    m_viewportPending.reset();
    if (candidates.isEmpty()) {
        applyViewportMissing({});
        return;
    }
    if (m_viewportLookupBusy) {
        m_viewportPending = std::move(candidates); // at most one lookup in flight, one waiting
        return;
    }
    startViewportLookup(std::move(candidates), gen);
}

void Backend::startViewportLookup(QList<ViewportThumbCandidate> candidates, int gen) {
    m_viewportLookupBusy = true;
    QPointer<Backend> self(this);
    // ~Backend waits for m_viewportPool before m_cache goes away. CacheManager::lookupPath
    // without touchLru only reads, through CatalogDb's own mutex.
    const CacheManager *cache = &m_cache;
    const std::function<void()> probe = m_opts.onViewportThumbLookup;
    m_viewportPool.start([self, cache, probe, gen, candidates = std::move(candidates)] {
        if (probe)
            probe();
        QStringList missing;
        for (const ViewportThumbCandidate &c : candidates) {
            if (cache->lookupPath(c.key, CacheTier::Thumb, false).isEmpty())
                missing.push_back(c.id);
        }
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, gen, missing = std::move(missing)] {
                if (!self)
                    return;
                self->m_viewportLookupBusy = false;
                if (gen == self->m_viewportLookupGen)
                    self->applyViewportMissing(missing);
                if (self->m_viewportPending) {
                    QList<ViewportThumbCandidate> next = std::move(*self->m_viewportPending);
                    self->m_viewportPending.reset();
                    self->startViewportLookup(std::move(next), self->m_viewportLookupGen);
                }
            },
            Qt::QueuedConnection);
    });
}

void Backend::applyViewportMissing(const QStringList &missingICloudIds) {
    if (!m_icloudSource || !m_icloudSource->isRunning())
        return;

    const QSet<QString> currentMissingSet(missingICloudIds.cbegin(), missingICloudIds.cend());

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
    m_activeViewportThumbIds = currentMissingSet;

    if (!missingICloudIds.isEmpty())
        m_icloudSource->requestAssets(missingICloudIds, CacheTier::Thumb, true);
}

// A focused, open or selected placeholder stays so as the photo that replaces it: the next
// reload finds the new key (by date, else by a scan), wherever iCloud put the photo. Pending
// intent is also kept across reloads that overtake upload_state or finish before the replacement
// lands in the snapshot (#795), unless superseded by an explicit user action.
void Backend::followUploadedPhoto(qint64 uploadId, const QString &assetId) {
    m_lastReplacedUploadId = uploadId;
    const QString from = QStringLiteral("upload|u%1").arg(uploadId);
    const QString to = QStringLiteral("icloud|") + assetId;
    m_terminalUploadKeys.remove(from);
    if (m_focused.key == from) {
        if (!m_pendingUploadFocus.active())
            m_pendingUploadFocus = {from, to, m_focused, m_focusPicked};
        m_focused.key = to;
    } else if (m_pendingUploadFocus.uploadKey == from) {
        m_pendingUploadFocus.targetKey = to;
        const int toIdx = findPendingUploadTarget(to, m_pendingUploadFocus.hint);
        if (toIdx >= 0) {
            m_focusedIndex = toIdx;
            m_focused = m_rowModel.locatorAt(toIdx);
            m_focusPicked = m_pendingUploadFocus.picked;
            m_pendingUploadFocus = {};
            const int row = m_rowModel.rowForAssetIndex(toIdx);
            if (row >= 0)
                updateActiveMonthForRow(row);
            emit focusChanged();
        }
    }

    if (m_viewerOpen && m_mapViewerAssets.isEmpty() && m_viewer.key == from) {
        if (!m_pendingUploadViewer.active())
            m_pendingUploadViewer = {from, to, m_viewer, false};
        m_viewer.key = to;
        m_viewerReplacedKey = from; // so the next reload sets the viewer up for the new photo
    } else if (m_pendingUploadViewer.uploadKey == from) {
        m_pendingUploadViewer.targetKey = to;
        const int toIdx = findPendingUploadTarget(to, m_pendingUploadViewer.hint);
        if (toIdx >= 0) {
            const bool reopen = m_pendingUploadViewer.reopen;
            m_pendingUploadViewer = {};
            if (reopen && !m_viewerOpen) {
                openViewerAt(toIdx);
            } else if (m_viewerOpen && m_mapViewerAssets.isEmpty()) {
                m_viewerIndex = toIdx;
                m_viewer = m_rowModel.locatorAt(toIdx);
                dropViewerReadAhead();
                noteViewerPhoto(false);
                prepareViewerMedia();
                emit viewerChanged();
            }
        }
    }

    // Normal done-before-reload path: when m_selectedKeys still holds the placeholder, rewrite
    // it directly without scanning the grid (the replacement arrives with the upcoming reload).
    const bool anchorMatched = (m_lastSelectedAnchor.key == from);
    if (anchorMatched)
        m_lastSelectedAnchor.key = to;
    if (const auto it = m_selectedKeys.constFind(from); it != m_selectedKeys.cend()) {
        AssetLocator moved = *it;
        moved.key = to;
        m_selectedKeys.erase(it);
        m_selectedKeys.insert(to, moved);
        m_pendingUploadSelections.push_back({from, to, moved, true, m_selectAll, anchorMatched});
        return;
    }

    bool hadPendingSelection = false;
    bool selectionUpdated = false;
    for (auto it = m_pendingUploadSelections.begin(); it != m_pendingUploadSelections.end();) {
        if (it->uploadKey != from) {
            ++it;
            continue;
        }
        hadPendingSelection = true;
        it->targetKey = to;
        if (m_explicitSelectionEdits.contains(to)) {
            it = m_pendingUploadSelections.erase(it);
            continue;
        }
        const int toIdx = findPendingUploadTarget(to, it->hint);
        if (toIdx < 0) {
            ++it;
            continue;
        }
        const AssetLocator toLoc = m_rowModel.locatorAt(toIdx);
        if (it->hasKey && it->excluded == m_selectAll && !m_selectedKeys.contains(to)) {
            m_selectedKeys.insert(to, toLoc);
            selectionUpdated = true;
        }
        if (it->anchor && (m_lastSelectedAnchor.key == from || m_lastSelectedAnchor.key == to || !m_lastSelectedAnchor.isValid()))
            m_lastSelectedAnchor = toLoc;
        it = m_pendingUploadSelections.erase(it);
    }
    if (anchorMatched && !hadPendingSelection)
        m_pendingUploadSelections.push_back({from, to, m_lastSelectedAnchor, false, m_selectAll, true});
    if (m_pendingUploadSelections.isEmpty())
        m_explicitSelectionEdits.clear();
    if (selectionUpdated) {
        dropEmptySelectAll();
        ++m_selectionRevision;
        emit selectionChanged();
    }
}

// Files still waiting to upload have nothing in iCloud or the cache to copy, export or drag
// (the file itself is already on this computer). Drops them; says so when none are left.
bool Backend::dropUploadPlaceholders(QVector<LightAsset> &assets) {
    const auto before = assets.size();
    assets.removeIf([](const LightAsset &a) { return a.sourceId == QLatin1String("upload"); });
    if (assets.isEmpty() && before > 0)
        setNotice(tr("This file is still uploading to iCloud."));
    else if (assets.size() < before)
        setNotice(skippedUploadsText(int(before - assets.size())));
    return assets.isEmpty();
}

QString Backend::skippedUploadsText(int count) const {
    return tr("Skipped %Ln files still uploading to iCloud.", "", count);
}

std::optional<LightAsset> Backend::actionTarget(int flatIndex) const {
    if (flatIndex < 0 && m_viewerOpen && !m_mapViewerAssets.isEmpty())
        return currentViewerLightAsset();
    const int idx = (flatIndex >= 0) ? flatIndex : (m_viewerOpen ? m_viewerIndex : m_focusedIndex);
    if (!m_rowModel.isLoaded(idx))
        return std::nullopt;
    return m_rowModel.assetDetail(idx);
}

namespace {
// More missing photos than this make a drag or a copy wait too long; Export suits them better.
constexpr int kMaxHandoutDownloads = 50;
} // namespace

void Backend::copyAssetToClipboard(int flatIndex) {
    const int id = ++m_clipboardCopy; // a newer copy replaces one still downloading or being written
    m_waitingClipboardKey.clear();
    m_clipboardLookupKey.clear();
    m_clipboardPending.clear();
    if (flatIndex < 0 && !m_viewerOpen && selectedCount() > 0) {
        if (selectedCount() > 1) {
            if (!m_rowModel.snapshot())
                return;
            // Shallow COW copy so PhotoRowModel::fillLoaded on the GUI thread cannot race with the worker.
            copySelectionToClipboard(id, makeSnapshot(*m_rowModel.snapshot()), m_selectAll, m_selectedKeys);
            return;
        }
        flatIndex = selectedIndices().value(0, -1);
    }
    const std::optional<LightAsset> maybeAsset = actionTarget(flatIndex);
    if (!maybeAsset)
        return;
    if (QVector<LightAsset> one{*maybeAsset}; dropUploadPlaceholders(one))
        return;

    const LightAsset a = *maybeAsset;
    const int sessionGen = m_transferSessionGen;
    m_clipboardLookupKey = a.compositeKey();
    m_clipboardLookupTier = a.isVideo() ? CacheTier::Video : CacheTier::Display;

    const QString root = QDir(m_cache.cacheRoot()).filePath(QStringLiteral("clipboard"));
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    // ~Backend waits for m_ioPool before m_db, m_cache, mutex and atomics go away.
    const CatalogDb *db = &m_db;
    const CacheManager *cache = &m_cache;
    const std::atomic<int> *newest = &m_clipboardCopy;
    const std::atomic<int> *removals = &m_libraryRemovals;
    QMutex *staging = &m_clipboardStaging;
    const int before = removals->load();
    m_ioPool.start([self, db, cache, newest, removals, staging, before, id, sessionGen, a, root, locker] {
        if (!self || id != newest->load())
            return;
        const auto stored = db->getAsset(a.sourceId, a.assetId);
        const LightAsset full = stored ? *stored : a;

        // A video goes out as a file, like a drag: its display image is only the poster frame.
        if (full.isVideo()) {
            const dragout::Source src = dragout::resolveSource(full, *cache);
            if (!src.path.isEmpty()) {
                ClipboardStaged staged = stageClipboardFilesOnWorker({src}, root, id, newest, removals, before, staging);
                if (staged.outdated || !self)
                    return;
                QMetaObject::invokeMethod(
                    self.data(),
                    [self, id, urls = std::move(staged.urls), err = std::move(staged.err), locker] {
                        if (self)
                            self->finishClipboardFilesUi(id, urls, err, true, 0, urls.isEmpty() ? 1 : 0);
                    },
                    Qt::QueuedConnection);
                return;
            }
            if (!self || id != newest->load())
                return;
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, sessionGen, full, src, locker] {
                    if (!self || id != self->m_clipboardCopy.load())
                        return;
                    self->m_clipboardLookupKey.clear();
                    if (sessionGen != self->m_transferSessionGen) {
                        self->setError(self->noDownloadReason());
                        return;
                    }
                    self->m_clipboardFiles = {src};
                    self->m_clipboardIsVideo = true;
                    self->m_clipboardLeftOut = 0;
                    self->m_clipboardPending = {{full.compositeKey(), 0}};
                    self->setNotice(tr("Downloading video for clipboard…"));
                    self->downloadClipboardFiles({full});
                },
                Qt::QueuedConnection);
            return;
        }

        const QString displayKey = !full.editedChecksum.isEmpty() ? full.editedChecksum : full.compositeKey();
        QString path = cache->lookupPath(displayKey, CacheTier::Display);
        if (path.isEmpty() && displayKey != full.compositeKey())
            path = cache->lookupPath(full.compositeKey(), CacheTier::Display);
        if (path.isEmpty() && !full.isEdited() && !full.originalChecksum.isEmpty()) // the original has no edits
            path = cache->lookupPath(full.originalChecksum, CacheTier::Original);

        if (!path.isEmpty()) {
            const QImage img = CacheManager::decodeImage(path);
            const ClipboardStaged staged = img.isNull() ? ClipboardStaged{}
                : stageClipboardPictureOnWorker(full, path, *cache, root, id, newest, removals, before, staging);
            if (staged.outdated || !self)
                return;
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, img, file = staged.urls.value(0), locker] {
                    if (self)
                        self->finishClipboardImage(id, img, file);
                },
                Qt::QueuedConnection);
            return;
        }

        if (!self || id != newest->load())
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, id, sessionGen, full, locker] {
                if (!self || id != self->m_clipboardCopy.load())
                    return;
                self->m_clipboardLookupKey.clear();
                if (sessionGen != self->m_transferSessionGen) {
                    self->setError(self->noDownloadReason());
                    return;
                }
                self->m_waitingClipboardKey = full.compositeKey();
                self->setNotice(tr("Downloading photo for clipboard…"));
                self->requestAssetFromSource(full.sourceId, full.assetId, CacheTier::Display, true);
            },
            Qt::QueuedConnection);
    });
}

void Backend::finishClipboardImage(int id, const QImage &img, const QUrl &file) {
    if (id != m_clipboardCopy.load())
        return;
    m_clipboardLookupKey.clear();
    if (img.isNull()) {
        setError(tr("Couldn’t copy this photo."));
        return;
    }
    if (QGuiApplication::clipboard()) {
        auto *mime = new QMimeData;
        mime->setImageData(img);
        // Not as text/uri-list: chats and documents would take the file, with its location, over the picture.
        if (!file.isEmpty())
            mime->setData(dragout::kCopiedFilesFormat, dragout::copiedFiles({file}));
        QGuiApplication::clipboard()->setMimeData(mime);
        setNotice(tr("Copied photo to clipboard"));
    }
}

void Backend::startAsyncClipboardCopy(const QString &sourceId, const QString &assetId, const QString &localPath) {
    const int id = m_clipboardCopy.load();
    const QString root = QDir(m_cache.cacheRoot()).filePath(QStringLiteral("clipboard"));
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const CatalogDb *db = &m_db; // ~Backend waits for m_ioPool
    const CacheManager *cache = &m_cache;
    const std::atomic<int> *newest = &m_clipboardCopy;
    const std::atomic<int> *removals = &m_libraryRemovals;
    m_ioPool.start([self, db, cache, sourceId, assetId, localPath, root, id, newest, removals, before = removals->load(),
                    staging = &m_clipboardStaging, locker] {
        if (!self || id != newest->load())
            return;
        const QImage img = CacheManager::decodeImage(localPath);
        const auto asset = img.isNull() ? std::nullopt : db->getAsset(sourceId, assetId);
        const ClipboardStaged staged = asset
            ? stageClipboardPictureOnWorker(*asset, localPath, *cache, root, id, newest, removals, before, staging)
            : ClipboardStaged{};
        if (staged.outdated || !self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, id, img, file = staged.urls.value(0), locker] {
                if (self)
                    self->finishClipboardImage(id, img, file);
            },
            Qt::QueuedConnection);
    });
}

void Backend::copySelectionToClipboard(int id, SnapshotPtr snap, bool selectAll,
                                       QHash<QString, AssetLocator> selectedKeys) {
    m_clipboardFiles.clear();
    m_clipboardIsVideo = false;
    m_clipboardLeftOut = 0;
    const int sessionGen = m_transferSessionGen;

    const QString root = QDir(m_cache.cacheRoot()).filePath(QStringLiteral("clipboard"));
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    // ~Backend waits for m_ioPool before m_db, m_cache, mutex and atomics go away.
    const CatalogDb *db = &m_db;
    const QString dbPath = m_db.dbPath();
    const CacheManager *cache = &m_cache;
    const std::atomic<int> *newest = &m_clipboardCopy;
    const std::atomic<int> *removals = &m_libraryRemovals;
    const std::atomic<bool> *stopping = &m_stopping;
    QMutex *staging = &m_clipboardStaging;
    const int before = removals->load();

    // Selection scanning, checksum/cache lookups and staging all run on m_ioPool (#528, #537).
    m_ioPool.start([self, db, dbPath, cache, newest, removals, stopping, staging, before, id, sessionGen,
                    snap = std::move(snap), selectAll, selectedKeys = std::move(selectedKeys), root, locker] {
        const auto cancelled = [&] { return id != newest->load() || stopping->load(); };
        if (!self || cancelled())
            return;

        const QList<int> indices = selectedIndicesInSnapshot(*snap, selectAll, selectedKeys, cancelled);
        if (cancelled())
            return;
        std::unique_ptr<CatalogDb> localDb;
        const CatalogDb *reader = nullptr;
        if (indices.size() > 1) {
            localDb = std::make_unique<CatalogDb>(dbPath);
            if (localDb->openReadOnly())
                reader = localDb.get();
        }
        const CatalogDb &readDb = reader ? *reader : *db;

        QVector<dragout::Source> sources;
        QHash<QString, int> pending;
        QVector<LightAsset> missing;
        int leftOut = 0;
        sources.reserve(indices.size());
        for (int idx : indices) {
            if (cancelled())
                return;
            const GridPhoto photo = snap->photo(idx);
            if (photo.source() == "upload") { // see dropUploadPlaceholders()
                ++leftOut;
                continue;
            }
            const LightAsset base = photo.toLightAsset();
            const auto stored = readDb.getAsset(base.sourceId, base.assetId);
            const LightAsset &full = stored ? *stored : base;
            sources.push_back(dragout::resolveSource(full, *cache, reader));
            if (sources.last().path.isEmpty()) {
                pending.insert(full.compositeKey(), int(sources.size()) - 1);
                missing.push_back(full);
                if (missing.size() > kMaxHandoutDownloads)
                    break;
            }
        }
        if (!self || cancelled())
            return;

        if (missing.size() > kMaxHandoutDownloads) {
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, locker] {
                    if (self && id == self->m_clipboardCopy.load())
                        self->setNotice(tr("Too many photos to copy at once. Export them instead."));
                },
                Qt::QueuedConnection);
            return;
        }
        if (sources.isEmpty()) {
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, leftOut, locker] {
                    if (self && id == self->m_clipboardCopy.load() && leftOut > 0)
                        self->setNotice(tr("Skipped %Ln files still uploading to iCloud.", "", leftOut));
                },
                Qt::QueuedConnection);
            return;
        }

        if (missing.isEmpty()) {
            ClipboardStaged staged = stageClipboardFilesOnWorker(sources, root, id, newest, removals, before, staging);
            if (staged.outdated || !self)
                return;
            const int failed = int(sources.size() - staged.urls.size());
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, urls = std::move(staged.urls), err = std::move(staged.err), leftOut, failed, locker] {
                    if (self)
                        self->finishClipboardFilesUi(id, urls, err, false, leftOut, failed);
                },
                Qt::QueuedConnection);
            return;
        }

        QMetaObject::invokeMethod(
            self.data(),
            [self, id, sessionGen, sources = std::move(sources), pending = std::move(pending),
             missing = std::move(missing), leftOut, locker] {
                if (!self || id != self->m_clipboardCopy.load())
                    return;
                self->m_clipboardFiles = sources;
                self->m_clipboardIsVideo = false;
                self->m_clipboardLeftOut = leftOut;
                if (sessionGen != self->m_transferSessionGen) {
                    self->finishClipboardFiles(self->noDownloadReason());
                    return;
                }
                self->m_clipboardPending = pending;
                self->setNotice(tr("Downloading %Ln photos…", "", int(missing.size())));
                self->downloadClipboardFiles(missing);
            },
            Qt::QueuedConnection);
    });
}

void Backend::downloadClipboardFiles(const QVector<LightAsset> &missing) {
    if (missing.isEmpty())
        finishClipboardFiles({});
    for (const LightAsset &a : missing) {
        // One that can't arrive ends in onClipboardFile() before this returns.
        if (const auto it = m_clipboardPending.constFind(a.compositeKey()); it != m_clipboardPending.cend())
            requestAssetFromSource(a.sourceId, a.assetId, m_clipboardFiles.at(it.value()).fetchTier, true);
    }
}

// A download ended: with a file, or without one and the reason.
void Backend::onClipboardFile(const QString &key, CacheTier tier, const QString &localPath, const QString &reason) {
    const auto it = m_clipboardPending.constFind(key);
    if (it == m_clipboardPending.cend() || m_clipboardFiles.at(it.value()).fetchTier != tier)
        return;
    dragout::Source &src = m_clipboardFiles[it.value()];
    src.path = localPath;
    if (tier == CacheTier::Video && !localPath.isEmpty())
        src.fileName = QFileInfo(src.fileName).completeBaseName() + QLatin1Char('.') + QFileInfo(localPath).suffix();
    m_clipboardPending.erase(it);
    if (m_clipboardPending.isEmpty())
        finishClipboardFiles(reason);
}

// Nothing more arrives for the photos whose keys start with prefix.
void Backend::failClipboardFiles(const QString &prefix, const QString &reason) {
    const auto waiting = m_clipboardPending.size();
    m_clipboardPending.removeIf([&prefix](const auto &it) { return it.key().startsWith(prefix); });
    if (waiting > 0 && m_clipboardPending.isEmpty())
        finishClipboardFiles(reason);
}

// Puts the files there are on the clipboard and says in one line how it went.
void Backend::finishClipboardFiles(const QString &reason) {
    const QVector<dragout::Source> sources = std::exchange(m_clipboardFiles, {});
    const bool isVideo = m_clipboardIsVideo;
    if (std::all_of(sources.cbegin(), sources.cend(), [](const dragout::Source &s) { return s.path.isEmpty(); })) {
        setError(isVideo ? reason : tr("Couldn’t copy %Ln photos", "", int(sources.size())));
        return;
    }
    // Kept apart from drag staging, which is swept by age and at startup: a paste can come much
    // later. Only the latest copy is kept.
    const QString root = QDir(m_cache.cacheRoot()).filePath(QStringLiteral("clipboard"));
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const std::atomic<int> *removals = &m_libraryRemovals; // ~Backend waits for m_ioPool
    const std::atomic<int> *newest = &m_clipboardCopy;
    m_ioPool.start([self, sources, isVideo, leftOut = m_clipboardLeftOut, root, locker, removals,
                    before = removals->load(), newest, id = newest->load(), staging = &m_clipboardStaging] {
        ClipboardStaged staged = stageClipboardFilesOnWorker(sources, root, id, newest, removals, before, staging);
        if (staged.outdated || !self)
            return;
        const int failed = int(sources.size() - staged.urls.size());
        QMetaObject::invokeMethod(
            self.data(),
            [self, id, urls = std::move(staged.urls), err = std::move(staged.err), isVideo, leftOut, failed, locker] {
                if (self)
                    self->finishClipboardFilesUi(id, urls, err, isVideo, leftOut, failed);
            },
            Qt::QueuedConnection);
    });
}

void Backend::finishClipboardFilesUi(int id, const QList<QUrl> &urls, const QString &err,
                                     bool isVideo, int leftOut, int failed) {
    if (id != m_clipboardCopy.load())
        return;
    m_clipboardLookupKey.clear();
    if (!err.isEmpty())
        appendDebugLog(QStringLiteral("Copy to clipboard: %1").arg(err));
    if (!urls.isEmpty() && QGuiApplication::clipboard()) {
        auto *mime = new QMimeData;
        mime->setUrls(urls);
        mime->setData(dragout::kCopiedFilesFormat, dragout::copiedFiles(urls)); // some file managers read only this
        QGuiApplication::clipboard()->setMimeData(mime);
    }
    if (failed > 0)
        setError(isVideo ? err : tr("Couldn’t copy %Ln photos", "", failed));
    else if (leftOut > 0)
        setNotice(tr("Skipped %Ln files still uploading to iCloud.", "", leftOut));
    else
        setNotice(isVideo ? tr("Copied video to clipboard")
                          : tr("Copied %Ln photos", "", int(urls.size())));
}

void Backend::openWith(int flatIndex) {
    const std::optional<LightAsset> target = actionTarget(flatIndex);
    if (!target)
        return;
    if (QVector<LightAsset> one{*target}; dropUploadPlaceholders(one))
        return;

    clearNotice(); // an earlier failure, when this is the retry
    // Closes a chooser still open for an earlier photo. Its copy goes by age: an app may have
    // been chosen already, with the portal's answer on its way.
    if (m_openWith.request && m_openWith.request->pending())
        m_openWith.request.reset();
    const int id = ++m_openWith.id;
    const int sessionGen = m_transferSessionGen;
    m_openWith.waitingKey.clear();
    m_openWith.lookupKey = target->compositeKey();
    m_openWith.name = sanitizeExportFilename(target->filename, target->assetId);

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const CatalogDb *db = &m_db;
    const CacheManager *cache = &m_cache;
    const std::atomic<int> *newest = &m_openWith.id; // ~Backend waits for m_ioPool
    m_ioPool.start([self, db, cache, newest, id, sessionGen, asset = *target, name = m_openWith.name,
                    root = m_opts.handoutDir, locker] {
        if (!self || id != newest->load())
            return;
        const QString srcPath = resolveExportableFileOnWorker(*db, *cache, asset);
        if (!srcPath.isEmpty()) {
            if (id != newest->load())
                return; // a newer request took over: a long video is slow to copy
            QString copy, err;
            QDBusUnixFileDescriptor fd;
            createOpenWithCopyOnWorker(root, srcPath, name, &copy, &err, &fd);
            if (!self)
                return;
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, copy, err, fd, locker] {
                    if (self)
                        self->finishOpenWithStaging(id, copy, err, fd);
                },
                Qt::QueuedConnection);
            return;
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, id, sessionGen, asset, locker] {
                if (!self || id != self->m_openWith.id)
                    return;
                self->m_openWith.lookupKey.clear();
                // Signed out or retired session: do not start a download in a later session.
                if (sessionGen != self->m_transferSessionGen || !self->canDownload()) {
                    self->failOpenWith(self->noDownloadReason());
                    return;
                }
                self->m_openWith.waitingKey = asset.compositeKey();
                self->setNotice(tr("Downloading original to open it…"));
                self->requestAssetFromSource(asset.sourceId, asset.assetId, CacheTier::Original, true);
            },
            Qt::QueuedConnection);
    });
}

void Backend::stageOpenWith(const QString &srcPath) {
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const std::atomic<int> *newest = &m_openWith.id; // ~Backend waits for m_ioPool
    m_ioPool.start([self, srcPath, locker, newest, id = m_openWith.id.load(), name = m_openWith.name,
                    root = m_opts.handoutDir] {
        if (id != newest->load())
            return; // a newer request took over: a long video is slow to copy
        QString copy, err;
        QDBusUnixFileDescriptor fd;
        createOpenWithCopyOnWorker(root, srcPath, name, &copy, &err, &fd);
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, id, copy, err, fd, locker] {
                if (self)
                    self->finishOpenWithStaging(id, copy, err, fd);
            },
            Qt::QueuedConnection);
    });
}

void Backend::finishOpenWithStaging(int id, const QString &copy, const QString &err,
                                    const QDBusUnixFileDescriptor &fd) {
    if (id != m_openWith.id) { // a newer request took over
        if (!copy.isEmpty())
            m_ioPool.start([copy] { handout::remove(copy); });
        return;
    }
    m_openWith.lookupKey.clear();
    if (copy.isEmpty()) {
        failOpenWith(err);
        return;
    }
    m_openWith.copy = copy;
    chooseAppForCopy(fd);
}

void Backend::chooseAppForCopy(const QDBusUnixFileDescriptor &fd) {
    // Without a chooser the copy opens in the user's default app, as config.toml does.
    const auto withoutChooser = [this] {
        if (openInDefaultApp(QUrl::fromLocalFile(m_openWith.copy))) {
            setNotice(tr("No app chooser is available, so %1 was sent to its default app.").arg(m_openWith.name));
            return;
        }
        discardOpenWithCopy();
        setError(tr("No app chooser is available. Install xdg-desktop-portal and a backend for "
                    "your desktop, such as xdg-desktop-portal-gtk or xdg-desktop-portal-kde, "
                    "then try again."));
    };
    if (m_opts.portalService.isEmpty()) {
        withoutChooser();
        return;
    }
    if (!m_openWith.request) {
        m_openWith.request = std::make_unique<PortalRequest>(QDBusConnection::sessionBus(), m_opts.portalService);
        connect(m_openWith.request.get(), &PortalRequest::answered, this, [this](uint response) {
            if (response == 0)
                return; // the other app has the copy now; handout::prune removes it later
            discardOpenWithCopy();
            if (response != 1) // 1: the user closed the chooser
                failOpenWith(tr("The app chooser couldn’t be opened."));
        });
        connect(m_openWith.request.get(), &PortalRequest::lost, this, [this] { // its copy goes by age, too
            failOpenWith(tr("The app chooser couldn’t be opened."));
        });
        connect(m_openWith.request.get(), &PortalRequest::failed, this, [this, withoutChooser](const QDBusError &error) {
            if (error.type() == QDBusError::Disconnected || PortalRequest::isMissing(error)) {
                withoutChooser();
                return;
            }
            discardOpenWithCopy();
            failOpenWith(error.message());
        });
    }
    // ask: always show the chooser. The portal remembers the last app and offers it first.
    m_openWith.request->start(QStringLiteral("org.freedesktop.portal.OpenURI"), QStringLiteral("OpenFile"),
                              QVariant::fromValue(fd), {{QStringLiteral("ask"), true}});
}

void Backend::failOpenWith(const QString &reason) {
    m_openWith.waitingKey.clear();
    setError(tr("Couldn’t open %1. %2").arg(m_openWith.name, reason));
}

void Backend::discardOpenWithCopy() {
    m_ioPool.start([copy = std::exchange(m_openWith.copy, {})] { handout::remove(copy); });
}

bool Backend::openInDefaultApp(const QUrl &url) {
    return m_opts.openUrl ? m_opts.openUrl(url) : QDesktopServices::openUrl(url);
}

void Backend::startExport(const QVector<QPair<LightAsset, QString>> &items, int sessionGen) {
    if (items.isEmpty())
        return;
    auto run = std::make_shared<ExportRun>();
    run->options.format = exporting::Format::Original;
    run->total = int(items.size());
    QStringList lookupKeys;
    lookupKeys.reserve(items.size());
    {
        QMutexLocker lock(&m_exportDestsMutex);
        for (const auto &[asset, destPath] : items)
            m_exportDests.insert(destPath);
    }
    for (const auto &[asset, destPath] : items) {
        const QString key = asset.compositeKey();
        ++m_exportLookupKeys[key];
        lookupKeys.push_back(key);
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const CatalogDb *db = &m_db;
    const QString dbPath = m_db.dbPath();
    const CacheManager *cache = &m_cache;
    m_ioPool.start([self, db, dbPath, cache, run, sessionGen, items, lookupKeys = std::move(lookupKeys), locker] {
        if (!self)
            return;
        std::unique_ptr<CatalogDb> localDb;
        const CatalogDb *reader = nullptr;
        if (items.size() > 1) {
            localDb = std::make_unique<CatalogDb>(dbPath);
            if (localDb->openReadOnly())
                reader = localDb.get();
        }
        QVector<QPair<QString, QString>> copies;
        QVector<QPair<LightAsset, QString>> toDownload;
        for (const auto &[asset, destPath] : items) {
            const QString srcPath = resolveExportableFileOnWorker(*db, *cache, asset, reader);
            if (srcPath.isEmpty())
                toDownload.push_back({asset, destPath});
            else
                copies.push_back({srcPath, destPath});
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, run, sessionGen, toDownload, lookupKeys, locker] {
                if (!self)
                    return;
                for (const QString &key : lookupKeys) {
                    if (auto it = self->m_exportLookupKeys.find(key); it != self->m_exportLookupKeys.end()) {
                        if (--(*it) <= 0)
                            self->m_exportLookupKeys.erase(it);
                    }
                }
                if (toDownload.isEmpty())
                    return;
                if (sessionGen != self->m_transferSessionGen || !self->canDownload()) {
                    QStringList dests;
                    dests.reserve(toDownload.size());
                    for (const auto &[asset, destPath] : toDownload)
                        dests << destPath;
                    self->finishExportFiles(run, dests, int(dests.size()), self->noDownloadReason());
                    return;
                }
                for (const auto &[asset, destPath] : toDownload)
                    self->m_waitingExportFiles.insert(asset.compositeKey(),
                                                      {CacheTier::Original, destPath, -1, {}, run});
                self->showExportMessage(run->total == 1
                                            ? tr("Downloading original for export…")
                                            : tr("Downloading %Ln originals for export…", "", int(toDownload.size())));
                for (const auto &[asset, destPath] : toDownload)
                    self->requestAssetFromSource(asset.sourceId, asset.assetId, CacheTier::Original, true);
            },
            Qt::QueuedConnection);
        if (copies.isEmpty())
            return;
        int failed = 0;
        QString firstErr;
        QStringList destPaths;
        destPaths.reserve(copies.size());
        for (const auto &[srcPath, destPath] : copies) {
            QString err;
            copyBytesAtomically(srcPath, destPath, &err);
            if (!err.isEmpty() && ++failed == 1)
                firstErr = err;
            destPaths << destPath;
        }
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, run, destPaths, failed, firstErr, locker] {
                if (self)
                    self->finishExportFiles(run, destPaths, failed, firstErr);
            },
            Qt::QueuedConnection);
    });
}

void Backend::startDialogExport(const QVector<LightAsset> &assets, const exporting::Options &options,
                                const QString &albumTitle) {
    if (assets.isEmpty() || m_pickerPurpose != PickerPurpose::None) // a file dialog is already open
        return;
    m_exportFailures.clear();
    m_pendingDialogExportAssets = assets;
    m_pendingDialogExportOptions = options;
    m_pendingDialogExportAlbum = albumTitle;

    const bool combinedPdf = options.format == exporting::Format::Pdf && options.combinePdf && assets.size() > 1;
    if (assets.size() == 1 || combinedPdf) {
        m_pickerPurpose = PickerPurpose::ExportDialogSingle;
        const QString title = options.format == exporting::Format::Original ? tr("Export Original") : tr("Export");
        const QString suggested = combinedPdf
            ? exporting::suggestedCombinedPdfFilename(albumTitle)
            : exporting::suggestedFilename(assets.first().filename, assets.first().assetId, options.format);
        m_filePicker->saveFile(title, suggested);
    } else {
        m_pickerPurpose = PickerPurpose::ExportDialogDirectory;
        m_filePicker->pickDirectory(tr("Choose Export Folder"));
    }
}

void Backend::startConvertedExport(const QVector<QPair<LightAsset, QString>> &items,
                                   const exporting::Options &options, int sessionGen) {
    if (items.isEmpty())
        return;
    auto run = std::make_shared<ExportRun>();
    run->options = options;
    run->total = int(items.size());
    QStringList lookupKeys;
    lookupKeys.reserve(items.size());
    {
        QMutexLocker lock(&m_exportDestsMutex);
        for (const auto &[asset, destPath] : items)
            m_exportDests.insert(destPath);
    }
    for (const auto &[asset, destPath] : items) {
        const QString key = asset.compositeKey();
        ++m_exportLookupKeys[key];
        lookupKeys.push_back(key);
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const CatalogDb *db = &m_db;
    const QString dbPath = m_db.dbPath();
    const CacheManager *cache = &m_cache;
    m_ioPool.start([self, db, dbPath, cache, run, sessionGen, items, lookupKeys = std::move(lookupKeys), locker] {
        if (!self)
            return;
        std::unique_ptr<CatalogDb> localDb;
        const CatalogDb *reader = nullptr;
        if (items.size() > 1) {
            localDb = std::make_unique<CatalogDb>(dbPath);
            if (localDb->openReadOnly())
                reader = localDb.get();
        }
        struct DownloadNeed {
            LightAsset asset;
            QString destPath;
            CacheTier tier;
            exporting::PhotoMeta meta;
        };
        QVector<ExportWorkItem> ready;
        QVector<DownloadNeed> toDownload;
        for (const auto &[asset, destPath] : items) {
            const ResolvedConvertSource src =
                resolveConvertedSourceOnWorker(*db, *cache, asset, run->options.includeMetadata, reader);
            exporting::PhotoMeta meta;
            meta.title = QFileInfo(asset.filename).completeBaseName();
            meta.exifFallbackPaths = src.exifFallbackPaths;
            meta.captureEpochMs = asset.captureEpochMs;
            meta.tzOffsetSec = asset.tzOffsetSec;
            if (src.path.isEmpty())
                toDownload.push_back({asset, destPath, src.tier, std::move(meta)});
            else
                ready.push_back({src.path, destPath, std::move(meta)});
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, run, sessionGen, ready = std::move(ready), toDownload = std::move(toDownload), lookupKeys,
             locker]() mutable {
                if (!self)
                    return;
                for (const QString &key : lookupKeys) {
                    if (auto it = self->m_exportLookupKeys.find(key); it != self->m_exportLookupKeys.end()) {
                        if (--(*it) <= 0)
                            self->m_exportLookupKeys.erase(it);
                    }
                }
                if (!ready.isEmpty())
                    self->convertExportItems(run, ready);
                if (toDownload.isEmpty())
                    return;
                if (sessionGen != self->m_transferSessionGen || !self->canDownload()) {
                    QStringList dests;
                    dests.reserve(toDownload.size());
                    for (const auto &need : toDownload)
                        dests << need.destPath;
                    self->finishExportFiles(run, dests, int(dests.size()), self->noDownloadReason());
                    return;
                }
                for (const auto &need : toDownload)
                    self->m_waitingExportFiles.insert(need.asset.compositeKey(),
                                                      {need.tier, need.destPath, -1, need.meta, run});
                self->showExportMessage(run->total == 1
                                            ? tr("Downloading photo for export…")
                                            : tr("Downloading %Ln photos for export…", "", int(toDownload.size())));
                for (const auto &need : toDownload)
                    self->requestAssetFromSource(need.asset.sourceId, need.asset.assetId, need.tier, true);
            },
            Qt::QueuedConnection);
    });
}

void Backend::startCombinedPdfExport(const QVector<LightAsset> &assets, const QString &destPath,
                                     const exporting::Options &options, const QString &albumTitle) {
    if (assets.isEmpty())
        return;
    auto run = std::make_shared<ExportRun>();
    run->options = options;
    run->total = int(assets.size());
    run->combinedPdf = true;
    run->pdfDestPath = destPath;
    run->pdfTitle = albumTitle.isEmpty() ? QFileInfo(destPath).completeBaseName() : albumTitle;
    run->pdfCreationEpochMs = assets.first().captureEpochMs;
    run->pdfTzOffsetSec = assets.first().tzOffsetSec;
    run->pdfSources.resize(assets.size());
    run->pdfFailed.resize(assets.size());
    {
        QMutexLocker lock(&m_exportDestsMutex);
        m_exportDests.insert(destPath);
    }

    const int sessionGen = m_transferSessionGen;
    QStringList lookupKeys;
    lookupKeys.reserve(assets.size());
    for (const LightAsset &asset : assets) {
        const QString key = asset.compositeKey();
        ++m_exportLookupKeys[key];
        lookupKeys.push_back(key);
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const CatalogDb *db = &m_db;
    const QString dbPath = m_db.dbPath();
    const CacheManager *cache = &m_cache;
    const QString stagingParent = exportStagingRoot();
    m_ioPool.start([self, db, dbPath, cache, stagingParent, run, sessionGen, assets,
                    lookupKeys = std::move(lookupKeys), locker] {
        if (!self)
            return;
        std::unique_ptr<CatalogDb> localDb;
        const CatalogDb *reader = nullptr;
        if (assets.size() > 1) {
            localDb = std::make_unique<CatalogDb>(dbPath);
            if (localDb->openReadOnly())
                reader = localDb.get();
        }
        struct DownloadNeed {
            int index = 0;
            LightAsset asset;
            CacheTier tier = CacheTier::Original;
        };
        QVector<QString> sources(assets.size());
        QVector<DownloadNeed> toDownload;
        for (int i = 0; i < assets.size(); ++i) {
            const ResolvedConvertSource src = resolveConvertedSourceOnWorker(*db, *cache, assets.at(i), false, reader);
            if (src.path.isEmpty())
                toDownload.push_back({i, assets.at(i), src.tier});
            else
                sources[i] = src.path;
        }
        // While it waits for downloads, making room for them could evict the pages it already has.
        std::shared_ptr<QTemporaryDir> stagingDir;
        if (!toDownload.isEmpty() && QDir().mkpath(stagingParent)) {
            stagingDir = std::make_shared<QTemporaryDir>(QDir(stagingParent).filePath(QStringLiteral("pdf-XXXXXX")));
            for (int i = 0; i < sources.size(); ++i)
                sources[i] = stagePdfPage(*stagingDir, i, sources.at(i));
        }
        QMetaObject::invokeMethod(
            self.data(),
            [self, run, stagingDir, sessionGen, sources = std::move(sources), toDownload = std::move(toDownload),
             lookupKeys, locker]() mutable {
                if (!self)
                    return;
                run->pdfStagingDir = std::move(stagingDir);
                for (const QString &key : lookupKeys) {
                    if (auto it = self->m_exportLookupKeys.find(key); it != self->m_exportLookupKeys.end()) {
                        if (--(*it) <= 0)
                            self->m_exportLookupKeys.erase(it);
                    }
                }
                run->pdfSources = std::move(sources);
                if (toDownload.isEmpty()) {
                    self->writeCombinedPdfIfReady(run);
                    return;
                }
                if (sessionGen != self->m_transferSessionGen || !self->canDownload()) {
                    const QString reason = self->noDownloadReason();
                    for (const auto &need : toDownload) {
                        run->pdfFailed[need.index] = true;
                        ++run->failed;
                    }
                    if (run->firstError.isEmpty())
                        run->firstError = reason;
                    self->writeCombinedPdfIfReady(run);
                    return;
                }
                run->pdfWaiting = int(toDownload.size());
                for (const auto &need : toDownload)
                    self->m_waitingExportFiles.insert(need.asset.compositeKey(),
                                                      {need.tier, run->pdfDestPath, need.index, {}, run});
                self->showExportMessage(tr("Downloading %Ln photos for export…", "", int(toDownload.size())));
                for (const auto &need : toDownload)
                    self->requestAssetFromSource(need.asset.sourceId, need.asset.assetId, need.tier, true);
            },
            Qt::QueuedConnection);
    });
}

void Backend::addPdfDownload(const std::shared_ptr<ExportRun> &run, int pdfIndex, const QString &srcPath) {
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    m_ioPool.start([this, self, run, stagingDir = run->pdfStagingDir, pdfIndex, srcPath, locker] {
        const QString source = stagingDir ? stagePdfPage(*stagingDir, pdfIndex, srcPath) : srcPath;
        QMetaObject::invokeMethod(
            this, // ~Backend waits for m_ioPool
            [self, run, pdfIndex, source, locker] {
                if (!self)
                    return;
                run->pdfSources[pdfIndex] = source;
                --run->pdfWaiting;
                self->writeCombinedPdfIfReady(run);
            },
            Qt::QueuedConnection);
    });
}

QString Backend::exportErrorText(exporting::ErrorCode code) const {
    switch (code) {
    case exporting::ErrorCode::None:
        return {};
    case exporting::ErrorCode::CopyFailed:
    case exporting::ErrorCode::WriteFailed:
        return tr("Couldn’t save the file.");
    case exporting::ErrorCode::DecodeFailed:
        return tr("Couldn’t read this photo.");
    case exporting::ErrorCode::UnsupportedFormat:
        return tr("This export format isn’t supported on this computer.");
    case exporting::ErrorCode::EncodeFailed:
        return tr("Couldn’t convert this photo.");
    }
    return tr("Couldn’t convert this photo.");
}

void Backend::convertExportItems(const std::shared_ptr<ExportRun> &run, const QVector<ExportWorkItem> &work) {
    if (!run || work.isEmpty())
        return;
    const int maxWorkers = qMax(1, m_exportPool.maxThreadCount());
    int toSpawn = 0;
    {
        QMutexLocker lock(&run->workMutex);
        for (const ExportWorkItem &item : work)
            run->pendingWork.push_back(item);
        const int want = qMin(maxWorkers, int(run->pendingWork.size()));
        if (run->activeWorkers < want) {
            toSpawn = want - run->activeWorkers;
            run->activeWorkers = want;
        }
    }

    for (int w = 0; w < toSpawn; ++w) {
        auto locker = std::make_shared<QEventLoopLocker>();
        QPointer<Backend> self(this);
        m_exportPool.start([self, run, locker] {
            while (true) {
                ExportWorkItem item;
                {
                    QMutexLocker lock(&run->workMutex);
                    if (run->pendingWork.isEmpty()) {
                        --run->activeWorkers;
                        return;
                    }
                    item = run->pendingWork.takeFirst();
                }
                const exporting::Result res =
                    exporting::exportSingleImage(item.srcPath, item.destPath, run->options, item.meta);
                if (!self)
                    return;
                QMetaObject::invokeMethod(
                    self.data(),
                    [self, run, destPath = item.destPath, res, locker] {
                        if (!self)
                            return;
                        QString msg;
                        if (!res.ok) {
                            msg = self->exportErrorText(res.code);
                            if (!res.detail.isEmpty())
                                self->appendDebugLog(QStringLiteral("Export failed (%1): %2")
                                                         .arg(exporting::formatId(run->options.format), res.detail));
                        }
                        self->finishExportFiles(run, {destPath}, res.ok ? 0 : 1, msg);
                    },
                    Qt::QueuedConnection);
            }
        });
    }
}

void Backend::writeCombinedPdfIfReady(const std::shared_ptr<ExportRun> &run) {
    if (!run || !run->combinedPdf || run->pdfWaiting > 0 || run->pdfWriteStarted)
        return;
    run->pdfWriteStarted = true;

    QStringList sources;
    sources.reserve(run->pdfSources.size());
    for (int i = 0; i < run->pdfSources.size(); ++i) {
        if (!run->pdfFailed.at(i) && !run->pdfSources.at(i).isEmpty())
            sources.push_back(run->pdfSources.at(i));
    }

    const QString destPath = run->pdfDestPath;
    const QString fileName = QFileInfo(destPath).fileName();
    if (sources.isEmpty()) {
        {
            QMutexLocker lock(&m_exportDestsMutex);
            m_exportDests.remove(destPath);
        }
        m_exportFailures << tr("Couldn’t export %1. %2")
                                .arg(fileName, run->firstError.isEmpty() ? tr("Download failed.") : run->firstError);
        setError({});
        return;
    }

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    // The last reference goes with the worker, so the copies are deleted there.
    m_exportPool.start([self, run, stagingDir = std::exchange(run->pdfStagingDir, {}), sources = std::move(sources),
                        locker] {
        exporting::PdfDocumentExporter pdf;
        int pageFailed = 0;
        exporting::Result firstPageRes;
        exporting::Result res = pdf.begin(run->pdfDestPath, run->options, run->pdfTitle, run->pdfCreationEpochMs,
                                          run->pdfTzOffsetSec);
        if (res.ok) {
            for (const QString &src : sources) {
                const exporting::Result pageRes = pdf.addImagePage(src);
                if (!pageRes.ok && ++pageFailed == 1)
                    firstPageRes = pageRes;
            }
            if (pdf.pageCount() == 0) {
                pdf.cancel();
                res = firstPageRes;
            } else {
                res = pdf.finish();
            }
        }
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, run, res, pageFailed, firstPageRes, locker] {
                if (!self)
                    return;
                {
                    QMutexLocker lock(&self->m_exportDestsMutex);
                    self->m_exportDests.remove(run->pdfDestPath);
                }
                const QString name = QFileInfo(run->pdfDestPath).fileName();
                if (!res.ok) {
                    if (!res.detail.isEmpty())
                        self->appendDebugLog(QStringLiteral("PDF export failed: %1").arg(res.detail));
                    self->m_exportFailures << tr("Couldn’t export %1. %2").arg(name, self->exportErrorText(res.code));
                    self->setError({});
                    return;
                }
                const int totalFailed = run->failed + pageFailed;
                if (totalFailed == 0) {
                    self->showExportMessage(tr("Exported %1").arg(name));
                    return;
                }
                if (!firstPageRes.detail.isEmpty())
                    self->appendDebugLog(QStringLiteral("PDF page export failed: %1").arg(firstPageRes.detail));
                const QString detail = !run->firstError.isEmpty() ? run->firstError
                                                                  : self->exportErrorText(firstPageRes.code);
                self->m_exportFailures << tr("Exported %1 of %Ln photos. %2", "", run->total)
                                              .arg(QLocale().toString(run->total - totalFailed), detail);
                self->setError({});
            },
            Qt::QueuedConnection);
    });
}

void Backend::copyExportFiles(const std::shared_ptr<ExportRun> &run, const QVector<QPair<QString, QString>> &copies) {
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    m_ioPool.start([self, run, copies, locker] {
        int failed = 0;
        QString firstErr;
        for (const auto &[srcPath, destPath] : copies) {
            QString err;
            copyBytesAtomically(srcPath, destPath, &err);
            if (!err.isEmpty() && ++failed == 1)
                firstErr = err;
        }
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, run, copies, failed, firstErr, locker] {
                if (!self)
                    return;
                QStringList destPaths;
                for (const auto &copy : copies)
                    destPaths << copy.second;
                self->finishExportFiles(run, destPaths, failed, firstErr);
            },
            Qt::QueuedConnection);
    });
}

void Backend::finishExportFiles(const std::shared_ptr<ExportRun> &run, const QStringList &destPaths, int failed,
                                const QString &error) {
    {
        QMutexLocker lock(&m_exportDestsMutex);
        for (const QString &destPath : destPaths)
            m_exportDests.remove(destPath);
    }
    run->finished += int(destPaths.size());
    run->failed += failed;
    if (failed > 0 && run->firstError.isEmpty())
        run->firstError = error;
    if (run->finished < run->total)
        return;

    const QString fileName = QFileInfo(destPaths.last()).fileName();
    if (run->failed == 0) {
        showExportMessage(run->total == 1 ? tr("Exported %1").arg(fileName)
                                          : tr("Exported %Ln photos", "", run->total));
        return;
    }
    m_exportFailures << (run->total == 1
                             ? tr("Couldn’t export %1. %2").arg(fileName, run->firstError)
                             : tr("Exported %1 of %Ln photos. %2", "", run->total)
                                   .arg(QLocale().toString(run->total - run->failed), run->firstError));
    setError({});
}

QVector<Backend::WaitingExport> Backend::takeWaitingExports(const QString &key, CacheTier tier) {
    QVector<WaitingExport> matched;
    QVector<WaitingExport> keep;
    for (auto it = m_waitingExportFiles.constFind(key); it != m_waitingExportFiles.cend() && it.key() == key; ++it) {
        if (it->tier == tier)
            matched.push_back(*it);
        else
            keep.push_back(*it);
    }
    m_waitingExportFiles.remove(key);
    for (const WaitingExport &item : keep)
        m_waitingExportFiles.insert(key, item);
    return matched;
}

void Backend::failWaitingExports() {
    const auto waiting = std::exchange(m_waitingExportFiles, {});
    const QString reason = noDownloadReason();
    for (const WaitingExport &item : waiting) {
        if (item.run->combinedPdf) {
            if (item.pdfIndex >= 0 && item.pdfIndex < item.run->pdfFailed.size())
                item.run->pdfFailed[item.pdfIndex] = true;
            if (item.run->firstError.isEmpty())
                item.run->firstError = reason;
            ++item.run->failed;
            --item.run->pdfWaiting;
            writeCombinedPdfIfReady(item.run);
        } else {
            finishExportFiles(item.run, {item.destPath}, 1, reason);
        }
    }
}

bool Backend::canDownload() const {
    return m_authState == QLatin1String("authenticated") || m_authState == QLatin1String("resuming");
}

void Backend::showExportMessage(const QString &msg) {
    if (m_exportFailures.isEmpty())
        setNotice(msg);
    else
        setError(msg);
}

void Backend::exportCurrentOrSelected() {
    if (m_pickerPurpose != PickerPurpose::None)
        return; // a file dialog is already open
    QVector<LightAsset> targets;
    if (m_viewerOpen) {
        // The photo on screen, whatever is still selected in the grid behind it.
        if (auto a = currentViewerLightAsset())
            targets.push_back(*a);
    } else if (selectedCount() > 0) {
        const QList<int> indices = selectedIndices();
        targets.reserve(indices.size());
        for (int idx : indices)
            targets.push_back(m_rowModel.assetDetail(idx));
    } else if (m_rowModel.isLoaded(m_focusedIndex)) {
        targets.push_back(m_rowModel.assetDetail(m_focusedIndex));
    }

    if (targets.isEmpty() || dropUploadPlaceholders(targets))
        return;

    m_exportFailures.clear(); // the user has moved on from earlier results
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

void Backend::performBatchExport(const QVector<LightAsset> &assets, const QString &destDir,
                                 const exporting::Options &options) {
    if (assets.isEmpty())
        return;
    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    // Looking for free names reads the folder, which can be slow or on a network.
    m_ioPool.start([this, self, assets, destDir, options, sessionGen = m_transferSessionGen, locker] {
        const auto items = claimExportPaths(assets, destDir, options.format); // ~Backend waits for m_ioPool
        QMetaObject::invokeMethod(
            this,
            [self, items, options, sessionGen, locker] {
                if (!self)
                    return;
                if (items.isEmpty())
                    self->setError(tr("Choose a location on this computer."));
                else if (options.format == exporting::Format::Original)
                    self->startExport(items, sessionGen);
                else
                    self->startConvertedExport(items, options, sessionGen);
            },
            Qt::QueuedConnection);
    });
}

QVector<QPair<LightAsset, QString>> Backend::claimExportPaths(const QVector<LightAsset> &assets,
                                                              const QString &destDir, exporting::Format format) {
    const QDir targetDir(destDir);
    const QString expectedDir = QDir::cleanPath(targetDir.absolutePath());
    QHash<QString, int> tried; // name -> numbers used up, so many equal names don't start over each time
    QVector<QPair<LightAsset, QString>> items;
    items.reserve(assets.size());
    const auto release = [this](const QString &path) {
        QMutexLocker lock(&m_exportDestsMutex);
        m_exportDests.remove(path);
    };
    for (const LightAsset &asset : assets) {
        const QString baseName = exporting::suggestedFilename(asset.filename, asset.assetId, format);
        const QFileInfo fi(baseName);
        const QString stem = fi.completeBaseName().isEmpty() ? QStringLiteral("photo") : fi.completeBaseName();
        const QString ending = fi.suffix().isEmpty() ? QString() : QLatin1Char('.') + fi.suffix();
        int &number = tried[baseName];
        QString destPath;
        while (true) {
            destPath = targetDir.filePath(number == 0 ? baseName : stem + QLatin1Char('_') + QString::number(number) + ending);
            ++number;
            {
                QMutexLocker lock(&m_exportDestsMutex);
                if (m_exportDests.contains(destPath)) // this batch, or an export still running
                    continue;
                m_exportDests.insert(destPath);
            }
            // Claimed first, then looked up without the lock: the GUI thread takes it too.
            if (!QFileInfo::exists(destPath))
                break;
            release(destPath);
        }
        items.push_back({asset, destPath});
        if (QDir::cleanPath(QFileInfo(destPath).absolutePath()) != expectedDir) {
            for (const auto &item : std::as_const(items))
                release(item.second);
            return {};
        }
    }
    return items;
}

namespace {
// Receiving apps may read a dropped file well after the drop (a browser reads it when the
// page does), so staged batches stay for an hour and are swept on the next drag or start.
constexpr qint64 kDragStagingMaxAgeSecs = 3600;

struct DragStaged {
    QList<QUrl> urls;
    QImage preview;
    QString firstErr;
};

DragStaged stageDragBatchOnWorker(const QString &root, const QString &batchDir,
                                  const QVector<dragout::Source> &sources, const QString &thumbPath,
                                  const QColor &accent, const QColor &accentText, qreal dpr,
                                  const std::shared_ptr<std::atomic<bool>> &released) {
    DragStaged out;
    dragout::pruneStaging(root, kDragStagingMaxAgeSecs);
    out.urls = dragout::stageFiles(sources, batchDir, &out.firstErr, [&] { return released->load(); });
    if (!released->load())
        out.preview = dragout::composePreview(thumbPath, int(sources.size()), accent, accentText, dpr);
    return out;
}
} // namespace

QString Backend::dragStagingRoot() const {
    return QDir(m_cache.cacheRoot()).filePath(QStringLiteral("drag"));
}

QString Backend::exportStagingRoot() const {
    return QDir(m_cache.cacheRoot()).filePath(QStringLiteral("export"));
}

void Backend::beginDragOut(int flatIndex, const QColor &accent, const QColor &accentText) {
    if (m_dragOut.active) {
        if (m_dragOut.failure.isEmpty())
            return;
        resetDragOut(); // its release never came
    }
    m_dragAlbum.reset();

    std::optional<LightAsset> pressed;
    std::optional<LightAsset> singleAsset;
    SnapshotPtr selectionSnap;
    bool selectAll = false;
    QHash<QString, AssetLocator> selectedKeys;
    int count = 0;

    if (flatIndex < 0) {
        pressed = currentViewerLightAsset();
        if (!pressed)
            return;
        if (pressed->sourceId == QLatin1String("upload")) {
            setNotice(tr("This file is still uploading to iCloud."));
            return;
        }
        singleAsset = *pressed;
        count = 1;
    } else if (m_rowModel.isLoaded(flatIndex)) {
        pressed = m_rowModel.assetDetail(flatIndex);
        if (isSelected(flatIndex)) {
            count = selectedCount();
            if (count <= 0 || !m_rowModel.snapshot())
                return;
            // Shallow COW copy so PhotoRowModel::fillLoaded on the GUI thread cannot race with the worker.
            selectionSnap = makeSnapshot(*m_rowModel.snapshot());
            selectAll = m_selectAll;
            selectedKeys = m_selectedKeys;
        } else {
            if (pressed->sourceId == QLatin1String("upload")) {
                setNotice(tr("This file is still uploading to iCloud."));
                return;
            }
            singleAsset = *pressed;
            count = 1;
        }
    } else {
        return;
    }

    // Recently Deleted is read-only; photos of Shared Albums and uploads can't be in an album.
    const bool readOnly = m_activeView == QLatin1String("deleted");
    m_dragAlbum = DragAlbum{};
    if (!singleAsset) {
        m_dragAlbum->tooMany = count > kMaxAssetWrite;
        if (!readOnly)
            m_dragAlbum->ids = assetIds(selectionWrite().assets);
        m_dragAlbum->leftOut = count - int(m_dragAlbum->ids.size());
    } else if (!readOnly && singleAsset->sourceId == QLatin1String("icloud") && !singleAsset->assetId.isEmpty()) {
        m_dragAlbum->ids = {singleAsset->assetId};
    }

    const int sessionGen = m_transferSessionGen;
    m_dragOut.active = true;
    m_dragOut.id = ++m_dragOutSeq;
    m_dragOut.count = count;
    m_dragOut.lookupKey = singleAsset ? singleAsset->compositeKey() : QString();
    if (singleAsset)
        m_dragOut.lookupTier = dragout::handoutTier(*singleAsset);
    m_dragOut.released = std::make_shared<std::atomic<bool>>(false);
    m_dragOut.sources.clear();
    m_dragOut.pending.clear();
    m_dragOut.thumbPath.clear();
    m_dragOut.accent = accent;
    m_dragOut.accentText = accentText;
    emit dragOutChanged();

    const int id = m_dragOut.id;
    const auto released = m_dragOut.released;
    const QString thumbKey = pressed->thumbChecksum.isEmpty() ? pressed->compositeKey() : pressed->thumbChecksum;
    const QString root = dragStagingRoot();
    const QString batchDir = QDir(root).filePath(
        QStringLiteral("%1-%2").arg(QDateTime::currentMSecsSinceEpoch()).arg(id));
    const auto *gui = qobject_cast<QGuiApplication *>(QCoreApplication::instance());
    const qreal dpr = gui ? gui->devicePixelRatio() : 1.0;

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    const CatalogDb *db = &m_db;
    const QString dbPath = m_db.dbPath();
    const CacheManager *cache = &m_cache;
    const std::atomic<bool> *stopping = &m_stopping;

    // Selection scanning, checksum/cache lookups and staging all run on m_ioPool (#528, #537).
    m_ioPool.start([self, db, dbPath, cache, stopping, id, sessionGen, released, thumbKey, root, batchDir,
                    accent, accentText, dpr, singleAsset, selectionSnap, selectAll, selectedKeys, locker] {
        const auto cancelled = [&] { return released->load() || stopping->load(); };
        if (!self || cancelled())
            return;

        QVector<LightAsset> assets;
        int skippedUploads = 0;
        if (singleAsset) {
            assets.push_back(*singleAsset);
        } else {
            const QList<int> indices = selectedIndicesInSnapshot(*selectionSnap, selectAll, selectedKeys, cancelled);
            if (cancelled())
                return;
            assets.reserve(indices.size());
            for (int idx : indices) {
                if (cancelled())
                    return;
                const GridPhoto photo = selectionSnap->photo(idx);
                if (photo.source() == "upload") {
                    ++skippedUploads;
                    continue;
                }
                assets.push_back(photo.toLightAsset());
            }
            if (assets.isEmpty()) {
                QMetaObject::invokeMethod(
                    self.data(),
                    [self, id, skippedUploads, locker] {
                        if (!self || !self->m_dragOut.active || self->m_dragOut.id != id)
                            return;
                        if (skippedUploads > 0)
                            self->failDragOut(tr("This file is still uploading to iCloud."), false);
                        else
                            self->resetDragOut();
                    },
                    Qt::QueuedConnection);
                return;
            }
        }

        std::unique_ptr<CatalogDb> localDb;
        const CatalogDb *reader = nullptr;
        if (assets.size() > 1) {
            localDb = std::make_unique<CatalogDb>(dbPath);
            if (localDb->openReadOnly())
                reader = localDb.get();
        }
        const CatalogDb &readDb = reader ? *reader : *db;

        struct PendingFetch {
            QString sourceId;
            QString assetId;
            CacheTier tier;
        };
        QVector<dragout::Source> sources;
        QHash<QString, int> pending;
        QVector<PendingFetch> pendingFetches;
        sources.reserve(assets.size());
        for (const LightAsset &a : std::as_const(assets)) {
            if (cancelled())
                return;
            const auto stored = readDb.getAsset(a.sourceId, a.assetId);
            const LightAsset &full = stored ? *stored : a;
            sources.push_back(dragout::resolveSource(full, *cache, reader));
            if (sources.last().path.isEmpty()) {
                pending.insert(full.compositeKey(), int(sources.size()) - 1);
                pendingFetches.push_back({full.sourceId, full.assetId, sources.last().fetchTier});
                if (pending.size() > kMaxHandoutDownloads)
                    break; // refused below: looking up the rest of a large selection would stall the drag
            }
        }
        if (cancelled())
            return;
        if (pending.size() > kMaxHandoutDownloads) {
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, locker] {
                    if (!self || !self->m_dragOut.active || self->m_dragOut.id != id)
                        return;
                    self->failDragOut(
                        tr("Too many of these photos still need downloading to drag them. Drag fewer, or use Export."), false);
                },
                Qt::QueuedConnection);
            return;
        }

        const QString thumbPath = cache->lookupPath(thumbKey, CacheTier::Thumb, false, reader);
        if (cancelled())
            return;

        if (pending.isEmpty()) {
            DragStaged staged = stageDragBatchOnWorker(root, batchDir, sources, thumbPath,
                                                       accent, accentText, dpr, released);
            if (!self)
                return;
            QMetaObject::invokeMethod(
                self.data(),
                [self, id, batchDir, urls = std::move(staged.urls), preview = std::move(staged.preview),
                 firstErr = std::move(staged.firstErr), skippedUploads, locker] {
                    if (self)
                        self->finishDragStaging(id, batchDir, urls, preview, firstErr, skippedUploads);
                },
                Qt::QueuedConnection);
            return;
        }

        QMetaObject::invokeMethod(
            self.data(),
            [self, id, sessionGen, sources = std::move(sources), pending = std::move(pending),
             pendingFetches = std::move(pendingFetches), thumbPath, skippedUploads, locker] {
                if (!self || !self->m_dragOut.active || self->m_dragOut.id != id)
                    return;
                self->m_dragOut.lookupKey.clear();
                if (sessionGen != self->m_transferSessionGen) {
                    self->failDragOut(self->noDownloadReason());
                    return;
                }
                if (skippedUploads > 0)
                    self->setNotice(tr("Skipped %Ln files still uploading to iCloud.", "", skippedUploads));
                self->m_dragOut.sources = sources;
                self->m_dragOut.pending = pending;
                self->m_dragOut.count = int(self->m_dragOut.sources.size());
                self->m_dragOut.thumbPath = thumbPath;
                emit self->dragOutChanged();
                for (const PendingFetch &pf : pendingFetches) {
                    self->requestAssetFromSource(pf.sourceId, pf.assetId, pf.tier, true);
                    if (!self->m_dragOut.active || self->m_dragOut.id != id || !self->m_dragOut.failure.isEmpty())
                        return; // a download that can't arrive ended it
                }
                self->setDragBusyCursor(true);
            },
            Qt::QueuedConnection);
    });
}

void Backend::endDragGesture() {
    if (!m_dragOut.active)
        return;
    const bool downloading = !m_dragOut.pending.isEmpty();
    const QString failure = m_dragOut.failure;
    const bool isError = m_dragOut.failureIsError;
    resetDragOut();
    if (!failure.isEmpty())
        isError ? setError(failure) : setNotice(failure);
    // The downloads carry on, so the next drag of these photos starts at once.
    else if (downloading)
        setNotice(tr("Still downloading. Drag again in a moment."));
}

// The files can't go out. While the photos can still be dropped on an album, which needs no
// files, the drag goes on inside the window and the reason waits for the release.
void Backend::failDragOut(const QString &message, bool isError) {
    const bool albumsTakeIt = (canAlbums() && !m_ownAlbums.isEmpty())
                              || (canSharedAlbums() && !m_postableAlbums.isEmpty());
    if (!albumsTakeIt) {
        resetDragOut();
        isError ? setError(message) : setNotice(message);
        return;
    }
    m_dragOut.failure = message;
    m_dragOut.failureIsError = isError;
    m_dragOut.released->store(true);
    cancelDragDownloads();
    setDragBusyCursor(false);
    emit dragOutChanged();
}

void Backend::cancelDragDownloads() {
    const QHash<QString, int> pending = std::exchange(m_dragOut.pending, {});
    m_dragOut.lookupKey.clear();
    for (auto it = pending.cbegin(); it != pending.cend(); ++it) {
        const qsizetype bar = it.key().indexOf(QLatin1Char('|'));
        cancelUnlessAwaited(it.key().left(bar), it.key().mid(bar + 1), m_dragOut.sources.at(it.value()).fetchTier);
    }
}

QString Backend::albumShown() const {
    if (m_activeView != QLatin1String("album") || (m_viewerOpen && !m_mapViewerAssets.isEmpty()))
        return {};
    return m_activeAlbumId;
}

int Backend::dragAlbumCount() const {
    return m_dragAlbum ? int(m_dragAlbum->ids.size()) : 0;
}

QString Backend::dragAlbumProblem(const QString &albumId) const {
    if (!m_dragAlbum)
        return {};
    const auto album = std::find_if(m_albums.cbegin(), m_albums.cend(),
                                    [&](const AlbumInfo &a) { return a.albumId == albumId; });
    if (album != m_albums.cend() && album->kind == QLatin1String("shared")) {
        // Posted after the sheet asks, as when chosen there (#779).
        const bool postable = std::any_of(m_postableAlbums.cbegin(), m_postableAlbums.cend(),
                                          [&](const AlbumRow &a) { return a.albumId == albumId; });
        if (!postable)
            return tr("This Shared Album doesn’t take photos from Chitra.");
        if (!m_icloudWrites || !canSharedAlbums())
            return tr("Can’t add to albums right now");
    } else {
        if (album != m_albums.cend() && album->kind == QLatin1String("folder"))
            return tr("Folders hold albums, not photos. Drop on an album inside it.");
        if (album == m_albums.cend() || album->sourceId != QLatin1String("icloud"))
            return tr("This album can’t take photos. Choose an album of your own.");
        if (!m_icloudWrites || !canAlbums())
            return tr("Can’t add to albums right now");
        if (albumShown() == albumId)
            return tr("Already in “%1”.").arg(album->title.isEmpty() ? tr("Untitled Album") : album->title);
    }
    if (m_dragAlbum->tooMany)
        return tr("Select up to %Ln photos at a time", "", kMaxAssetWrite);
    if (m_dragAlbum->ids.isEmpty())
        return tr("These photos can’t be added to an album.");
    // As writeTarget(): one change to these photos at a time.
    if (!m_favoriteAssets.isEmpty() || !m_deleteKeys.isEmpty() || removingFromAlbum())
        return tr("Still saving your last change. Try again in a moment.");
    return {};
}

bool Backend::dropDragOnAlbum(const QString &albumId) {
    if (!m_dragAlbum)
        return false;
    const QString problem = dragAlbumProblem(albumId);
    const AlbumPicker::Target target{m_dragAlbum->ids, m_dragAlbum->leftOut};
    m_dragAlbum.reset();
    if (m_dragOut.active) { // no files are wanted any more
        cancelDragDownloads();
        resetDragOut();
    }
    if (!problem.isEmpty()) {
        setError(problem);
        return false;
    }
    const bool shared = std::any_of(m_postableAlbums.cbegin(), m_postableAlbums.cend(),
                                    [&](const AlbumRow &a) { return a.albumId == albumId; });
    return m_albumPicker->addDropped(albumId, shared, target);
}

void Backend::onDragAssetReady(const QString &key, CacheTier tier, const QString &localPath) {
    if (!m_dragOut.active)
        return;
    const auto it = m_dragOut.pending.find(key);
    if (it == m_dragOut.pending.end())
        return;
    dragout::Source &src = m_dragOut.sources[it.value()];
    if (src.fetchTier != tier || localPath.isEmpty())
        return;
    src.path = localPath;
    if (tier == CacheTier::Video)
        src.fileName = QFileInfo(src.fileName).completeBaseName() + QLatin1Char('.') + QFileInfo(localPath).suffix();
    m_dragOut.pending.erase(it);
    if (m_dragOut.pending.isEmpty()) {
        setDragBusyCursor(false);
        stageDragOut();
    }
}

void Backend::onDragAssetFailed(const QString &key, CacheTier tier, const QString &reason) {
    if (!m_dragOut.active)
        return;
    const auto it = m_dragOut.pending.constFind(key);
    if (it == m_dragOut.pending.cend() || m_dragOut.sources.at(it.value()).fetchTier != tier)
        return;
    failDragOut(reason.isEmpty() ? tr("Download failed.") : reason);
}

void Backend::resetDragOut() {
    const bool wasActive = m_dragOut.active;
    m_dragOut.active = false;
    m_dragOut.count = 0;
    m_dragOut.lookupKey.clear();
    if (m_dragOut.released)
        m_dragOut.released->store(true);
    m_dragOut.sources.clear();
    m_dragOut.pending.clear();
    m_dragOut.thumbPath.clear();
    m_dragOut.failure.clear();
    setDragBusyCursor(false);
    if (wasActive)
        emit dragOutChanged();
}

void Backend::setDragBusyCursor(bool busy) {
    if (busy == m_dragBusyCursor || !qobject_cast<QGuiApplication *>(QCoreApplication::instance()))
        return;
    m_dragBusyCursor = busy;
    // An override cursor follows the pointer outside the window while the button is held.
    if (busy)
        QGuiApplication::setOverrideCursor(QCursor(Qt::BusyCursor));
    else
        QGuiApplication::restoreOverrideCursor();
}

void Backend::stageDragOut() {
    const int id = m_dragOut.id;
    const QString root = dragStagingRoot();
    const QString batchDir = QDir(root).filePath(
        QStringLiteral("%1-%2").arg(QDateTime::currentMSecsSinceEpoch()).arg(id));
    const QVector<dragout::Source> sources = m_dragOut.sources;
    const QString thumbPath = m_dragOut.thumbPath;
    const QColor accent = m_dragOut.accent;
    const QColor accentText = m_dragOut.accentText;
    const auto *gui = qobject_cast<QGuiApplication *>(QCoreApplication::instance());
    const qreal dpr = gui ? gui->devicePixelRatio() : 1.0;

    auto locker = std::make_shared<QEventLoopLocker>();
    QPointer<Backend> self(this);
    m_ioPool.start([self, id, root, batchDir, sources, thumbPath, accent, accentText, dpr, locker,
                    released = m_dragOut.released] {
        DragStaged staged = stageDragBatchOnWorker(root, batchDir, sources, thumbPath,
                                                   accent, accentText, dpr, released);
        if (!self)
            return;
        QMetaObject::invokeMethod(
            self.data(),
            [self, id, batchDir, urls = std::move(staged.urls), preview = std::move(staged.preview),
             firstErr = std::move(staged.firstErr), locker] {
                if (self)
                    self->finishDragStaging(id, batchDir, urls, preview, firstErr);
            },
            Qt::QueuedConnection);
    });
}

void Backend::finishDragStaging(int id, const QString &batchDir, const QList<QUrl> &urls,
                                const QImage &preview, const QString &firstErr, int skippedUploads) {
    if (!m_dragOut.active || m_dragOut.id != id) {
        // Released, or a newer drag began: nobody will read these copies.
        m_ioPool.start([batchDir] { QDir(batchDir).removeRecursively(); });
        return;
    }
    if (!firstErr.isEmpty())
        appendDebugLog(QStringLiteral("Drag staging: %1").arg(firstErr));
    if (urls.isEmpty()) {
        failDragOut(tr("Couldn’t prepare the photos for dragging."));
        return;
    }
    resetDragOut();
    if (skippedUploads > 0)
        setNotice(tr("Skipped %Ln files still uploading to iCloud.", "", skippedUploads));
    if (m_dragLauncher)
        m_dragLauncher(urls, preview);
    else
        launchSystemDrag(urls, preview);
}

void Backend::launchSystemDrag(const QList<QUrl> &urls, const QImage &preview) {
    auto *mime = new QMimeData;
    mime->setUrls(urls); // text/uri-list: browsers, file managers, chat and Electron apps
    // QDragManager deletes the QDrag once the drop is done.
    auto *drag = new QDrag(this);
    drag->setMimeData(mime);
    if (!preview.isNull()) {
        drag->setPixmap(QPixmap::fromImage(preview));
        const qreal dpr = preview.devicePixelRatio();
        drag->setHotSpot(QPoint(qRound(preview.width() / dpr / 2), qRound(preview.height() / dpr / 2)));
    }
    drag->exec(Qt::CopyAction, Qt::CopyAction);
}

void Backend::refreshNow() {
    if (m_opts.demo)
        return; // nothing to refresh: the sample library never changes
    if (!m_db.isOpen() && m_authState == QLatin1String("already_open")) {
        retryAuth(); // nothing here can sync, so R starts Chitra again as Retry does (#729)
        return;
    }
    clearNotice();
    updateRecentCutoff();
    appendDebugLog(QStringLiteral("Manual library refresh requested."));
    if (m_icloudSource && (m_activeSourceId.isEmpty() || m_activeSourceId == QLatin1String("icloud")
                           || m_activeSourceId == QLatin1String("icloud_shared"))) {
        if (m_icloudSource->isRunning() || m_opts.autoStartICloud)
            m_icloudSource->refresh();
        if (m_syncPaused && m_authState == QLatin1String("authenticated"))
            setNotice(tr("Sync is paused. Press Shift+R to resume."));
    }
}

void Backend::setSyncPaused(bool paused) {
    if (m_syncPaused == paused || m_opts.demo)
        return;
    m_syncPaused = paused;
    m_settings->setValue(QStringLiteral("icloud/sync_paused"), paused);
    appendDebugLog(paused ? QStringLiteral("iCloud sync paused.") : QStringLiteral("iCloud sync resumed."));
    if (m_icloudSource)
        m_icloudSource->setSyncPaused(paused);
    if (m_previews)
        m_previews->setEnabled(!paused && !m_previewWindowHidden && m_previewStorageAvailable
                              && m_authState == QLatin1String("authenticated"));
    emit syncChanged();
}

void Backend::markNewestSeen() {
    if (!hasUnseenNewPhotos())
        return;
    m_seenAddedMs = m_newestAddedMs;
    emit newPhotosChanged();
    // Its own connection: a sync holding the write lock must not stall the GUI's.
    m_ioPool.start([dbPath = m_db.dbPath(), seen = m_seenAddedMs] {
        CatalogDb db(dbPath);
        if (db.openExisting())
            db.setNewPhotosCutoff(QStringLiteral("icloud"), seen);
    });
}

void Backend::retireSeenPhotos() {
    if (m_seenAddedMs <= m_rowModel.newCutoffEpochMs())
        return;
    m_rowModel.setNewCutoffEpochMs(m_seenAddedMs);
    if (m_newestAddedMs <= m_seenAddedMs)
        m_newPhotoCount = 0;
    emit newPhotosChanged();
    reloadCatalog(ReloadKind::Delta); // recounts what arrived after the seen ones
}

void Backend::onWindowActivated() {
    retireSeenPhotos();
    updateRecentCutoff();
    m_previewWindowHidden = false;
    if (m_previews)
        m_previews->setEnabled(!m_syncPaused && m_previewStorageAvailable && m_authState == QLatin1String("authenticated"));
    // `chitra index` may have run in the meantime.
    if (m_activeView == QLatin1String("people") && !m_people->problem().isEmpty())
        m_people->refresh();
    if (m_lastFocusRefresh.isValid() && m_lastFocusRefresh.elapsed() < 20000)
        return;
    m_lastFocusRefresh.start();
    if (!m_icloudSource)
        return;
    if (m_authState == QLatin1String("authenticated")) {
        m_icloudSource->refresh(true);
    } else if (m_authState == QLatin1String("offline") && m_opts.autoStartICloud && !m_opts.syncExecutable.isEmpty()) {
        // Reconnect when the user returns to Chitra, restarting the sidecar if it stopped.
        m_icloudSource->refresh();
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
    if (!m_db.isOpen() && m_authState == QLatin1String("already_open")) { // nothing else was set up (#729)
        emit relaunchRequested(m_opts.arguments); // as it was started; only on the user's word, so no loop
        return;
    }
    appendDebugLog(QStringLiteral("Retrying iCloud session resume."));
    if (m_icloudSource)
        m_icloudSource->resumeAuth(m_appleId);
}

void Backend::signOut(bool removeLibrary) {
    clearNotice();
    appendDebugLog(removeLibrary ? QStringLiteral("Signing out of iCloud and removing the library from this computer.")
                                 : QStringLiteral("Signing out of iCloud."));
    if (!removeLibrary) {
        startSignOut(false);
        return;
    }
    ++m_libraryRemovals;
    if (m_townNames)
        m_townNames->forget();
    m_uploads->dropUnfinished();
    closeViewer();
    setView(QStringLiteral("all")); // where its progress shows
    whenIndexStopped([this] { startSignOut(true); }); // the index goes too
}

void Backend::startSignOut(bool removeLibrary) {
    if (removeLibrary)
        m_removingBytes = qMax<qint64>(0, m_lastThumbBytes) + m_lastPreviewBytes + qMax<qint64>(0, m_lastOriginalsBytes);
    const bool mismatch = m_authState == QLatin1String("account_mismatch");
    m_appleId.clear();
    m_authHint.clear();
    if (m_icloudSource) {
        m_icloudSource->signOut(removeLibrary);
    } else {
        m_authState = QStringLiteral("needs_login");
        emit authChanged();
    }
    // Unless it failed (no sidecar), or ended an export, whose result is the news then.
    if (!removeLibrary && !mismatch && m_wholeLibraryCount > 0 && m_errorMessage.isEmpty())
        setNotice(tr("Signed out. Your library is still here to browse offline."));
}

void Backend::exploreSampleLibrary() {
    if (!m_opts.demo && sampleLibraryAvailable())
        emit relaunchRequested({QStringLiteral("--demo")});
}

void Backend::leaveSampleLibrary() {
    if (m_opts.demo)
        emit relaunchRequested({QStringLiteral("--sign-in")});
}

void Backend::clearLibrary() {
    clearNotice();
    appendDebugLog(QStringLiteral("Clearing the previous account's library."));
    ++m_libraryRemovals;
    if (m_townNames)
        m_townNames->forget();
    closeViewer();
    whenIndexStopped([this] {
        if (m_icloudSource)
            m_icloudSource->clearLibrary();
    });
}

void Backend::setHeldDeletions(int count, bool ignored) {
    const int before = heldDeletions();
    m_heldDeletions = count;
    m_heldDeletionsIgnored = ignored && count > 0;
    if (heldDeletions() == before)
        return;
    // Decided: the review has nothing left to show, or nothing left to decide.
    if (heldDeletions() == 0 && m_activeView == QLatin1String("deletions"))
        setView(QStringLiteral("all"));
    emit heldDeletionsChanged();
}

void Backend::applyHeldDeletions() {
    if (!m_icloudSource || heldDeletions() == 0)
        return;
    // Answered: catalog_batch refreshes the grid, and the sidecar asks again if it can't.
    m_icloudSource->applyDeletions(m_heldRevision);
    setHeldDeletions(m_heldDeletions, true);
}

QString Backend::waitingAlbumTitle() const {
    if (m_waitingAlbums.size() != 1)
        return {};
    for (const AlbumInfo &album : m_albums) {
        if (album.sourceId == QLatin1String("icloud") && album.albumId == m_waitingAlbums.constFirst())
            return shortAlbumTitle(album.title);
    }
    return {};
}

void Backend::cancelWaitingAlbumAdds() {
    if (m_icloudSource && m_waitingAlbumAdds > 0)
        m_icloudSource->cancelWaitingAlbumAdds(); // album_waiting answers
}

void Backend::ignoreHeldDeletions() {
    setHeldDeletions(m_heldDeletions, true);
}

void Backend::setLibraryRemovalPercent(int percent) {
    if (m_libraryRemovalPercent == percent)
        return;
    m_libraryRemovalPercent = percent;
    emit libraryRemovalChanged();
}

void Backend::onLibraryCleared() {
    ++m_libraryRemovals; // also one resumed at startup, or a copy begun since signOut()
    if (m_townNames)
        m_townNames->forget();
    setHeldDeletions(0, false);
    if (std::exchange(m_waitingAlbumAdds, 0) > 0) { // the sidecar forgot them with the library
        m_waitingAlbums.clear();
        emit albumWaitingChanged();
    }
    m_autoIndex->cancel();
    if (m_indexJob)
        m_indexJob->abandon();
    // Nothing of the old library may stay reachable: views, history, details or pixels.
    m_parked = {};
    m_pendingUploadFocus = {};
    m_pendingUploadViewer = {};
    m_pendingUploadSelections.clear();
    m_explicitSelectionEdits.clear();
    m_terminalUploadKeys.clear();
    m_lastReplacedUploadId = 0;
    m_namedPeople.clear();
    if (m_people)
        m_people->clear();
    // What the shelf under the search field offers, and recent searches, without making either now.
    if (!(m_search && m_search->forgetLibrary()))
        SearchSuggestions::forgetRecents(m_opts.dataDir);
    if (!m_favoriteAssets.isEmpty())
        clearFavoriteWrite();
    if (!m_deleteKeys.isEmpty()) {
        m_deleteKeys.clear();
        m_deleteIsVideo = false;
        emit deleteChanged();
    }
    m_nav = {};
    if (m_library != Library::Both)
        saveLibrary(Library::Both);
    m_pendingExportAssets.clear();
    m_pendingDialogExportAssets.clear();
    m_pendingDialogExportAlbum.clear();
    if (m_exporter)
        m_exporter->cancel();
    if (m_imageProvider)
        m_imageProvider->clearMemoryCache();
    // As on a first launch: the new account's library arriving isn't news.
    m_seenAddedMs = 0;
    m_rowModel.setNewCutoffEpochMs(0);
    m_ioPool.start([dbPath = m_db.dbPath(), now = QDateTime::currentMSecsSinceEpoch()] {
        CatalogDb db(dbPath);
        if (db.openExisting())
            db.setNewPhotosCutoff(QStringLiteral("icloud"), now);
    });
    applyGridView(QStringLiteral("all"), {}, {}, {}, {}); // reads the catalog from scratch
    emit navigationChanged();
    if (m_loader)
        m_loader->startAlbumsRead(m_library);
    scheduleCacheLimitEnforce();
}

void Backend::clearNotice() {
    m_noticeTimer.stop();
    m_exportFailures.clear();
    m_errorFromICloud = false;
    if (!m_errorMessage.isEmpty() || !m_noticeMessage.isEmpty()) {
        m_errorMessage.clear();
        m_noticeMessage.clear();
        emit noticeChanged();
    }
}

void Backend::reformatDates() {
    if (m_search)
        m_search->catalogChanged(); // the names of the kinds
    m_rowModel.reformatLabels();
    rebuildSummariesIfActive();
    if (m_rowModel.rowCount() > 0) {
        const int row = (m_focusedIndex >= 0) ? m_rowModel.rowForAssetIndex(m_focusedIndex) : 0;
        updateActiveMonthForRow(qMax(0, row));
    }
    if (m_info)
        m_info->reformatDates();
    if (m_viewerOpen) {
        QScopedValueRollback<bool> guard(m_reformattingDates, true);
        emit viewerChanged();
    }
    if (m_icloudSource) {
        const QString translated = m_icloudSource->retranslateAuthHint();
        if (translated != m_authHint) {
            m_authHint = translated;
            emit authChanged();
        }
        if (m_errorFromICloud) {
            const QString translatedErr = m_icloudSource->retranslateLastError();
            setError(translatedErr);
            m_errorFromICloud = !translatedErr.isEmpty();
        }
    }
}

QString Backend::appVersion() const {
    return chitra::buildVersion();
}

void Backend::copyDiagnostics() {
    QStringList lines;
    lines << QStringLiteral("Chitra: %1").arg(appVersion());
    lines << QStringLiteral("Qt: %1 (platform: %2)").arg(QString::fromLatin1(qVersion()), QGuiApplication::platformName());
    lines << QStringLiteral("OS: %1 (%2)").arg(QSysInfo::prettyProductName(), QSysInfo::currentCpuArchitecture());
#ifdef CHITRA_HAVE_LIBHEIF
    lines << QStringLiteral("HEIF tiled decode: compiled-in");
#else
    lines << QStringLiteral("HEIF tiled decode: fallback");
#endif
    lines << QStringLiteral("Auth: %1 | Sync: %2 | Paused: %3")
                 .arg(m_authState, m_syncPhase, m_syncPaused ? QStringLiteral("yes") : QStringLiteral("no"));
    lines << QStringLiteral("Sidecar: %1").arg(m_opts.syncExecutable.isEmpty() ? QStringLiteral("missing") : QStringLiteral("configured"));
    lines << QStringLiteral("Cache: %1 MB thumbs, %2 MB originals (limit %3 GB, auto=%4)")
                 .arg(cacheThumbMb(), 0, 'f', 1)
                 .arg(cacheOriginalsMb(), 0, 'f', 1)
                 .arg(cacheLimitInForceGb(), 0, 'f', 1)
                 .arg(cacheLimitGb() == 0 ? QStringLiteral("yes") : QStringLiteral("no"));
    if (!m_debugLogs.isEmpty()) {
        lines << QString();
        lines << QStringLiteral("Recent redacted log:");
        const int start = qMax(0, m_debugLogs.size() - 50);
        for (int i = start; i < m_debugLogs.size(); ++i)
            lines << redactLogLine(m_debugLogs.at(i));
    }
    if (QClipboard *cb = QGuiApplication::clipboard())
        cb->setText(lines.join(QLatin1Char('\n')));
    setNotice(tr("Diagnostics copied. Check for private details before sharing."));
}

void Backend::reportPlaybackError(const QString &message) {
    const QString cleaned = message.trimmed();
    if (cleaned.isEmpty())
        setError(tr("Can’t play videos. Check that Qt Multimedia and FFmpeg codecs are installed."));
    else
        setError(tr("Couldn’t play this video. %1").arg(cleaned));
}

void Backend::appendDebugLog(const QString &line) {
    const QString trimmed = redactLogLine(line.trimmed());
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

QVariantList Backend::settings() const {
    QVariantList out;
    for (const config::Setting &setting : config::schema()) {
        const bool locked = config::setByEnvironment(setting);
        out << QVariantMap{
            {QStringLiteral("id"), setting.id},
            {QStringLiteral("type"), setting.type == config::Type::Bool     ? QStringLiteral("bool")
                                     : setting.type == config::Type::Choice ? QStringLiteral("choice")
                                                                            : QStringLiteral("number")},
            {QStringLiteral("choices"), setting.choices},
            {QStringLiteral("value"), m_config.value(setting.id)},
            {QStringLiteral("defaultValue"), setting.defaultValue},
            {QStringLiteral("min"), setting.min},
            {QStringLiteral("max"), setting.max},
            {QStringLiteral("live"), setting.live},
            {QStringLiteral("lockedBy"), locked ? QString::fromLatin1(setting.env) : QString()},
        };
    }
    return out;
}

void Backend::setSetting(const QString &id, const QVariant &value) {
    const config::Setting *setting = config::find(id);
    if (!setting || config::setByEnvironment(*setting))
        return;
    // A reset (null) always reaches the file, even when the value in force is the default
    // already: it removes a line that spells the default out.
    const bool reset = value.isNull();
    if (id == QLatin1String("cache.limit_gb")) { // applies at once, as Diagnostics shows
        if (reset && cacheLimitGb() == 0)
            saveSetting(id, QVariant()); // Auto already (limit_gb = 0)
        else
            setCacheLimitGb(reset ? 0 : qRound(value.toDouble()));
        return;
    }
    const QVariant requested = reset ? setting->defaultValue : value;
    if (setting->type == config::Type::Choice && !setting->choices.contains(requested.toString()))
        return;
    const QVariant wanted = setting->type == config::Type::Bool     ? QVariant(requested.toBool())
                            : setting->type == config::Type::Choice ? QVariant(requested.toString())
                                                                    : QVariant(requested.toDouble());
    if (!reset && wanted == m_config.value(id))
        return;
    // Not once it is saved and read again: Chitra may be closed before that.
    if (id == QLatin1String("icloud.work_after_close") && m_icloudSource)
        m_icloudSource->setWorkAfterClose(wanted.toBool());
    saveSetting(id, wanted == setting->defaultValue ? QVariant() : wanted);
}

void Backend::openConfigFile() {
    if (!m_configWriter) {
        reportConfigProblem(tr("There’s no config.toml in this session."));
        return;
    }
    QPointer<Backend> self(this);
    config::Writer *writer = m_configWriter.get(); // ~Backend waits for m_ioPool
    m_ioPool.start([self, writer] {
        QString error;
        const config::Created created = writer->createDefaults(&error);
        QMetaObject::invokeMethod(qApp, [self, created, error, path = writer->path()] {
            if (!self)
                return;
            if (created == config::Created::Failed) {
                self->appendDebugLog(error);
                self->reportConfigProblem(tr("Couldn’t create %1. See Diagnostics for details.").arg(path));
                return;
            }
            if (created == config::Created::New)
                self->appendDebugLog(QStringLiteral("Created %1 with every setting at its default").arg(path));
            // Read and watch it now: behind a dotfiles symlink it may have appeared (made
            // here or elsewhere) in a folder the watch doesn't cover, so the editor's saves
            // would go unseen.
            self->m_configDebounce.start();
            // On the GUI thread, as QDesktopServices expects: it only hands the URL on.
            const QUrl url = QUrl::fromLocalFile(path);
            if (!self->openInDefaultApp(url)) {
                self->appendDebugLog(QStringLiteral("Couldn't open %1: no app took it").arg(path));
                self->reportConfigProblem(tr("Couldn’t open %1. Is there an app for text files?").arg(path));
            }
        }, Qt::QueuedConnection);
    });
}

void Backend::saveSetting(const QString &id, const QVariant &value) {
    ++m_configGeneration; // a read already under way predates this change
    m_config.values.insert(id, value.isNull() ? config::find(id)->defaultValue : value);
    emit settingsChanged();
    updateAutoIndex();
    if (!m_configWriter)
        return;
    m_configWriter->set(id, value);
    QPointer<Backend> self(this);
    config::Writer *writer = m_configWriter.get(); // ~Backend waits for m_ioPool
    m_ioPool.start([self, writer] {
        QString error;
        const bool saved = writer->flush(&error);
        QMetaObject::invokeMethod(qApp, [self, saved, error] {
            if (!self)
                return;
            if (!saved) {
                self->appendDebugLog(error);
                // Saves run on a pool of two and can report out of order: a newer one, or a
                // reload, may have written this one's values already.
                if (!self->m_configWriter->hasPending())
                    return;
                const QString problem = tr("Couldn’t save the setting to config.toml. See Diagnostics for details.");
                self->setError(problem);
                self->reportConfigProblem(problem, true);
                return;
            }
            self->settleSaveProblem();
            // Read the file again once saved: a read this change discarded may have carried
            // an edit made on disk meanwhile, and an unchanged file sends no new event.
            self->m_configDebounce.start();
        }, Qt::QueuedConnection);
    });
}

void Backend::watchConfig() {
    const QStringList watched = m_configWatcher.files() + m_configWatcher.directories();
    if (!watched.isEmpty())
        m_configWatcher.removePaths(watched);
    const QFileInfo file(m_opts.configPath);
    if (QFileInfo::exists(file.absolutePath()))
        m_configWatcher.addPath(file.absolutePath());
    if (file.exists())
        m_configWatcher.addPath(file.absoluteFilePath());
}

void Backend::reloadConfig() {
    watchConfig(); // a rename drops the file from the watch
    // Reads run on a pool of two, so they can finish out of order, and one that started
    // before a change made in the app may not have seen it: only the newest is applied.
    const quint64 generation = ++m_configGeneration;
    QPointer<Backend> self(this);
    config::Writer *writer = m_configWriter.get(); // ~Backend waits for m_ioPool
    m_ioPool.start([self, generation, writer] {
        // load() again, not just a read: settings a failed startup move left in
        // settings.ini keep applying, and move once the file can be saved.
        config::Values values = writer->reload();
        QMetaObject::invokeMethod(qApp, [self, generation, values = std::move(values)] {
            if (!self)
                return;
            self->settleSaveProblem(); // a reload saves what was waiting, once the file is fixed
            if (self->m_configGeneration == generation)
                self->applyConfig(values);
        }, Qt::QueuedConnection);
    });
}

// The cache limit applies at once; the rest are read at startup.
void Backend::applyConfig(const config::Values &values) {
    if (values.readFailed) { // keep what is in force until the file can be read again
        reportConfigWarnings(values.warnings);
        return;
    }
    const QVariant limit = values.value(QStringLiteral("cache.limit_gb"));
    const bool limitChanged =
        m_cacheLimitUnknown || limit != m_config.value(QStringLiteral("cache.limit_gb"));
    const bool changed = values.values != m_config.values;
    m_config.values = values.values;
    if (changed)
        emit settingsChanged();
    updateAutoIndex();
    if (m_icloudSource)
        m_icloudSource->setWorkAfterClose(m_config.value(QStringLiteral("icloud.work_after_close")).toBool());
    m_cacheLimitUnknown = false;
    if (limitChanged) {
        m_cacheLimitFixedBytes = cachelimit::fixedBytes(limit);
        emit cacheChanged();
        runCacheLimitEnforce();
    }
    reportConfigWarnings(values.warnings);
}

void Backend::reportConfigWarnings(const QStringList &warnings) {
    if (warnings == m_configWarnings)
        return;
    m_configWarnings = warnings;
    for (const QString &line : warnings)
        appendDebugLog(line);
    if (warnings.isEmpty())
        return;
    const QString problem = tr("Some settings in config.toml aren’t valid. See Diagnostics for details.");
    // Only logged while an error is up: a notice would replace it before it is read.
    if (m_errorMessage.isEmpty() && m_exportFailures.isEmpty())
        setNotice(problem);
    reportConfigProblem(problem);
}

// Which problem Preferences shows is decided here, as each is sent: the callbacks of a save and
// of opening the file can come back in either order.
void Backend::reportConfigProblem(const QString &message, bool failedSave) {
    m_saveProblemShown = failedSave;
    emit configProblem(message);
}

// Takes a failed save back from Preferences' footer once nothing waits to be saved any more,
// whichever save or reload wrote it. Other problems stay.
void Backend::settleSaveProblem() {
    if (m_saveProblemShown && m_configWriter && !m_configWriter->hasPending())
        reportConfigProblem({});
}

bool Backend::recording() const {
    return rec::on();
}

void Backend::markRecording() {
    if (!rec::on())
        return;
    rec::mark();
    rec::flushSoon("mark");
    // An error or export failures still showing stay: the mark is kept all the same.
    if (m_errorMessage.isEmpty() && m_exportFailures.isEmpty())
        setNotice(tr("Marked. What just happened is kept for review."));
}

void Backend::setNotice(const QString &msg, int ms) {
    m_exportFailures.clear();
    m_errorFromICloud = false;
    m_errorMessage.clear();
    m_noticeMessage = msg;
    if (!m_noticeMessage.isEmpty())
        m_noticeTimer.start(ms);
    else
        m_noticeTimer.stop();
    emit noticeChanged();
}

void Backend::connectAgents() {
    if (m_connectingAgents)
        return;
    m_connectingAgents = true;
    QtConcurrent::run(&cli::setupAgents).then(this, [this](const cli::AgentSetup &result) {
        m_connectingAgents = false;
        for (const QString &error : result.errors)
            appendDebugLog(QStringLiteral("Connecting AI agents failed: ") + error);
        const QStringList &failed = result.failed, &connected = result.connected;
        if (failed.size() == 1)
            setError(tr("Couldn’t connect Chitra to %1.").arg(failed.at(0)));
        else if (failed.size() > 1)
            setError(tr("Couldn’t connect Chitra to %1 or %2.").arg(failed.at(0), failed.at(1)));
        else if (connected.size() == 1)
            setNotice(tr("Chitra is connected to %1. Start a new agent session to use it.").arg(connected.at(0)));
        else if (connected.size() > 1)
            setNotice(tr("Chitra is connected to %1 and %2. Start a new agent session to use it.")
                          .arg(connected.at(0), connected.at(1)));
        else
            setError(tr("No AI agent found. Install Claude Code or Codex, then try again."));
    });
}

void Backend::setError(const QString &msg) {
    m_noticeTimer.stop();
    m_errorFromICloud = false;
    // A failed export stays readable when something else goes wrong or another export ends.
    QStringList lines = m_exportFailures;
    if (!msg.isEmpty())
        lines << msg;
    m_errorMessage = lines.join(QLatin1Char('\n'));
    emit noticeChanged();
}

// ---- Back/Forward history ------------------------------------------------------------------

AssetLocator Backend::viewportTopLocator(int *inDay) const {
    const int rows = m_rowModel.rowCount();
    if (m_viewportTopRow < 0 || rows == 0)
        return {};
    int row = qMin(m_viewportTopRow, rows - 1);
    PhotoRowModel::GridRow r = m_rowModel.rowAt(row);
    if (r.isHeader && row + 1 < rows)
        r = m_rowModel.rowAt(++row);
    if (r.isHeader || r.count <= 0)
        return {};
    if (inDay)
        *inDay = r.startIndex - m_rowModel.indexInDay(m_rowModel.localDayAt(r.startIndex), 0);
    if (m_rowModel.isLoaded(r.startIndex))
        return m_rowModel.locatorAt(r.startIndex);
    // Not loaded yet: the start of its day is as close as we can say.
    return AssetLocator{QString(), r.localDay, std::numeric_limits<qint64>::max()};
}

NavEntry Backend::captureNav() const {
    NavEntry e;
    e.view = m_activeView;
    e.sourceId = m_activeSourceId;
    e.albumSourceId = m_activeAlbumSourceId;
    e.albumId = m_activeAlbumId;
    e.albumTitle = m_activeAlbumTitle;
    e.search = m_activeSearch;
    e.granularity = m_gridGranularity;
    if (m_activeView == QLatin1String("map")) {
        if (m_mapController) {
            e.hasMapViewport = true;
            e.mapLat = m_mapController->centerLat();
            e.mapLon = m_mapController->centerLon();
            e.mapZoom = m_mapController->zoom();
        }
    } else {
        e.top = viewportTopLocator(&e.topInDay);
        e.topIsHeader = m_viewportTopRow >= 0 && m_viewportTopRow < m_rowModel.rowCount()
                        && m_rowModel.rowAt(m_viewportTopRow).isHeader;
        e.topOffset = m_viewportTopOffset;
        e.focus = m_focused;
        // Focus on a photo still loading: its day, at the day's first photo, until it has a key.
        if (!e.focus.isValid() && m_focusedIndex >= 0 && m_focusedIndex < m_rowModel.totalAssets())
            e.focus = {QString(), m_rowModel.localDayAt(m_focusedIndex), std::numeric_limits<qint64>::max()};
        e.topYear = m_viewportYear;
        e.topMonth = m_viewportMonth;
        // Left again before the restored position landed: keep the one still on its way.
        if (m_navPending.active) {
            if (!m_navPending.scrolled && (m_navPending.placedRow < 0 || m_navPending.placedRow == m_viewportTopRow)) {
                e.top = m_navPending.top;
                e.topInDay = m_navPending.topInDay;
                e.topIsHeader = m_navPending.topIsHeader;
                e.topOffset = m_navPending.topOffset;
                e.topYear = m_navPending.topYear;
                e.topMonth = m_navPending.topMonth;
            }
            if (!m_navPending.focusDone)
                e.focus = m_navPending.focus;
        }
    }
    if (m_viewerOpen) {
        if (!m_mapViewerAssets.isEmpty() && !m_viewerDetached) {
            e.viewerAssets = m_mapViewerAssets;
            e.viewerIndex = m_viewerIndex;
        } else if (const auto a = currentViewerLightAsset()) {
            e.viewerAssets = {*a};
            e.viewerIndex = 0;
            e.viewerInGrid = true;
            e.viewer = m_viewer;
        }
    }
    return e;
}

void Backend::commitNavigation(const NavEntry &leaving, bool jump) {
    endRunningSearch();
    NavEntry arriving = captureNav();
    arriving.jump = jump;
    m_nav.navigate(leaving, std::move(arriving));
    emit navigationChanged();
}

void Backend::recordNavigation() {
    endRunningSearch();
    m_navPending = {};
    const NavEntry here = captureNav();
    m_nav.navigate(here, here);
    emit navigationChanged();
}

void Backend::noteViewportTop(int row, int year, int month, qreal offset) {
    if (row >= 0) {
        m_viewportTopRow = row;
        m_viewportTopOffset = offset;
    }
    if (year > 0) {
        m_viewportYear = year;
        m_viewportMonth = month;
    }
}

void Backend::goBack() {
    stepHistory(-1);
}

void Backend::goForward() {
    stepHistory(1);
}

bool Backend::navEntryReachable(const NavEntry &e) const {
    if (e.view == QLatin1String("deletions"))
        return heldDeletions() > 0; // a decided review has nothing to show
    if (e.view == QLatin1String("people"))
        return peopleCount() > 0;
    if (e.view != QLatin1String("album") || !m_albumsRead)
        return true;
    for (const AlbumInfo &a : m_albums) {
        if (a.sourceId == e.albumSourceId && a.albumId == e.albumId)
            return true;
    }
    return false;
}

void Backend::stepHistory(int delta) {
    if (delta < 0 ? !m_nav.canGoBack() : !m_nav.canGoForward())
        return;
    const NavEntry leaving = captureNav();
    std::optional<NavEntry> target = delta < 0 ? m_nav.back(leaving) : m_nav.forward(leaving);
    // An album deleted since, or a decided review: skip it. Running out leaves the user where they are, and that
    // place replaces the unreachable step the next time they move.
    while (target && !navEntryReachable(*target))
        target = delta < 0 ? m_nav.back(*target) : m_nav.forward(*target);
    if (target)
        restoreNav(*target, leaving);
    // Found in the library chosen then. Not while one of its photos is open: a new answer closes
    // it, and closing it is a step that comes by here.
    if (m_activeView == QLatin1String("search") && !m_viewerOpen && search()->isOutdated() && !search()->isRunning())
        search()->rerun();
    emit navigationChanged();
}

void Backend::restoreNav(const NavEntry &target, const NavEntry &leaving) {
    endRunningSearch();
    m_navPending = {};
    if (target.view == QLatin1String("map")) {
        if (m_activeView != QLatin1String("map"))
            openMapView(false);
        else
            closeViewer();
        if (target.hasMapViewport && m_mapController)
            m_mapController->setCenterAndZoom(target.mapLat, target.mapLon, target.mapZoom);
        if (target.viewerOpen())
            showViewerAssets(target.viewerAssets, target.viewerIndex, false);
        return;
    }

    if (target.granularity != m_gridGranularity)
        applyGridGranularity(target.granularity);
    NavPending p;
    p.active = true;
    p.top = target.top;
    p.topInDay = target.topInDay;
    p.topIsHeader = target.topIsHeader;
    p.topOffset = target.topOffset;
    p.focus = target.focus;
    p.topYear = target.topYear;
    p.topMonth = target.topMonth;
    if (target.viewerOpen() && target.viewerInGrid)
        p.viewer = target.viewer;

    if (!target.sameView(leaving)) {
        applyGridView(target.view, target.sourceId, target.albumSourceId, target.albumId, target.albumTitle, target.search);
        if (target.view == QLatin1String("people") && people()->isOutdated())
            people()->refresh();
        m_navPending = p;
        // The photo shows at once; it joins its grid (←/→) when that grid has loaded.
        if (p.viewer.isValid())
            showViewerAssets({target.viewerAssets.at(target.viewerIndex)}, 0, true);
        else if (target.viewerOpen()) // a list of its own, as `chitra show` opens
            showViewerAssets(target.viewerAssets, target.viewerIndex, false);
        if (m_snapshotComplete) // the grid from before a search is back already
            resolveNavPending(true);
        return;
    }
    if (leaving.viewerInGrid && leaving.viewerOpen() && !target.viewerOpen()) {
        // Out of a photo opened from this grid: the grid already follows the photo you're on.
        closeViewer();
        return;
    }
    closeViewer();
    m_navPending = p;
    resolveNavPending(m_snapshotComplete);
    if (target.viewerOpen() && !target.viewerInGrid)
        showViewerAssets(target.viewerAssets, target.viewerIndex, false);
}

void Backend::resolveNavPending(bool loadDone) {
    NavPending &p = m_navPending;
    if (!p.active)
        return;
    if (m_rowModel.totalAssets() == 0) {
        if (loadDone) {
            if (m_viewerDetached)
                closeViewer();
            p = {};
        }
        return;
    }

    if (!p.scrolled) {
        const bool compressed = gridGranularity() == QLatin1String("years") || gridGranularity() == QLatin1String("months");
        if (compressed) {
            // Years/Months summarise the whole snapshot: wait for all of it.
            if (loadDone) {
                emit navigationPositionRequested(-1, p.topYear, p.topMonth, false);
                p.scrolled = true;
            }
        } else {
            int row = 0;
            qreal offset = 0;
            // Until the photo has loaded, its place in its day stands in for it: that is exact
            // unless the day changed meanwhile, and then this comes by again.
            const bool known = loadDone || p.top.localDay <= 0 || !p.top.isValid() || m_rowModel.isLoadedThrough(p.top);
            if (p.top.localDay > 0) {
                int idx = p.top.isValid() && known ? m_rowModel.findAsset(p.top) : -1;
                if (idx < 0 && (!known || !p.top.isValid()))
                    idx = m_rowModel.indexInDay(p.top.localDay, p.topInDay);
                const bool found = idx >= 0;
                if (!found)
                    idx = m_rowModel.indexNear(p.top);
                row = qMax(0, m_rowModel.rowForAssetIndex(idx));
                // The day's heading, if it was on screen, or to say where this is.
                if (row > 0 && m_rowModel.rowAt(row - 1).isHeader && (p.topIsHeader || !found))
                    --row;
                if (found && m_rowModel.rowAt(row).isHeader == p.topIsHeader)
                    offset = p.topOffset;
            }
            if (row != p.placedRow || offset != p.placedOffset)
                emit navigationPositionRequested(row, 0, 0, false, offset, p.placedRow >= 0);
            p.placedRow = row;
            p.placedOffset = offset;
            p.scrolled = known;
        }
    }

    // A photo's index is final once everything up to its date has loaded; -1 until then.
    const auto locate = [&](const AssetLocator &l, bool *exact) {
        *exact = false;
        if (!loadDone && !m_rowModel.isLoadedThrough(l))
            return -1;
        const int i = l.isValid() ? m_rowModel.findAsset(l) : -1;
        *exact = i >= 0;
        return i >= 0 ? i : qMax(0, m_rowModel.indexNear(l));
    };
    bool exact = false;
    if (!p.focusDone) {
        if (p.focus.localDay <= 0) {
            p.focusDone = true;
        } else if (const int i = locate(p.focus, &exact); i >= 0) {
            setFocusedIndex(i);
            p.focusDone = true;
        }
    }
    if (!p.viewerDone) {
        if (!p.viewer.isValid()) {
            p.viewerDone = true;
        } else if (const int i = locate(p.viewer, &exact); i >= 0) {
            p.viewerDone = true;
            if (exact && m_viewerOpen && m_viewerDetached && m_viewer.key == p.viewer.key) {
                // The detached photo joins its grid.
                m_mapViewerAssets.clear();
                m_viewerDetached = false;
                m_viewerIndex = i;
                m_viewer = m_rowModel.locatorAt(i);
                m_focusedIndex = i;
                m_focused = m_viewer;
                m_focusPicked = true;
                emit viewerChanged();
                emit focusChanged();
            } else if (exact && !m_viewerOpen) {
                openViewerAt(i);
            } else if (!exact) {
                // Deleted since: land on the grid next to where it was.
                if (m_viewerDetached)
                    closeViewer();
                setFocusedIndex(i);
            }
        }
    }
    if (p.scrolled && p.focusDone && p.viewerDone)
        p = {};
}

QVariantMap Backend::backTarget() const {
    const NavEntry *prev = m_nav.previous();
    if (!prev)
        return {};
    QVariantMap t;
    if (prev->viewerOpen()) {
        t.insert(QStringLiteral("kind"), QStringLiteral("photo"));
        t.insert(QStringLiteral("thumbUrl"),
                 lightAssetToViewerMap(prev->viewerAssets.at(prev->viewerIndex)).value(QStringLiteral("thumbUrl")));
    } else if (prev->view == QLatin1String("map")) {
        t.insert(QStringLiteral("kind"), QStringLiteral("places"));
    } else if (prev->view == QLatin1String("album")) {
        t.insert(QStringLiteral("kind"), QStringLiteral("album"));
        t.insert(QStringLiteral("title"), prev->albumTitle);
    } else if (prev->view == QLatin1String("all") || prev->view == QLatin1String("favorites")) {
        t.insert(QStringLiteral("kind"), prev->view);
    } else {
        // A filtered library view (a media type, Recently Added, Edited): QML names it.
        t.insert(QStringLiteral("kind"), QStringLiteral("view"));
        t.insert(QStringLiteral("view"), prev->view);
    }
    return t;
}

QVariantList Backend::mediaKindCounts() const {
    QVariantList out;
    out.reserve(kMediaKindCount);
    for (int i = 0; i < kMediaKindCount; ++i)
        out.append(i < m_mediaKindCounts.size() ? m_mediaKindCounts.at(i) : 0);
    return out;
}

} // namespace chitra
