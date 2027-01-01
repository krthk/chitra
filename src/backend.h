// Application backend exposed to QML: coordinates CatalogDb, CacheManager, the iCloud source, and export.

#pragma once

#include <QAccessible>
#include <QColor>
#include <QDBusUnixFileDescriptor>
#include <QDate>
#include <QFileSystemWatcher>
#include <QElapsedTimer>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QTimer>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

#include "albumsmodel.h"
#include "backendoptions.h"
#include "cachelimit.h"
#include "cachemanager.h"
#include "catalogloader.h"
#include "catalogdb.h"
#include "config.h"
#include "dragout.h"
#include "imageexporter.h"
#include "navhistory.h"
#include "photorowmodel.h"
#include "searchquery.h"
#include "thumbwatchers.h"
#include "types.h"

namespace chitra {

class AlbumPicker;
class AlbumRemoval;
class BurstController;
class AlbumProposal;
class AutoIndex;
class ExportController;
class FaceImageProvider;
class FilePicker;
class ICloudSource;
class IdleInhibitor;
class IndexJob;
class InfoPanel;
class MapController;
class MapTileProvider;
class PeopleController;
class PortalRequest;
class PreviewPreparation;
class ReaderJob;
class SearchController;
class TownNames;
class SettingsStore;
class SingleInstance;
class ThumbImageProvider;
class UploadController;
struct SyncCapabilities;
struct ThumbnailDiskUsage;

class Backend : public QObject, private QAccessible::ActivationObserver {
    Q_OBJECT
    Q_PROPERTY(QObject *rowModel READ rowModelObject CONSTANT)
    Q_PROPERTY(QObject *mapController READ mapControllerObject CONSTANT)
    Q_PROPERTY(QObject *info READ infoObject CONSTANT)
    // The search field's state (SearchController). Reading it creates it, so start-up doesn't.
    Q_PROPERTY(QObject *search READ searchObject CONSTANT)
    // Who is named in iCloud Photos (PeopleController). Created when People is first opened.
    Q_PROPERTY(QObject *people READ peopleObject CONSTANT)
    Q_PROPERTY(int peopleCount READ peopleCount NOTIFY catalogUpdated) // pets aside
    // Setting up search and looking at more photos (IndexJob). Reading it creates it; indexRunning doesn't.
    Q_PROPERTY(QObject *indexJob READ indexJobObject CONSTANT)
    Q_PROPERTY(bool indexRunning READ isIndexRunning NOTIFY indexRunningChanged)
    // Runs it by itself (AutoIndex).
    Q_PROPERTY(QObject *autoIndex READ autoIndexObject CONSTANT)
    // The model that checks photos (ReaderJob), for Preferences. Reading it creates it.
    Q_PROPERTY(QObject *readerJob READ readerJobObject CONSTANT)
    Q_PROPERTY(bool peopleOpening READ isPeopleOpening NOTIFY peopleOpeningChanged)
    // Adding photos to iCloud (F3.7): drop, Import, paste, Undo, and the upload queue's state.
    Q_PROPERTY(QObject *uploads READ uploadsObject CONSTANT)
    Q_PROPERTY(QObject *albumProposal READ albumProposalObject CONSTANT)
    Q_PROPERTY(QObject *albumPicker READ albumPickerObject CONSTANT)
    Q_PROPERTY(QObject *albumRemoval READ albumRemovalObject CONSTANT)
    Q_PROPERTY(QObject *exporter READ exporterObject CONSTANT)
    Q_PROPERTY(QObject *burst READ burstObject CONSTANT)
    // Demo mode (#178): a sample library in its own process, read-only and never signed in.
    Q_PROPERTY(bool demoMode READ demoMode CONSTANT)
    // A recording runs (diagnostics.record, recorder.h): ! marks the moment. Set before the QML loads.
    Q_PROPERTY(bool recording READ recording CONSTANT)
    // A screen reader (or other assistive tool) is listening. Grid tiles describe themselves
    // only then, so scrolling formats no names nobody reads.
    Q_PROPERTY(bool accessibilityActive READ accessibilityActive NOTIFY accessibilityChanged)
    Q_PROPERTY(bool sampleLibraryAvailable READ sampleLibraryAvailable CONSTANT)
    // Started by Sign in to iCloud in demo mode: open the sign-in dialog once auth allows it.
    Q_PROPERTY(bool signInOnStart READ signInOnStart CONSTANT)
    Q_PROPERTY(QString activeView READ activeView NOTIFY viewChanged)
    Q_PROPERTY(QString activeSourceId READ activeSourceId NOTIFY viewChanged)
    Q_PROPERTY(QString activeAlbumId READ activeAlbumId NOTIFY viewChanged)
    Q_PROPERTY(QString activeAlbumSourceId READ activeAlbumSourceId NOTIFY viewChanged)
    Q_PROPERTY(QString activeAlbumTitle READ activeAlbumTitle NOTIFY viewChanged)
    Q_PROPERTY(QVariantList sources READ sources NOTIFY sourcesChanged)
    Q_PROPERTY(QObject *userAlbums READ userAlbumsObject CONSTANT)
    Q_PROPERTY(QObject *sharedAlbums READ sharedAlbumsObject CONSTANT)
    Q_PROPERTY(QString albumSortOrder READ albumSortOrder WRITE setAlbumSortOrder NOTIFY albumSortOrderChanged)
    // Which iCloud writes the UI may offer right now (F0.6): bind write actions to these. All false until the sidecar says
    // otherwise, and whenever it is signed out, offline or stopped.
    Q_PROPERTY(bool canFavorite READ canFavorite NOTIFY capabilitiesChanged)
    Q_PROPERTY(QVariantMap favoriteTarget READ favoriteTarget NOTIFY favoriteChanged)
    Q_PROPERTY(bool canHide READ canHide NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool canDelete READ canDelete NOTIFY capabilitiesChanged)
    Q_PROPERTY(QVariantMap deleteTarget READ deleteTarget NOTIFY deleteChanged)
    Q_PROPERTY(QVariantMap albumTarget READ albumTarget NOTIFY deleteChanged) // changes when deleteTarget may
    Q_PROPERTY(QVariantMap removalTarget READ removalTarget NOTIFY deleteChanged)
    Q_PROPERTY(bool canUpload READ canUpload NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool canAlbums READ canAlbums NOTIFY capabilitiesChanged)
    Q_PROPERTY(bool deletingAlbum READ deletingAlbum NOTIFY deletingAlbumChanged)
    Q_PROPERTY(bool renamingAlbum READ renamingAlbum NOTIFY renamingAlbumChanged)
    Q_PROPERTY(bool canSharedAlbums READ canSharedAlbums NOTIFY capabilitiesChanged)
    // Files dropped on a Shared Album can be uploaded and posted to it (v30).
    Q_PROPERTY(bool canPostFiles READ canPostFiles NOTIFY capabilitiesChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY catalogUpdated)
    // The library switcher (#22): "both", "personal" or "shared". Every view but Shared Albums and every count follows it.
    // Always "both" without an iCloud Shared Library photo in the catalog.
    Q_PROPERTY(QString library READ library WRITE setLibrary NOTIFY libraryChanged)
    Q_PROPERTY(bool hasSharedLibrary READ hasSharedLibrary NOTIFY libraryChanged)
    Q_PROPERTY(int allCount READ allCount NOTIFY catalogUpdated)
    // Photos in both libraries, whichever one is shown: what the cache holds thumbnails for.
    Q_PROPERTY(int wholeLibraryCount READ wholeLibraryCount NOTIFY catalogUpdated)
    Q_PROPERTY(int favoritesCount READ favoritesCount NOTIFY catalogUpdated)
    Q_PROPERTY(int geoCount READ geoCount NOTIFY catalogUpdated)
    // Library-wide count per media type, in MediaKind bit order (catalogsnapshot.h).
    Q_PROPERTY(QVariantList mediaKindCounts READ mediaKindCounts NOTIFY catalogUpdated)
    Q_PROPERTY(int recentCount READ recentCount NOTIFY catalogUpdated)
    Q_PROPERTY(int editedCount READ editedCount NOTIFY catalogUpdated)
    Q_PROPERTY(int deletedCount READ deletedCount NOTIFY catalogUpdated)
    // Photos added to iCloud since the newest ones were last looked at in All Photos.
    Q_PROPERTY(int newPhotoCount READ newPhotoCount NOTIFY newPhotosChanged)
    // Some of them have not been on screen yet (see markNewestSeen).
    Q_PROPERTY(bool hasUnseenNewPhotos READ hasUnseenNewPhotos NOTIFY newPhotosChanged)
    Q_PROPERTY(bool viewerOpen READ viewerOpen NOTIFY viewerChanged)
    // A view switch shows the old view's photos until the new view's first part arrives
    // (a moment); go to date waits for it, so a jump always runs on the photos on screen.
    Q_PROPERTY(bool viewLoading READ viewLoading NOTIFY viewLoadingChanged)
    Q_PROPERTY(bool dragOutPreparing READ dragOutPreparing NOTIFY dragOutChanged)
    Q_PROPERTY(int dragOutCount READ dragOutCount NOTIFY dragOutChanged)
    // The files can't go out, but the drag goes on for a drop on an album: nothing to wait for.
    Q_PROPERTY(bool dragOutFailed READ dragOutFailed NOTIFY dragOutChanged)
    Q_PROPERTY(int viewerIndex READ viewerIndex NOTIFY viewerChanged)
    Q_PROPERTY(int viewerTotalCount READ viewerTotalCount NOTIFY viewerChanged)
    Q_PROPERTY(QVariantMap viewerAsset READ viewerAsset NOTIFY viewerChanged)
    // Slideshow (F1.18): runs the viewer through its photos fullscreen while idle is held off.
    Q_PROPERTY(bool slideshowRunning READ slideshowRunning NOTIFY slideshowChanged)
    Q_PROPERTY(int slideshowIntervalMs READ slideshowIntervalMs NOTIFY settingsChanged)
    Q_PROPERTY(QString viewerMediaUrl READ viewerMediaUrl NOTIFY viewerMediaChanged)
    Q_PROPERTY(bool viewerMediaLoading READ viewerMediaLoading NOTIFY viewerMediaChanged)
    Q_PROPERTY(QString viewerMediaError READ viewerMediaError NOTIFY viewerMediaChanged)
    Q_PROPERTY(QString viewerImageError READ viewerImageError NOTIFY viewerImageErrorChanged)
    Q_PROPERTY(bool viewerLivePlaying READ viewerLivePlaying NOTIFY viewerMediaChanged)
    Q_PROPERTY(double viewerMediaReceivedMb READ viewerMediaReceivedMb NOTIFY viewerMediaChanged)
    Q_PROPERTY(double viewerMediaTotalMb READ viewerMediaTotalMb NOTIFY viewerMediaChanged)
    Q_PROPERTY(int viewerContentWidth READ viewerContentWidth NOTIFY viewerContentChanged)
    Q_PROPERTY(int viewerContentHeight READ viewerContentHeight NOTIFY viewerContentChanged)
    Q_PROPERTY(int viewerDisplayWidth READ viewerDisplayWidth NOTIFY viewerContentChanged)
    Q_PROPERTY(int viewerDisplayHeight READ viewerDisplayHeight NOTIFY viewerContentChanged)
    Q_PROPERTY(bool viewerOriginalLoading READ viewerOriginalLoading NOTIFY viewerOriginalChanged)
    Q_PROPERTY(bool viewerOriginalReady READ viewerOriginalReady NOTIFY viewerOriginalChanged)
    Q_PROPERTY(bool viewerOriginalFailed READ viewerOriginalFailed NOTIFY viewerOriginalChanged)
    // The original of the animated GIF in the viewer, once it is here (#930).
    Q_PROPERTY(QString viewerGifPath READ viewerGifPath NOTIFY viewerOriginalChanged)
    Q_PROPERTY(int focusedIndex READ focusedIndex NOTIFY focusChanged)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY selectionChanged)
    Q_PROPERTY(int selectionRevision READ selectionRevision NOTIFY selectionChanged)
    Q_PROPERTY(QString authState READ authState NOTIFY authChanged)
    // The sidecar ended by itself (a crash, `chitra stop`): Retry starts it again, nobody signs in.
    Q_PROPERTY(bool syncStopped READ syncStopped NOTIFY authChanged)
    Q_PROPERTY(QString authHint READ authHint NOTIFY authChanged)
    Q_PROPERTY(QString appleId READ appleId NOTIFY authChanged)
    // How far authState "clearing_library" is, in percent.
    Q_PROPERTY(int libraryRemovalPercent READ libraryRemovalPercent NOTIFY libraryRemovalChanged)
    Q_PROPERTY(QString syncPhase READ syncPhase NOTIFY syncChanged)
    // How the last sync of this session ended: "" before the first, "ok" or "failed", and when it was "ok".
    Q_PROPERTY(QString syncOutcome READ syncOutcome NOTIFY syncOutcomeChanged)
    Q_PROPERTY(QDateTime syncedAt READ syncedAt NOTIFY syncOutcomeChanged)
    Q_PROPERTY(int syncSynced READ syncSynced NOTIFY syncChanged)
    Q_PROPERTY(int syncTotal READ syncTotal NOTIFY syncChanged)
    Q_PROPERTY(bool syncBusy READ syncBusy NOTIFY syncChanged)
    Q_PROPERTY(bool syncPaused READ syncPaused NOTIFY syncChanged)
    // What the sidecar still does once the library is up to date (#483): "edits", "media_types", "details", "people", "faces"
    // or "". Not part of syncBusy: a sync can start meanwhile. backgroundTotal is 0 without a count.
    Q_PROPERTY(QString backgroundPhase READ backgroundPhase NOTIFY backgroundChanged)
    Q_PROPERTY(int backgroundDone READ backgroundDone NOTIFY backgroundChanged)
    Q_PROPERTY(int backgroundTotal READ backgroundTotal NOTIFY backgroundChanged)
    // Deletions the mass-delete guard holds for the user to decide on; 0 once ignored (F2.14).
    Q_PROPERTY(int heldDeletions READ heldDeletions NOTIFY heldDeletionsChanged)
    // Shared Library photos that a later sync adds to albums (#686), and the album's title when
    // they all wait for the same one ("" for several, or one not listed yet).
    Q_PROPERTY(int waitingAlbumAdds READ waitingAlbumAdds NOTIFY albumWaitingChanged)
    Q_PROPERTY(QString waitingAlbumTitle READ waitingAlbumTitle NOTIFY albumWaitingChanged)
    Q_PROPERTY(QString appVersion READ appVersion CONSTANT)
    Q_PROPERTY(bool supportsRetainWhileLoading READ supportsRetainWhileLoading CONSTANT)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY noticeChanged)
    Q_PROPERTY(QString noticeMessage READ noticeMessage NOTIFY noticeChanged)
    Q_PROPERTY(QStringList debugLogs READ debugLogs NOTIFY debugLogChanged)
    // Cache limit for every cached photo file: 0 = Auto (sized from the disk) or a fixed
    // number of GB; the limit in force after the low-disk guard, and whether it lowered it.
    Q_PROPERTY(int cacheLimitGb READ cacheLimitGb WRITE setCacheLimitGb NOTIFY cacheChanged)
    // Every user setting (F0.4) for Preferences: id, type ("bool" or "number"), value, defaultValue, min, live (applies at
    // once, else at the next start) and lockedBy (the environment variable overriding it, or empty).
    Q_PROPERTY(QVariantList settings READ settings NOTIFY settingsChanged)
    Q_PROPERTY(bool videosStartMuted READ videosStartMuted NOTIFY settingsChanged)
    Q_PROPERTY(double cacheLimitInForceGb READ cacheLimitInForceGb NOTIFY cacheChanged)
    Q_PROPERTY(bool cacheLowDisk READ cacheLowDisk NOTIFY cacheChanged)
    Q_PROPERTY(double cacheThumbMb READ cacheThumbMb NOTIFY cacheChanged)
    Q_PROPERTY(double cacheOriginalsMb READ cacheOriginalsMb NOTIFY cacheChanged)
    // Thumbnail disk use (F0.8c): files on disk, what the whole library would take, and the capture date from which the
    // cache limit removed none (invalid when it removed nothing).
    Q_PROPERTY(int thumbnailFiles READ thumbnailFiles NOTIFY cacheChanged)
    Q_PROPERTY(double thumbnailProjectedMb READ thumbnailProjectedMb NOTIFY cacheChanged)
    Q_PROPERTY(QDate thumbnailsKeptSince READ thumbnailsKeptSince NOTIFY cacheChanged)
    Q_PROPERTY(QString activeMonthLabel READ activeMonthLabel NOTIFY activeMonthChanged)
    Q_PROPERTY(QString gridGranularity READ gridGranularity WRITE setGridGranularity NOTIFY gridGranularityChanged)
    Q_PROPERTY(double daysTileZoom READ daysTileZoom WRITE setDaysTileZoom NOTIFY tileZoomChanged)
    Q_PROPERTY(double allTileZoom READ allTileZoom WRITE setAllTileZoom NOTIFY tileZoomChanged)
    Q_PROPERTY(int sidebarWidth READ sidebarWidth WRITE setSidebarWidth NOTIFY sidebarWidthChanged)
    Q_PROPERTY(QString timelineStyle READ timelineStyle WRITE setTimelineStyle NOTIFY timelineStyleChanged)
    Q_PROPERTY(bool heatmapPinned READ heatmapPinned WRITE setHeatmapPinned NOTIFY heatmapPinnedChanged)
    Q_PROPERTY(bool mediaTypesOpen READ mediaTypesOpen WRITE setMediaTypesOpen NOTIFY sidebarSectionsChanged)
    Q_PROPERTY(bool utilitiesOpen READ utilitiesOpen WRITE setUtilitiesOpen NOTIFY sidebarSectionsChanged)
    Q_PROPERTY(QVariantList yearSummaries READ yearSummaries NOTIFY summariesChanged)
    Q_PROPERTY(QVariantList monthSummaries READ monthSummaries NOTIFY summariesChanged)
    // History (Alt+←/→, mouse side buttons). backTarget: where Back goes ({kind: photo|places|favorites|album|all, title,
    // thumbUrl}). backOffered: the user came by a link out of a photo's context, so the UI shows the way back.
    Q_PROPERTY(bool canGoBack READ canGoBack NOTIFY navigationChanged)
    Q_PROPERTY(bool canGoForward READ canGoForward NOTIFY navigationChanged)
    Q_PROPERTY(QVariantMap backTarget READ backTarget NOTIFY navigationChanged)
    Q_PROPERTY(bool backOffered READ backOffered NOTIFY navigationChanged)
    // Leaving the search on screen goes to People, not to photos.
    Q_PROPERTY(bool searchFromPeople READ isSearchFromPeople NOTIFY navigationChanged)

public:
    using Options = BackendOptions;

    // The real data, cache and session folders, config.toml, the installed sidecar and
    // sample library.
    static Options defaultOptions() { return defaultBackendOptions(); }

    explicit Backend(QObject *parent = nullptr);
    explicit Backend(const Options &opts, FilePicker *filePicker = nullptr, QObject *parent = nullptr);
    ~Backend() override;

    // Ownership transfers to QQmlEngine::addImageProvider.
    ThumbImageProvider *createImageProvider();
    // Before the engine that owns it goes: the provider's threads are done once this returns.
    void detachImageProvider();
    MapTileProvider *createMapTileProvider();
    void detachMapTileProvider(); // likewise
    FaceImageProvider *createFaceImageProvider() const;
    qint64 decodedImageCacheBytes() const;

    PhotoRowModel *rowModel() { return &m_rowModel; }
    QObject *rowModelObject() { return &m_rowModel; }
    MapController *mapController() { return m_mapController.get(); }
    QObject *mapControllerObject();
    InfoPanel *info() { return m_info.get(); }
    QObject *infoObject();
    SearchController *search();
    TownNames *townNames() { return m_townNames.get(); } // tests
    // The search controller once something made it; null before, and this doesn't make it.
    SearchController *existingSearch() const { return m_search.get(); }
    QObject *searchObject();
    PeopleController *people();
    IndexJob *indexJob();
    AutoIndex *autoIndex() { return m_autoIndex.get(); }
    QObject *autoIndexObject() const;
    ReaderJob *readerJob();
    bool hasReaderJob() const { return bool(m_readerJob); } // tests
    QObject *readerJobObject();
    void startSignOut(bool removeLibrary);
    // Runs `then` once no index run is left that could write to the library's files.
    void whenIndexStopped(std::function<void()> then);
    QObject *indexJobObject();
    bool isIndexRunning() const;
    QObject *peopleObject();
    int peopleCount() const;
    bool isPeopleOpening() const;
    UploadController *uploads() { return m_uploads.get(); }
    QObject *uploadsObject();
    AlbumProposal *albumProposal() { return m_albumProposal.get(); }
    QObject *albumProposalObject();
    AlbumPicker *albumPicker() { return m_albumPicker.get(); }
    QObject *albumPickerObject();
    AlbumRemoval *albumRemoval() { return m_albumRemoval.get(); }
    QObject *albumRemovalObject();
    ExportController *exporter() { return m_exporter.get(); }
    QObject *exporterObject();
    BurstController *burst() { return m_burst.get(); }
    QObject *burstObject();
    CatalogDb *database() { return &m_db; }
    CacheManager *cacheManager() { return &m_cache; }
    ICloudSource *icloudSource() { return m_icloudSource.get(); }

    QString activeView() const { return m_activeView; }
    QString activeSourceId() const { return m_activeSourceId; }
    QString activeAlbumId() const { return m_activeAlbumId; }
    QString activeAlbumSourceId() const { return m_activeAlbumSourceId; }
    QString activeAlbumTitle() const { return m_activeAlbumTitle; }
    QVariantList sources() const { return m_sourcesList; }
    QObject *userAlbumsObject() { return &m_userAlbums; }
    QObject *sharedAlbumsObject() { return &m_sharedAlbums; }
    // The same rows as a list, for C++ readers.
    QVariantList userAlbums() const { return m_userAlbums.rows(); }
    QVariantList sharedAlbums() const { return m_sharedAlbums.rows(); }
    QString albumSortOrder() const { return m_albumSortOrder; }
    Q_INVOKABLE void setAlbumSortOrder(const QString &order);
    bool canFavorite() const;
    // What Favorite, Delete and Add to Album act on: the viewer's photo, else the selection, else the focused
    // photo, as that photo's map (of several, the first) with
    //   available: iCloud takes the change here at all; enabled: it can be made now;
    //   count: the photos it would change; tooMany: more are selected than one change takes (limit).
    // isFavorite: every one of them is.
    QVariantMap favoriteTarget() const;
    Q_INVOKABLE void toggleFavorite();
    bool canHide() const;
    bool canDelete() const;
    QVariantMap deleteTarget() const;
    // The asset ids Delete would move to Recently Deleted, for the window to ask about; empty when it can't.
    Q_INVOKABLE QStringList deletableIds() const;
    // Where deletableIds() has burst stacks (#29): reads their frames, and burst.deletionListed then has all the ids to
    // ask about. False if it has none.
    Q_INVOKABLE bool listBurstsToDelete();
    Q_INVOKABLE void deleteAssets(const QStringList &assetIds);
    // Deletes these frames of the burst with this top photo, as far as they are still folded under it: never a favorite
    // or one the user picked.
    Q_INVOKABLE void keepOnlyTopPhoto(const QString &topId, const QStringList &frameIds);
    bool canUpload() const;
    bool canAlbums() const;
    bool canSharedAlbums() const; // posting to the Shared Albums that take the user's posts
    bool canPostFiles() const;
    QVariantMap albumTarget() const;
    // What Remove from Album acts on: available only while an album is open. With the album's albumId and
    // albumTitle, and shared: it is a Shared Album, where the user may not remove every post counted here.
    QVariantMap removalTarget() const;
    bool deletingAlbum() const { return m_albumDeletion != 0; }
    // Deletes an album of the user's in iCloud, one at a time, once the window has asked. Its photos stay.
    Q_INVOKABLE void deleteAlbum(const QString &albumId);
    bool renamingAlbum() const { return m_albumRenaming != 0; }
    // Renames an album of the user's in iCloud, one at a time. seenTitle is the name the user saw when they
    // asked: if iCloud has another by now, that one stays. The new name shows at once, until iCloud says no.
    Q_INVOKABLE void renameAlbum(const QString &albumId, const QString &seenTitle, const QString &newTitle);
    int totalCount() const { return m_rowModel.totalAssets(); }
    QString library() const;
    void setLibrary(const QString &key);
    bool hasSharedLibrary() const { return m_counts.hasSharedLibrary; }
    // Shift+L: both, personal, shared, both. announce names the new one in a notice, for
    // when nothing on screen does.
    Q_INVOKABLE void cycleLibrary(bool announce);
    int allCount() const { return m_counts.all; }
    int wholeLibraryCount() const { return m_counts.wholeLibrary; }
    int favoritesCount() const { return m_counts.favorites; }
    int geoCount() const { return m_counts.geo; }
    QVariantList mediaKindCounts() const;
    int recentCount() const { return m_counts.recent; }
    int editedCount() const { return m_counts.edited; }
    int deletedCount() const { return m_counts.deleted; }
    // Recently Deleted: whole days until iCloud removes the photo for good, or -1 when
    // iCloud gave no date or one outside 1..kMaxDeletedDaysLeft. Depends on catalogUpdated.
    static constexpr int kMaxDeletedDaysLeft = 40;
    Q_INVOKABLE int deletedDaysLeft(const QString &compositeKey) const;
    int newPhotoCount() const { return m_newPhotoCount; }
    bool hasUnseenNewPhotos() const { return m_newPhotoCount > 0 && m_newestAddedMs > m_seenAddedMs; }
    bool viewerOpen() const { return m_viewerOpen; }
    bool viewLoading() const { return m_awaitingFirstPart; }
    // Tests: the grid's photos are being read again, or will be soon, after a change to the catalog.
    bool isReadingCatalog() const {
        return m_loadInFlight || m_pendingReload != ReloadKind::None || m_reloadCoalesceTimer.isActive();
    }
    bool slideshowRunning() const { return m_slideshowRunning; }
    int slideshowIntervalMs() const;
    // The portal holds idle off for the running slideshow.
    bool idleInhibited() const;
    int viewerIndex() const { return m_viewerIndex; }
    int viewerTotalCount() const { return m_mapViewerAssets.isEmpty() ? m_rowModel.totalAssets() : int(m_mapViewerAssets.size()); }
    QVariantMap viewerAsset() const;
    QString viewerMediaUrl() const { return m_viewerMediaUrl; }
    bool viewerMediaLoading() const { return m_viewerMediaLoading; }
    QString viewerMediaError() const { return m_viewerMediaError; }
    QString viewerImageError() const { return m_viewerImageError; }
    bool viewerLivePlaying() const { return m_viewerLivePlaying; }
    double viewerMediaReceivedMb() const { return static_cast<double>(m_viewerMediaReceivedBytes) / (1024.0 * 1024.0); }
    double viewerMediaTotalMb() const { return static_cast<double>(m_viewerMediaTotalBytes) / (1024.0 * 1024.0); }
    int viewerContentWidth() const { return m_viewerContentW; }
    int viewerContentHeight() const { return m_viewerContentH; }
    int viewerDisplayWidth() const { return m_viewerDisplayW; }
    int viewerDisplayHeight() const { return m_viewerDisplayH; }
    bool viewerOriginalLoading() const { return m_viewerOriginalLoading; }
    bool viewerOriginalReady() const { return m_viewerOriginalReady; }
    bool viewerOriginalFailed() const { return m_viewerOriginalFailed; }
    QString viewerGifPath() const { return m_viewerGifPath; }
    int focusedIndex() const { return m_focusedIndex; }
    // After Select All, the photos loaded so far (more join as a startup load streams in),
    // less the ones taken out; export and drag take exactly these.
    int selectedCount() const {
        return m_selectAll ? qMax(0, m_rowModel.loadedCount() - int(m_selectedKeys.size())) : int(m_selectedKeys.size());
    }
    int selectionRevision() const { return m_selectionRevision; }
    QString authState() const { return m_authState; }
    bool demoMode() const { return m_opts.demo; }
    bool recording() const;
    // Whether diagnostics.record asks for a recording (main.cpp starts it).
    bool recordSetting() const { return m_config.value(QStringLiteral("diagnostics.record")).toBool(); }
    bool accessibilityActive() const { return m_accessibilityActive; }
    bool sampleLibraryAvailable() const { return !m_opts.sampleLibrary.isEmpty(); }
    bool signInOnStart() const { return m_opts.openSignIn; }
    QString authHint() const { return m_authHint; }
    bool syncStopped() const;
    QString appleId() const { return m_appleId; }
    int libraryRemovalPercent() const { return m_libraryRemovalPercent; }
    QString syncPhase() const { return m_syncPhase; }
    QString syncOutcome() const { return m_syncOutcome; }
    QDateTime syncedAt() const { return m_syncedAt; }
    int syncSynced() const { return m_syncSynced; }
    int syncTotal() const { return m_syncTotal; }
    bool syncBusy() const {
        return m_syncPhase == QLatin1String("crawl")
            || m_syncPhase == QLatin1String("changes")
            || m_syncPhase == QLatin1String("albums")
            || m_syncPhase == QLatin1String("scanning");
    }
    bool syncPaused() const { return m_syncPaused; }
    QString backgroundPhase() const { return m_backgroundPhase; }
    int backgroundDone() const { return m_backgroundDone; }
    int backgroundTotal() const { return m_backgroundTotal; }
    int heldDeletions() const { return m_heldDeletionsIgnored ? 0 : m_heldDeletions; }
    int waitingAlbumAdds() const { return m_waitingAlbumAdds; }
    QString waitingAlbumTitle() const;
    QString appVersion() const;
    bool supportsRetainWhileLoading() const {
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        return true;
#else
        return false;
#endif
    }
    QString errorMessage() const { return m_errorMessage; }
    QString noticeMessage() const { return m_noticeMessage; }
    QStringList debugLogs() const { return m_debugLogs; }
    // The application menu's `chitra mcp --setup`: off the GUI thread, the outcome in a notice.
    Q_INVOKABLE void connectAgents();
    int cacheLimitGb() const;
    void setCacheLimitGb(int gb);
    QVariantList settings() const;
    // Saves a setting changed in Preferences to config.toml. A null value, or the default,
    // removes it from the file. Ignored for a setting an environment variable overrides.
    Q_INVOKABLE void setSetting(const QString &id, const QVariant &value);
    // Opens config.toml in the user's editor, creating it from config::defaultsText() first
    // when there is none (Q34). Never replaces a file; the file work runs off the GUI thread.
    Q_INVOKABLE void openConfigFile();
    double cacheLimitInForceGb() const;
    bool videosStartMuted() const { return m_config.value(QStringLiteral("viewer.videos_start_muted")).toBool(); }
    bool cacheLowDisk() const { return m_cacheLimit.lowDisk; }
    double cacheThumbMb() const;
    double cacheOriginalsMb() const;
    int thumbnailFiles() const { return m_thumbFiles + m_previewFiles; }
    bool previewPreparationEnabled() const;
    double thumbnailProjectedMb() const;
    QDate thumbnailsKeptSince() const;
    QString activeMonthLabel() const { return m_activeMonthLabel; }
    // A search by description has no dates to go by: its photos are laid out as in All Photos,
    // and the user's choice waits for the next view.
    QString gridGranularity() const { return m_rowModel.ranked() ? QStringLiteral("all") : m_gridGranularity; }
    void setGridGranularity(const QString &granularity);
    double daysTileZoom() const { return m_daysTileZoom; }
    void setDaysTileZoom(double zoom);
    double allTileZoom() const { return m_allTileZoom; }
    void setAllTileZoom(double zoom);
    Q_INVOKABLE void resetTileZoom(const QString &mode);
    int sidebarWidth() const { return m_sidebarWidth; }
    void setSidebarWidth(int width);
    Q_INVOKABLE void resetSidebarWidth();
    Q_INVOKABLE QVariantMap computeGridLayout(bool dense, double usableWidth, double screenWidth, double dpr, double zoom,
                                              int heldColumns = 0) const;
    Q_INVOKABLE int steppedGridColumns(int currentColumns, int dir, int minColumns, int maxColumns,
                                       int autoColumns) const;
    Q_INVOKABLE double zoomForGridColumns(bool dense, int columns, double usableWidth, double screenWidth, double dpr) const;
    Q_INVOKABLE QVariantMap computeMonthCardLayout(double usableWidth, double screenWidth, double dpr) const;
    Q_INVOKABLE QVariantMap computeYearCardLayout(double usableWidth) const;
    QString timelineStyle() const { return m_timelineStyle; }
    void setTimelineStyle(const QString &style);
    bool heatmapPinned() const { return m_heatmapPinned; }
    void setHeatmapPinned(bool pinned);
    // Which of the sidebar's folding sections are open (Q46).
    bool mediaTypesOpen() const { return m_mediaTypesOpen; }
    void setMediaTypesOpen(bool open);
    bool utilitiesOpen() const { return m_utilitiesOpen; }
    void setUtilitiesOpen(bool open);
    QVariantList yearSummaries() const { return m_yearSummaries; }
    QVariantList monthSummaries() const { return m_monthSummaries; }
    bool canGoBack() const { return m_nav.canGoBack(); }
    bool canGoForward() const { return m_nav.canGoForward(); }
    QVariantMap backTarget() const;
    bool backOffered() const { return m_nav.canGoBack() && m_nav.current() && m_nav.current()->jump; }
    bool isSearchFromPeople() const;
    const NavHistory &navHistory() const { return m_nav; }

    // Navigation & views
    Q_INVOKABLE void setView(const QString &view);
    // The sidebar's library rows: All Photos (empty id) or one source, as one history step.
    Q_INVOKABLE void showSource(const QString &sourceId);
    Q_INVOKABLE void goBack();
    Q_INVOKABLE void goForward();
    // Records the current place as a history step before a jump the UI performs itself
    // (timeline rail, opening a year or month, a Places search result).
    Q_INVOKABLE void recordNavigation();
    // The grid reports what's at its top as it scrolls (row, or -1 in Years/Months, and the
    // date there), so the place can be saved when the user leaves it.
    Q_INVOKABLE void noteViewportTop(int row, int year, int month, qreal offset = 0);
    Q_INVOKABLE void openAlbum(const QString &sourceId, const QString &albumId);
    // Escape: stops a search, and goes back to where the user was before it. From People, to
    // where the user was before People.
    Q_INVOKABLE void leaveSearch();
    Q_INVOKABLE void endSearch(); // the field was emptied; stays in any other view
    Q_INVOKABLE void revertSearch() { cancelSearch(); } // the field says again what the photos are of
    // The photos someone in People is in: a search for that person.
    Q_INVOKABLE void openPerson(const QString &personId, const QString &name);
    // From the Info panel: the photos with all of these people ({id, name}), those of a town on some days, and a
    // link that a photo's text has.
    Q_INVOKABLE void openTogether(const QVariantList &people);
    Q_INVOKABLE void openTown(const QString &town, int firstDay, int lastDay);
    // From the menu of a photo or video ("source|id"): a search for those most like it (#932). canFindSimilar() says
    // whether to offer it, from what is known without looking: not whether this one has been indexed.
    Q_INVOKABLE bool canFindSimilar(const QString &compositeKey) const;
    Q_INVOKABLE void findSimilar(const QString &compositeKey);
    Q_INVOKABLE void openTextLink(const QString &url);
    Q_INVOKABLE void toggleAlbumFolder(const QString &albumId);
    Q_INVOKABLE void openMap();
    // Places centred on one spot (the info panel's map thumbnail), from the grid or viewer.
    Q_INVOKABLE void showOnMap(double latitude, double longitude);
    Q_INVOKABLE void copyInfoCoordinates();
    Q_INVOKABLE void copyInfoText(const QString &text);
    Q_INVOKABLE void openViewer(int flatIndex);
    Q_INVOKABLE void openViewerForKeys(const QStringList &compositeKeys, int startIndex = 0);
    // Answers what other processes ask the running app for: `chitra show`, `chitra export` (#18)
    // and `chitra propose` (#436).
    void serve(SingleInstance *instance);
    // Shows the photo a "chitra:show/" URI names, or adds the files of a "chitra:import/" one to iCloud; others are ignored.
    void openUris(const QStringList &uris);
    // The photos the map's markers show now, or those of its drawer.
    Q_INVOKABLE void requestMapThumbnails(const QStringList &compositeKeys, bool drawer = false);
    Q_INVOKABLE void closeViewer();
    // picked: by the user, not by a slideshow (m_focusPicked).
    Q_INVOKABLE void stepViewer(int delta, bool picked = true);
    // Whether the photos either side are still to be read ahead. The bench steps once they are.
    bool viewerReadAheadPending() const;
    // The photo at index in the order the viewer steps through (grid, album, filter or
    // Places list), as viewerAsset gives it; empty when out of range or not loaded yet.
    Q_INVOKABLE QVariantMap viewerAssetAt(int index) const;
    // From the viewer's photo, or the grid's focused one (the first without focus). Videos
    // and Live Photos show their still. Stopping leaves the last photo shown focused.
    Q_INVOKABLE void startSlideshow();
    // notice: why it stopped, shown once it has (empty when the user ended it).
    Q_INVOKABLE void stopSlideshow(const QString &notice = QString());
    // Queues the unedited iCloud original once, when zoom needs more than the display
    // derivative. Edited photos, local files and a failed fetch are no-ops (no error dialog).
    Q_INVOKABLE void requestViewerOriginal();
    Q_INVOKABLE void clearViewerImageError() { setViewerImageError({}); }
    Q_INVOKABLE void retryViewerMedia();
    Q_INVOKABLE void fallbackViewerStream();
    Q_INVOKABLE void startLivePhotoPlayback();
    Q_INVOKABLE void stopLivePhotoPlayback();
    Q_INVOKABLE void toggleLivePhotoPlayback();
    Q_INVOKABLE void setFocusedIndex(int flatIndex);
    // setFocusedIndex for a photo the user chose with a plain click or the keys (m_focusPicked).
    Q_INVOKABLE void pickIndex(int flatIndex);
    Q_INVOKABLE void moveFocus(int delta);
    Q_INVOKABLE void moveFocusRow(int deltaRows);
    Q_INVOKABLE void moveFocusPage(int deltaPages);
    Q_INVOKABLE void moveFocusHome(bool picked = true); // not picked: the new-photos badge
    Q_INVOKABLE void moveFocusEnd();
    Q_INVOKABLE int jumpToYearMonth(int year, int month);
    Q_INVOKABLE int jumpToYear(int year);
    Q_INVOKABLE int jumpToGroupBelow(int day); // one of PhotoRowModel::groupsBelow; -1: there is none
    // Go to date (Ctrl+G). describeDate reads the typed text back for the box's live hint:
    // {valid, error, text}, text being the date understood or why it isn't one.
    Q_INVOKABLE QVariantMap describeDate(const QString &text) const;
    // Focuses the first photo on or after the date (else the newest older one, with a notice)
    // as one history step, in Days when Years or Months is showing. False if it isn't a
    // date or the view is still loading.
    Q_INVOKABLE bool goToDate(const QString &text);
    Q_INVOKABLE void toggleTimelineStyle();
    Q_INVOKABLE void openFocused();

    // Multi-select (keyed by compositeKey so reloads never shift selection!)
    Q_INVOKABLE void toggleSelected(int flatIndex);
    // Ctrl+click (#671): as toggleSelected, but a selection it starts also takes the current photo
    // if the user picked that one, as in a file manager.
    Q_INVOKABLE void toggleSelectedWithCurrent(int flatIndex);
    Q_INVOKABLE void selectRangeTo(int flatIndex);
    // A day heading's Select Day: selects all of the day (yyyymmdd), or deselects it when all
    // of it is selected. Nothing for undated photos, or a day not in the view or still loading.
    Q_INVOKABLE void toggleDaySelected(int localDay);
    Q_INVOKABLE bool isDaySelected(int localDay) const;
    // Ctrl+A: every photo in the view, including any that arrive while it stays selected.
    Q_INVOKABLE void selectAll();
    Q_INVOKABLE void clearSelection();
    Q_INVOKABLE bool isSelected(int flatIndex) const;

    // Viewport prioritization (called by QML on scroll / view settle)
    Q_INVOKABLE void prioritizeViewport(int firstRow, int lastRow);
    // True while a viewport's missing-thumbnail lookup is still running or its result not yet applied.
    bool viewportLookupPending() const { return m_viewportLookupBusy; }
    // How many tiles the grid keeps alive and their size in device pixels: the memory budget for decoded thumbnails
    // follows from it (F0.8c).
    Q_INVOKABLE void setThumbnailViewport(int tiles, int tilePixels);
    // Drops decoded images and returns free heap pages to the OS, for a hidden window.
    // The trim runs on the I/O pool; tiles still on screen keep their own pixels.
    Q_INVOKABLE void releaseMemory();
    qint64 decodedThumbnailBudget() const { return m_thumbBudgetBytes; }

    // Actions: clipboard, export, drag-and-drop
    Q_INVOKABLE void copyAssetToClipboard(int flatIndex = -1);
    // Hands a copy of the original to an app the user picks in the desktop's chooser (#17),
    // downloading it first if needed. One photo or video; a newer request replaces
    // one still downloading or choosing.
    Q_INVOKABLE void openWith(int flatIndex = -1);
    Q_INVOKABLE void exportCurrentOrSelected();
    // Replaces destPath only once every byte is written.
    static void copyBytesAtomically(const QString &srcPath, const QString &destPath, QString *errorOut) {
        chitra::copyBytesAtomically(srcPath, destPath, errorOut);
    }

    // The album open in the grid, while what is shown is its photos: not a viewer opened on others
    // (Places, `chitra show`).
    QString albumShown() const;
    // Drag-out (#2). When a press becomes a drag, beginDragOut collects the photos (the whole selection when the tile is
    // selected; flatIndex -1 is the viewer's photo), downloads those missing, stages them under their real names and
    // starts the system drag once all are on disk, if the button is still held. endDragGesture reports the release.
    Q_INVOKABLE void beginDragOut(int flatIndex, const QColor &accent = QColor(),
                                  const QColor &accentText = QColor());
    Q_INVOKABLE void endDragGesture();
    // The same drag over a sidebar album (#574), whether the files are still being prepared or
    // the system drag has started: how many photos would go into it, why none can ("" when
    // they can), and the drop, which says that reason and returns false.
    Q_INVOKABLE int dragAlbumCount() const;
    Q_INVOKABLE QString dragAlbumProblem(const QString &albumId) const;
    Q_INVOKABLE bool dropDragOnAlbum(const QString &albumId);
    bool dragOutPreparing() const { return m_dragOut.active; }
    bool dragOutFailed() const { return !m_dragOut.failure.isEmpty(); }
    int dragOutCount() const { return m_dragOut.active ? m_dragOut.count : 0; }
    // Starts the platform drag. Tests replace it; the default runs QDrag with text/uri-list.
    using DragLauncher = std::function<void(const QList<QUrl> &urls, const QImage &preview)>;
    void setDragLauncher(DragLauncher launcher) { m_dragLauncher = std::move(launcher); }
    QString dragStagingRoot() const;
    QString exportStagingRoot() const;

    // Sources & sync
    Q_INVOKABLE void refreshNow();
    // Pause Sync (Shift+R): saved in settings.ini, so a paused library stays paused.
    Q_INVOKABLE void setSyncPaused(bool paused);
    Q_INVOKABLE void toggleSyncPaused() { setSyncPaused(!m_syncPaused); }
    Q_INVOKABLE void onWindowActivated();
    // The newest photos have been on screen long enough to count as seen. Saved at once, but the
    // badge and dots stay until the view changes or the window is focused again.
    Q_INVOKABLE void markNewestSeen();
    Q_INVOKABLE void signIn(const QString &appleId, const QString &password);
    Q_INVOKABLE void submit2FA(const QString &code);
    Q_INVOKABLE void retryAuth();
    // removeLibrary: nothing of the library stays on this computer. iCloud keeps all of it.
    Q_INVOKABLE void signOut(bool removeLibrary = false);
    // Quit and start `chitra --demo`, or (from the demo) normal Chitra at its sign-in dialog.
    Q_INVOKABLE void exploreSampleLibrary();
    Q_INVOKABLE void leaveSampleLibrary();
    // authState "account_mismatch": the user gives up the old account's library.
    Q_INVOKABLE void clearLibrary();
    // The mass-delete guard's banner. Ignoring lasts until the held set grows or Chitra restarts;
    // setView("deletions") shows the photos.
    Q_INVOKABLE void applyHeldDeletions();
    // The photos waiting to be added to albums won't be (#686).
    Q_INVOKABLE void cancelWaitingAlbumAdds();
    Q_INVOKABLE void ignoreHeldDeletions();
    Q_INVOKABLE void clearOriginalsCache();
    // Re-reads cache disk use off the GUI thread; cacheChanged follows.
    Q_INVOKABLE void refreshCacheStats();
    // A grid tile showing key: its thumbArrived() is called when that thumbnail lands.
    Q_INVOKABLE void watchThumb(QObject *tile, const QString &key) { m_thumbWatchers.watch(tile, key); }
    Q_INVOKABLE void armThumbGrace(QObject *item, int delayMs = 180) { m_thumbWatchers.armGrace(item, delayMs); }
    Q_INVOKABLE void cancelThumbGrace(QObject *item) { m_thumbWatchers.cancelGrace(item); }
    Q_INVOKABLE void clearNotice();
    // !: keeps what just happened in the recording for review, and says so.
    Q_INVOKABLE void markRecording();
    Q_INVOKABLE void copyDiagnostics();
    Q_INVOKABLE void reportPlaybackError(const QString &message);
    Q_INVOKABLE void reformatDates();

signals:
    // search() made the search controller (C++ only: the recording hooks its query).
    void searchCreated();
    void viewChanged();
    void libraryChanged();
    void sourcesChanged();
    void albumSortOrderChanged();
    void catalogUpdated();
    void peopleOpeningChanged();
    void indexRunningChanged();
    void backgroundChanged();
    void newPhotosChanged();
    void viewerChanged();
    void viewerMediaChanged();
    void viewerImageErrorChanged();
    void viewerContentChanged();
    void viewerOriginalChanged();
    void slideshowChanged();
    void focusChanged();
    void viewLoadingChanged();
    void selectionChanged();
    void accessibilityChanged();
    void authChanged();
    void libraryRemovalChanged();
    // main() quits, then starts Chitra again with these arguments.
    void relaunchRequested(const QStringList &arguments);
    void capabilitiesChanged();
    void favoriteChanged();
    void deleteChanged();
    void deletingAlbumChanged();
    void renamingAlbumChanged();
    void syncChanged();
    void syncOutcomeChanged();
    void heldDeletionsChanged();
    void albumWaitingChanged();
    void noticeChanged();
    void debugLogChanged();
    void cacheChanged();
    void settingsChanged();
    // A problem with config.toml (couldn't open or save it, or can't use all of it), for
    // Preferences' footer while it is open; an empty message means a failed save has since been saved.
    void configProblem(const QString &message);
    void activeMonthChanged();
    void gridGranularityChanged();
    void tileZoomChanged();
    void sidebarWidthChanged();
    void timelineStyleChanged();
    void heatmapPinnedChanged();
    void sidebarSectionsChanged();
    void summariesChanged();
    void assetThumbReady(const QString &compositeKey);
    void dragOutChanged();
    void scrollToRowRequested(int rowIndex);
    void navigationChanged();
    void searchLeft(); // for somewhere within the view on screen, or while a search ran
    // Back/Forward restoring a grid position: put `row` at the top, or in Years/Months
    // (row -1) scroll to year/month. Go to date also sets dateJump: the timeline rail then
    // shows the focused photo's month, which a sparse final screen may not have at its top.
    // correction: of the position asked for before, now that its photo has loaded; not for a grid
    // that was scrolled since.
    void navigationPositionRequested(int row, int year, int month, bool dateJump, qreal offset = 0, bool correction = false);

private:
    SyncCapabilities syncCapabilities() const;

    enum class PickerPurpose {
        None,
        ExportFile,
        ExportDirectory,
        ImportFolder,
        ImportFiles,
    };

    struct RemapResult {
        bool focusChanged = false;
        bool viewerChanged = false;
        bool selectionChanged = false;
        int reopenViewerIndex = -1;
    };

    // How much a catalog reload has to read (F0.8). Delta: rows inserted since the current
    // snapshot (a crawl page). Verify: every row, diffed against the snapshot (updates,
    // tombstones). Full: a new snapshot from scratch (other view or filter).
    enum class ReloadKind { None, Delta, Verify, Full };

    // Runs fn on the GUI thread, unless this is gone by then. ~Backend waits for every pool, so
    // work on one may use `this` too.
    template <typename F>
    void post(F &&fn) {
        QMetaObject::invokeMethod(this, std::forward<F>(fn), Qt::QueuedConnection);
    }
    // For many lookups on a worker: a connection of its own. Null: use m_db.
    std::unique_ptr<CatalogDb> readerFor(qsizetype lookups) const;

    void initialize(bool autoStartICloud);
    void scheduleCatalogReload();
    void readAlbums();
    void refreshMap(); // if it is shown
    void libraryGoes();
    void setLibraryRemovalPercent(int percent);
    void onLibraryCleared();
    void reloadCatalog(ReloadKind kind = ReloadKind::Verify);
    void updateRecentCutoff();
    void startNextReload();
    void onLoaderMessage(CatalogLoader::Message &&msg);
    void applyCounts(const CatalogCounts &counts, bool assetsChanged);
    void retireSeenPhotos();
    void saveNewPhotosCutoff(qint64 cutoffMs);
    CatalogFilter currentFilter() const;
    RemapResult remapKeysAfterReload(bool assetsChanged);
    void rebuildSourcesList(const QVector<SourceInfo> &sources);
    // Sorts and nests m_albums (read by the loader) into the sidebar lists; no SQL.
    void rebuildAlbumsLists();
    void requestMissingAlbumCovers();
    // Looks on `pool` for the thumbnails of these (source id, asset id) photos and asks the
    // sidecar for those not cached. A change of `latest`, as by the next call with it, drops
    // the lookup, and so does the end of the session.
    void requestMissingThumbs(QThreadPool &pool, std::atomic<int> &latest, QList<QPair<QString, QString>> photos,
                              bool highPriority);
    std::atomic<int> m_coverLookup{0};
    std::atomic<int> m_mapLookup{0};
    std::atomic<int> m_mapDrawerLookup{0}; // open beside the markers, so neither replaces the other
    // What the viewer shows: its photo, or another frame of its burst stack.
    std::optional<LightAsset> currentViewerLightAsset() const;
    std::optional<LightAsset> viewerPhoto() const; // its photo, whichever frame is on show
    QString viewerKey() const; // of what it shows
    void followViewerPhoto();
    void showBurstFrame(bool other, bool byUser);
    // The burst stacks of this view, by their top photos; none where every frame has its tile.
    QHash<QString, int> stackCounts() const;
    int stackCount(const QString &key) const { return stackCounts().value(key); } // 0: no stack
    void showBurstCounts();
    // Points the info panel at the viewer photo, the focused photo or the selection.
    void updateInfoSubject();
    // The selected photos that have loaded, in grid order.
    QList<int> selectedIndices() const;
    void deselect(const QStringList &keys);
    void deselectKept(const QHash<QString, AssetLocator> &assets);
    // Select All with every photo taken out again is no selection: later photos stay unselected.
    void dropEmptySelectAll();
    void openMapView(bool autoFit);
    // Switches the grid to a view and filter without touching history.
    void applyGridView(const QString &view, const QString &sourceId, const QString &albumSourceId,
                       const QString &albumId, const QString &albumTitle, SearchResultPtr search = {});
    // applyGridView() but for the photos themselves.
    void switchGridView(const QString &view, const QString &sourceId, const QString &albumSourceId,
                        const QString &albumId, const QString &albumTitle, SearchResultPtr search);
    // Reads a search's photos; the view changes only once they are here (commitSearch).
    void showSearch(SearchResultPtr result);
    void commitSearch();
    void cancelSearch(); // the user went somewhere else meanwhile; also stops People from opening
    void dropPendingSearch();
    // Every step of the history, every jump and every change of library passes here: a search still
    // running then, or People still opening, would later replace what the user went to. (Views and the viewer: cancelSearch.)
    void endRunningSearch();
    void showPeople();
    void parkGrid();
    ReloadKind missedByGrid() const; // what the photos on screen would still have read
    bool catalogSettled() const;     // the photos, counts and names in memory are the catalog's
    void showSnapshot(SnapshotPtr snapshot, const CatalogCounts &counts, ReloadKind missed);
    void applySearchFilter(CatalogFilter *filter, const SearchResultPtr &search) const;
    bool restoreParkedGrid();
    // Another view's photos in the grid; the layout may follow (gridGranularity).
    void replaceSnapshot(SnapshotPtr snapshot);
    void applyGridGranularity(const QString &granularity);
    void openViewerAt(int flatIndex, bool frameOnTile = false); // frameOnTile: on the frame that the tile shows
    // Opens the viewer on a list of photos (Places), or detached on one grid photo while the
    // grid it belongs to is still loading after Back/Forward.
    void showViewerAssets(QVector<LightAsset> assets, int index, bool detached);
    NavEntry captureNav() const;
    AssetLocator viewportTopLocator(int *inDay = nullptr) const;
    void commitNavigation(const NavEntry &leaving, bool jump = false);
    void stepHistory(int delta);
    bool navEntryReachable(const NavEntry &e) const;
    void restoreNav(const NavEntry &target, const NavEntry &leaving);
    // Applies the restored grid position as far as the loaded snapshot allows.
    void resolveNavPending(bool loadDone);
    static constexpr double kShowOnMapZoom = 12.0;
    void scheduleInfoUpdate();
    static QVariantMap lightAssetToViewerMap(const LightAsset &a);
    void attachSource(ICloudSource *source);
    ICloudSource *sourceForId(const QString &sourceId) const;
    void prepareViewerMedia();
    void startViewerMediaLookup(const LightAsset &asset, bool wantLivePlay);
    void finishViewerMediaLookup(const LightAsset &asset, const QString &existing, int sessionGen);
    void noteViewerPhoto(bool userStep = true);
    void readViewerNeighboursAhead();
    void dropViewerReadAhead();
    void loadViewerPhoto(bool userStep = true); // m_viewer is another photo now: gets its picture and its clip
    void resetViewerZoomFetch();
    void scheduleViewerContentProbe();
    void clearViewerMedia(bool cancelPending = true);
    void cancelViewerVideoRequest();
    void downloadViewerVideo(const QString &key);
    void downloadInsteadOfStream(); // the stream of the viewer's video is gone
    void playViewerFile(const QString &path);
    void failViewerVideo(bool watched, const QString &message);
    void failViewerOriginal();
    bool isConnecting() const;
    void importWaiting();
    void cancelActiveViewportThumbs();
    // Every download goes through here: one that can't arrive ends at once, through onAssetFailed.
    void requestAssetFromSource(const QString &sourceId, const QString &assetId, CacheTier tier, bool highPriority);
    bool downloadCanArrive(CacheTier tier) const;
    void onAssetFailed(const QString &sourceId, const QString &assetId, CacheTier tier, const QString &reason);
    void cancelAssetFromSource(const QString &sourceId, const QString &assetId, CacheTier tier);
    // Whether a copy to the clipboard, a drag-out, an export or Open with waits for this download.
    bool transferWaitsFor(const QString &key, CacheTier tier) const;
    struct ExportWorkItem {
        QString srcPath;
        QString destPath;
        exporting::PhotoMeta meta;
    };
    // One export command: cached files, downloads and copy/conversion errors end in a single message.
    struct ExportRun {
        exporting::Options options;
        int total = 0;
        int finished = 0; // includes failed
        int failed = 0;
        QString firstError;
        QMutex workMutex;
        QVector<ExportWorkItem> pendingWork;
        int activeWorkers = 0;
        bool combinedPdf = false;
        QString pdfDestPath;
        QString pdfTitle;
        qint64 pdfCreationEpochMs = 0;
        int pdfTzOffsetSec = 0;
        std::shared_ptr<QTemporaryDir> pdfStagingDir; // the pages' copies; none if all were cached
        QVector<QString> pdfSources; // in page order; empty while downloading/failed
        QVector<bool> pdfFailed;
        int pdfWaiting = 0;
        bool pdfWriteStarted = false;
    };
    struct WaitingExport {
        CacheTier tier = CacheTier::Original;
        QString destPath;
        int pdfIndex = -1; // >= 0 for combined multi-page PDF
        exporting::PhotoMeta meta;
        std::shared_ptr<ExportRun> run;
    };
    QVector<LightAsset> exportTargets();
    bool startPicking(PickerPurpose purpose);
    void pickExportPlace(const QVector<LightAsset> &assets, const exporting::Options &options,
                         const QString &albumTitle);
    void performBatchExport(const QVector<LightAsset> &assets, const QString &destDir, const exporting::Options &options);
    // On m_ioPool: a free name in `destDir` for each photo, reserved in m_exportDests. Empty if
    // the folder can't be used.
    QVector<QPair<LightAsset, QString>> claimExportPaths(const QVector<LightAsset> &assets, const QString &destDir,
                                                         exporting::Format format);
    void releaseExportPath(const QString &destPath);
    // Each photo to its path; the photos of a combined PDF all have the same one.
    void startExport(const QVector<QPair<LightAsset, QString>> &items, const exporting::Options &options,
                     int sessionGen, const QString &albumTitle = {});
    void addPdfDownload(const std::shared_ptr<ExportRun> &run, int pdfIndex, const QString &srcPath);
    // On m_ioPool.
    void copyExportFiles(const std::shared_ptr<ExportRun> &run, const QVector<ExportWorkItem> &copies,
                         const std::shared_ptr<QEventLoopLocker> &locker);
    void convertExportItems(const std::shared_ptr<ExportRun> &run, const QVector<ExportWorkItem> &work);
    void writeCombinedPdfIfReady(const std::shared_ptr<ExportRun> &run);
    void finishExportFiles(const std::shared_ptr<ExportRun> &run, const QStringList &destPaths, int failed,
                           const QString &error);
    QString exportErrorText(exporting::ErrorCode code) const;
    QVector<WaitingExport> takeWaitingExports(const QString &key, CacheTier tier);
    void failWaitingExport(const WaitingExport &item, const QString &reason);
    void failWaitingExports();
    void failUnavailableDownloads();
    QString unavailableDownloadReason(CacheTier tier) const;
    QString noDownloadReason() const;
    void setViewerImageError(const QString &error);
    void setHeldDeletions(int count, bool ignored);
    void endSlideshow();
    void showExportMessage(const QString &msg);
    void failExport(const QString &msg);
    bool canDownload() const;
    bool canDownloadNow() const; // and the sidecar runs
    // The photo a copy or Open with acts on: the one at flatIndex, or for -1 the viewer's or
    // the focused one.
    std::optional<LightAsset> actionTarget(int flatIndex) const;
    // The photos of a copy or a drag, taken on the GUI thread: one, or the selection.
    struct HandoutPick {
        std::optional<LightAsset> single;
        SnapshotPtr snapshot;
        bool selectAll = false;
        QHash<QString, AssetLocator> selectedKeys;
    };
    // Their files, as far as they are here.
    struct Handout {
        QVector<dragout::Source> sources;
        QHash<QString, int> pending; // composite key of a file to download -> its index
        QVector<LightAsset> missing; // the same photos
        int skippedUploads = 0;
        // More missing photos than this make a drag or a copy wait too long; Export suits them better.
        bool tooMany() const { return missing.size() > 50; }
    };
    HandoutPick pickSelection() const;
    // On m_ioPool; none when cancelled.
    std::optional<Handout> resolveHandout(const HandoutPick &pick, const std::function<bool()> &cancelled) const;
    static QString newBatchDir(const QString &root, int id);
    // A copy at work: a newer one, or a removal of the library, overtakes it.
    struct ClipboardRun {
        int id = 0;
        int removals = 0;
        std::shared_ptr<QEventLoopLocker> locker;
    };
    ClipboardRun clipboardRun();
    // These three on m_ioPool. The copied files; none when overtaken.
    std::optional<QList<QUrl>> stageClipboardFiles(const ClipboardRun &run, const QVector<dragout::Source> &sources,
                                                   QString *err);
    void putPictureOnClipboard(const ClipboardRun &run, const std::optional<LightAsset> &asset,
                               const QString &shownPath);
    void putFilesOnClipboard(const ClipboardRun &run, const QVector<dragout::Source> &sources, bool isVideo,
                             int leftOut);
    void copySelectionToClipboard();
    void downloadClipboardFiles(const QVector<LightAsset> &missing);
    void onClipboardFile(const QString &key, CacheTier tier, const QString &localPath, const QString &reason);
    void failClipboardFiles(const QString &reason);
    void finishClipboardFiles(const QString &reason);
    // On m_ioPool.
    void stageOpenWith(int id, const QString &srcPath, const QString &name,
                       const std::shared_ptr<QEventLoopLocker> &locker);
    void chooseAppForCopy(const QDBusUnixFileDescriptor &fd);
    void failOpenWith(const QString &reason);
    void discardOpenWithCopy();
    bool openInDefaultApp(const QUrl &url);
    void scheduleCacheLimitEnforce();
    void runCacheLimitEnforce();
    void measureCache(std::optional<qint64> fixedLimit); // on m_ioPool
    void applyCacheStats(const ThumbnailDiskUsage &usage, const CacheLimit &limit);
    void failPendingTransfers();
    void appendDebugLog(const QString &line);
    // config.toml: saves a setting changed in the app (off the GUI thread), and applies
    // the file when it changes on disk.
    void saveSetting(const QString &id, const QVariant &value);
    void watchConfig();
    void reloadConfig();
    void applyConfig(const config::Values &values);
    void reportConfigWarnings(const QStringList &warnings);
    void reportConfigProblem(const QString &message, bool failedSave = false);
    void settleSaveProblem();
    void updateActiveMonthForRow(int rowIndex);
    void scrollToPhoto(int flatIndex);
    int jumpTo(int row, int flatIndex); // returns row
    void rebuildSummariesIfActive();
    void readLooks();
    void forgetLooks(); // those of other photos than now, or for a view that closed
    void setNotice(const QString &msg, int ms = 4000);
    void clearFavoriteWrite();
    void reconcileFavoriteWrite();
    void setError(const QString &msg);
    bool dropUploadPlaceholders(QVector<LightAsset> &assets);
    QString skippedUploadsText(int count) const;
    void followUploadedPhoto(qint64 uploadId, const QString &assetId);
    QString m_viewerReplacedKey; // the placeholder the open viewer showed, until the next reload
    void onDragAssetReady(const QString &key, CacheTier tier, const QString &localPath);
    void onDragAssetFailed(const QString &key, CacheTier tier, const QString &reason);
    void resetDragOut();
    void failDragOut(const QString &message, bool isError = true);
    void cancelDragDownloads();
    void cancelUnlessAwaited(const QString &sourceId, const QString &assetId, CacheTier tier);
    void setDragBusyCursor(bool busy);
    void launchSystemDrag(const QList<QUrl> &urls, const QImage &preview);

    Options m_opts;
    CatalogDb m_db;
    CacheManager m_cache;
    PhotoRowModel m_rowModel;
    FilePicker *m_filePicker = nullptr;
    ThumbImageProvider *m_imageProvider = nullptr; // non-owning; owned by QQmlEngine
    MapTileProvider *m_mapTileProvider = nullptr;  // non-owning; owned by QQmlEngine
    std::unique_ptr<MapController> m_mapController;
    std::unique_ptr<InfoPanel> m_info;
    std::unique_ptr<SearchController> m_search; // null until the field is used
    std::unique_ptr<TownNames> m_townNames; // the town of each photo, for the search field (#744)
    std::unique_ptr<IndexJob> m_indexJob; // null until its state is read
    void updateAutoIndex();
    void doubtIndex(const QString &problem);
    std::unique_ptr<AutoIndex> m_autoIndex;
    bool m_autoIndexStarted = false; // the first catalog load is over
    void updateChecking(bool turnedOffHere = false, bool atStart = false);
    void removeUnwantedModel();
    std::unique_ptr<ReaderJob> m_readerJob; // null until search.check is on or Preferences opens
    bool m_checks = false;                  // search.check, as it was last applied
    bool m_modelUnwanted = false;           // turned off in Preferences: its model goes once that is saved
    std::unique_ptr<PeopleController> m_people; // null until People is opened
    std::unique_ptr<UploadController> m_uploads;
    std::unique_ptr<AlbumProposal> m_albumProposal;
    std::unique_ptr<AlbumPicker> m_albumPicker;
    std::unique_ptr<AlbumRemoval> m_albumRemoval;
    std::unique_ptr<ExportController> m_exporter;
    std::unique_ptr<BurstController> m_burst;
    void onRemovalFinished(const QString &albumId, bool shared, const QStringList &ids, bool all);
    bool removingFromAlbum() const;
    bool sharedAlbumOpen() const;
    // An album just made in the sidebar, to open once the album list has it; "" as soon as the
    // user goes anywhere else. m_openNewAlbum: one is being made, and the user is still where they asked.
    QString m_albumToOpen;
    bool m_openNewAlbum = false;
    void openNewAlbum();
    bool m_infoUpdatePending = false;

    std::unique_ptr<ICloudSource> m_icloudSource;
    std::unique_ptr<PreviewPreparation> m_previews;
    void updatePreviews();
    bool m_previewWindowHidden = false;
    // Stay false until the startup cache-limit pass completes and measures previewBytes against
    // limitBytes, so neither early auth nor a concurrent refreshCacheStats() enables previews
    // before initial eviction settles.
    bool m_initialCacheLimitEnforced = false;
    bool m_previewStorageAvailable = false;

    QString m_activeView = QStringLiteral("all");
    QString m_activeSourceId;
    QString m_activeAlbumSourceId;
    QString m_activeAlbumId;
    QString m_activeAlbumTitle;
    SearchResultPtr m_activeSearch;  // of the search view
    SearchResultPtr m_pendingSearch; // its photos are being read
    // The grid a search or People was opened from, kept while that is on screen: going back is then at once,
    // to the very row, which reading a large library again can't do (resolveNavPending).
    struct ParkedGrid {
        SnapshotPtr snapshot;
        CatalogFilter filter;
        CatalogCounts counts;
        ReloadKind missed = ReloadKind::None; // what the catalog reported meanwhile
    };
    ParkedGrid m_parked;
    bool m_keepPlace = false; // the photos on their way are those of the grid on screen, read again
    QVariantList m_sourcesList;
    QVector<AlbumInfo> m_albums; // last CatalogLoader::startAlbumsRead result
    // An empty one if there is none. A Shared Album can have the ID of an album in the library.
    const AlbumInfo &findAlbum(const QString &albumId, const QString &sourceId = {}) const;
    static QString titleOf(const QString &title); // of an album; it may have none
    bool isPostable(const QString &albumId) const;
    bool m_albumsRead = false;
    ThumbWatchers m_thumbWatchers;
    AlbumsModel m_userAlbums;
    AlbumsModel m_sharedAlbums;
    QVector<AlbumRow> m_postableAlbums; // the Shared Albums that take the user's posts, in the sidebar's order
    QVector<AlbumRow> m_ownAlbums; // the user's albums in the sidebar's order, also those in closed folders
    QString m_albumSortOrder = QStringLiteral("recent");
    QSet<QString> m_collapsedFolders;
    Library m_library = Library::Both; // the user's choice, kept while there is no Shared Library
    void saveLibrary(Library library);
    CatalogCounts m_counts; // as last read
    bool m_countsLoaded = false;
    qint64 m_recentSinceMs = 0; // Recently Added's cutoff, moved on by updateRecentCutoff()
    int m_newPhotoCount = 0;
    qint64 m_newestAddedMs = 0; // latest added time among the new photos
    qint64 m_seenAddedMs = 0;   // new photos up to here were seen; their marks go on leaving the view

    bool m_viewerOpen = false;
    int m_viewerIndex = -1;
    AssetLocator m_viewer; // the grid's photo, also while another frame of its burst is on show (m_burst)
    QVector<LightAsset> m_mapViewerAssets; // non-empty when opened from Map, or detached (below)
    bool m_viewerDetached = false;         // a grid photo shown before its grid has loaded
    bool m_slideshowRunning = false;
    bool m_slideshowOpenedViewer = false;  // started from the grid: stopping closes the viewer
    std::unique_ptr<IdleInhibitor> m_idleInhibitor; // only while a slideshow runs
    QHash<QString, AssetLocator> m_favoriteAssets; // by composite key, until the catalog has the change
    bool m_favoriteValue = false;
    bool m_favoriteAcknowledged = false;
    QSet<QString> m_deleteKeys; // composite keys of the delete under way
    bool m_deleteIsVideo = false;
    void onAlbumDeleted(int requestId, const QString &albumId, bool ok, const QString &code);
    int m_albumDeletion = 0; // the request that deletes an album, until it is answered
    QString m_deletingAlbumTitle;
    QSet<QString> m_deletedAlbums; // by this window; an album's id never returns
    void dropDeletedAlbums();
    void onAlbumRenamed(int requestId, bool ok, const QString &code, const QString &title);
    int m_albumRenaming = 0; // the request that renames an album, until it is answered
    struct { QString albumId, from, to, name; } m_renamedAlbum; // the last one, name as messages say it; see showRenamedAlbum()
    void showRenamedAlbum();
    int m_writeSkipped = 0;         // selected photos the change under way left out
    int m_deleteSelection = -1;     // m_selectionRevision when a delete of the selection was sent, else -1
    int m_favoriteSelection = -1;   // the same for a favorite change
    int m_removalSelection = -1;    // and for a removal from the open album
    // Photos that are about to leave the view: the selection lets go of them (all of it, if it still is the one
    // of that revision), and the focus moves to the next photo that stays.
    void movePast(const QSet<QString> &gone, int selection);
    // The selected photos that can be changed in iCloud, in grid order: none when there are more than
    // kMaxAssetWrite. Worked out once per selection, as every focus move asks.
    struct SelectionWrite {
        int revision = -1;
        QVector<AssetLocator> assets;
        QVector<AssetLocator> notFavorite; // those of them that aren't
        QVector<AssetLocator> posts; // photos of a Shared Album, which can only be removed from it
        int folded = 0; // the frames of the burst stacks among the assets, without their top photos
    };
    mutable SelectionWrite m_selectionWrite;
    const SelectionWrite &selectionWrite() const;
    QVariantMap writeTarget(bool capable, bool posts = false) const; // posts: of a Shared Album, not iCloud's library
    void favoriteWriteChanged();
    QString m_viewerMediaUrl;
    bool m_viewerMediaLoading = false;
    QString m_viewerMediaError;
    QString m_viewerImageError;
    bool m_viewerLivePlaying = false;
    bool m_pendingLivePlay = false;
    qint64 m_viewerMediaReceivedBytes = 0;
    qint64 m_viewerMediaTotalBytes = 0;
    int m_viewerContentW = 0;
    int m_viewerContentH = 0;
    int m_viewerDisplayW = 0;
    int m_viewerDisplayH = 0;
    bool m_viewerOriginalLoading = false;
    bool m_viewerOriginalChecking = false;
    bool m_viewerOriginalReady = false;
    bool m_viewerOriginalFailed = false;
    QString m_viewerOriginalKey;
    QString m_viewerGifPath;
    int m_viewerProbeGen = 0;
    int m_viewerOriginalGen = 0;
    std::atomic<int> m_viewerMediaGen = 0;
    bool m_viewerMediaChecking = false;
    QString m_waitingVideoKey;
    QString m_finishedStreamKey;  // the loopback stream's download completed: the file is cached, the stream keeps serving it
    QString m_finishedStreamPath; // cached file for m_finishedStreamKey, ready if the sidecar stops
    QSet<QString> m_activeViewportThumbIds;
    struct ViewportThumbCandidate {
        QString id;  // asset id
        QString key; // thumbnail cache key
    };
    void startViewportLookup(QList<ViewportThumbCandidate> candidates, int gen);
    void applyViewportMissing(const QStringList &missingICloudIds);
    int m_viewportLookupGen = 0;           // bumped by every viewport; stale lookups are dropped
    bool m_viewportLookupBusy = false;     // one m_ioPool lookup at a time
    std::optional<QList<ViewportThumbCandidate>> m_viewportPending; // the newest viewport, waiting
    int m_focusedIndex = -1;
    AssetLocator m_focused;                     // empty while the focused photo is still loading
    // Whether the user put the focus where it is: clicked the photo, opened it or moved to it. Not
    // at launch, after a jump or a slideshow, or once a selection has ended (toggleSelectedWithCurrent).
    bool m_focusPicked = false;
    // compositeKey -> where it was: the selected photos, or after Select All (m_selectAll) the
    // ones deselected since. Select All stores no key per photo, so it costs the same at 300k.
    QHash<QString, AssetLocator> m_selectedKeys;
    bool m_selectAll = false;
    bool m_accessibilityActive = QAccessible::isActive();
    void accessibilityActiveChanged(bool active) override {
        if (active == m_accessibilityActive)
            return;
        m_accessibilityActive = active;
        emit accessibilityChanged();
    }
    AssetLocator m_lastSelectedAnchor;
    // Pending upload-placeholder replacement intent (#795): preserves focus, open viewer and
    // selection/exclusion across reloads that overtake upload_state (done/duplicate) or finish
    // before the replacement asset lands in the loaded snapshot.
    struct PendingUploadFocus {
        QString uploadKey;
        QString targetKey;
        AssetLocator hint;
        bool picked = false;
        bool active() const { return !uploadKey.isEmpty(); }
    };
    struct PendingUploadViewer {
        QString uploadKey;
        QString targetKey;
        AssetLocator hint;
        bool reopen = false;
        bool active() const { return !uploadKey.isEmpty(); }
    };
    struct PendingUploadSelection {
        QString uploadKey;
        QString targetKey;
        AssetLocator hint;
        bool hasKey = false;
        bool excluded = false; // true when remembered from m_selectedKeys while m_selectAll was true
        bool anchor = false;
    };
    PendingUploadFocus m_pendingUploadFocus;
    PendingUploadViewer m_pendingUploadViewer;
    QList<PendingUploadSelection> m_pendingUploadSelections;
    QSet<QString> m_explicitSelectionEdits;
    // Placeholders that ended without a replacement (discarded, or done without asset_id):
    // skipped when a reload drops them so they never arm stale pending follow state.
    QSet<QString> m_terminalUploadKeys;
    qint64 m_lastReplacedUploadId = 0;
    void noteExplicitSelectionEdit(const QString &key);
    void clearPendingUploadSelections();
    bool followPendingSelections(const QString &uploadKey = {});
    void noteSelectionChanged();
    int findPendingUploadTarget(const QString &targetKey, const AssetLocator &hint) const;
    int m_selectionRevision = 0;
    int m_infoSelectionRevision = -1; // selection the Info drawer last summarised, or -1
    void forgetInfo(bool summary = true); // what the Info drawer read, and reads it again once for a burst of changes
    AssetLocator m_infoSole;          // the one photo left selected after Select All
    int m_infoSoleRevision = -1;      // selection m_infoSole was found for, or -1

    QString m_authState = QStringLiteral("offline");
    QString m_authHint;
    QString m_appleId;
    int m_libraryRemovalPercent = 0;
    std::atomic<int> m_libraryRemovals = 0; // a clipboard copy that outlives one deletes itself
    // Cache bytes the running Sign Out and Remove frees, for its closing notice; -1 without one.
    qint64 m_removingBytes = -1;
    QString m_syncPhase = QStringLiteral("idle");
    QString m_syncOutcome;
    QDateTime m_syncedAt;
    QString m_backgroundPhase;
    int m_backgroundDone = 0;
    int m_backgroundTotal = 0;
    int m_syncSynced = 0;
    int m_syncTotal = 0;
    bool m_syncPaused = false;
    int m_heldDeletions = 0;
    int m_heldRevision = 0; // names the held set the user is asked about
    bool m_heldDeletionsIgnored = false;
    int m_waitingAlbumAdds = 0;
    QStringList m_waitingAlbums; // their album ids

    QString m_errorMessage;
    bool m_errorFromICloud = false;
    bool m_reformattingDates = false;
    QString m_noticeMessage;
    bool m_connectingAgents = false;
    // Files `chitra import` handed over while iCloud was still connecting, each batch with its album.
    QVector<std::pair<QList<QUrl>, QString>> m_importsWaiting;
    QStringList m_debugLogs;

    PickerPurpose m_pickerPurpose = PickerPurpose::None;
    int m_transferSessionGen = 0; // bumped when sync/auth retires in-flight downloads
    QVector<LightAsset> m_pendingExportAssets;
    exporting::Options m_pendingExportOptions;
    QString m_pendingExportAlbum;
    QMultiHash<QString, WaitingExport> m_waitingExportFiles; // compositeKey -> files being downloaded
    QHash<QString, int> m_exportLookupKeys;                  // compositeKey -> active off-thread export lookups
    QMutex m_exportDestsMutex;                               // guards m_exportDests across GUI and naming workers
    QSet<QString> m_exportDests;                             // destinations of unfinished exports
    QStringList m_exportFailures;                            // results still shown as an error
    QString m_clipboardLookupKey;       // in-flight lookup on m_ioPool, kept alive by transferWaitsFor
    CacheTier m_clipboardLookupTier = CacheTier::Display;
    QString m_waitingClipboardKey;
    QVector<dragout::Source> m_clipboardFiles;
    bool m_clipboardIsVideo = false; // one video, not a selection: its messages say so
    int m_clipboardLeftOut = 0;      // selected files still uploading
    QHash<QString, int> m_clipboardPending; // composite key of a file still downloading -> its index
    std::atomic<int> m_clipboardCopy = 0;   // only the newest copy reaches the clipboard
    QMutex m_clipboardStaging;              // held by the copy writing its files

    struct OpenWith {
        std::atomic<int> id = 0; // the newest request; the copying worker drops older ones
        QString name;       // the file name the other app sees
        QString lookupKey;  // in-flight original lookup on m_ioPool
        QString waitingKey; // the original being downloaded
        QString copy;       // what the chooser was opened for
        std::unique_ptr<PortalRequest> request; // made on first use
    };
    OpenWith m_openWith;

    struct DragOut {
        bool active = false;         // button held, files not handed to the system drag yet
        int id = 0;                  // stale lookup and staging results are dropped by id
        int count = 0;               // photos in this drag (known before worker resolution)
        QString lookupKey;           // single-item lookup key, kept alive by transferWaitsFor
        CacheTier lookupTier = CacheTier::Display;
        std::shared_ptr<std::atomic<bool>> released; // tells the lookup/staging worker to stop
        QVector<dragout::Source> sources;
        QHash<QString, int> pending; // compositeKey -> index in sources, awaiting download
        QString thumbPath;
        QColor accent;
        QColor accentText;
        qreal devicePixelRatio = 1;
        QString failure; // why the files can't go out, said at the release
        bool failureIsError = true;
    };
    DragOut m_dragOut;
    void stageDragOut(const DragOut &drag, int skippedUploads, const std::shared_ptr<QEventLoopLocker> &locker); // on m_ioPool
    // What a drop on an album adds, fixed when the drag begins. It outlives m_dragOut: the
    // system drag runs after that is reset.
    struct DragAlbum {
        QStringList ids;
        int leftOut = 0;
        bool tooMany = false;
    };
    std::optional<DragAlbum> m_dragAlbum;
    int m_dragOutSeq = 0;
    bool m_dragBusyCursor = false;
    DragLauncher m_dragLauncher;
    QElapsedTimer m_lastFocusRefresh;
    QTimer m_reloadCoalesceTimer;
    QTimer m_budgetTimer;
    QTimer m_noticeTimer;
    QTimer m_viewerPrefetchTimer; // reads the neighbours ahead once the viewer settles
    int m_viewerStepDirection = 1; // +1 or -1: the way the user last stepped
    QThreadPool m_ioPool;
    QThreadPool m_viewportPool; // one thread for viewport thumbnail lookups (#338)
    QThreadPool m_exportPool;   // bounded image/PDF conversion workers (max 2) so RSS stays flat
    std::unique_ptr<CatalogLoader> m_loader;
    int m_loadGeneration = 0;
    bool m_loadInFlight = false;    // a full load (until LoadDone) or an update is running
    bool m_snapshotComplete = false; // the current snapshot has every row
    ReloadKind m_pendingReload = ReloadKind::None;
    bool m_batchSinceIdle = false; // a catalog_batch came after the last idle: the next one verifies
    // Search was told of a catalog_batch since the counts were last read: counts that changed with it say nothing new.
    bool m_searchToldOfBatch = false;
    bool m_hasLoadedFirstBatch = false;
    bool m_budgetEnforceRunning = false;
    bool m_budgetEnforcePending = false;
    NavHistory m_nav;
    int m_viewportTopRow = -1;
    qreal m_viewportTopOffset = 0;
    int m_viewportYear = 0;
    int m_viewportMonth = 0;
    // A Back/Forward grid position waiting for its photos to load.
    struct NavPending : GridPlace {
        bool active = false;
        bool scrolled = false;
        bool focusDone = false;
        bool viewerDone = false;
        // Where the grid was put before the photo itself had loaded.
        int placedRow = -1;
        qreal placedOffset = 0;
        AssetLocator viewer = {};
    };
    NavPending m_navPending;
    bool m_awaitingFirstPart = false;
    QString m_dateNotice; // go to date's last notice, replaced by its next jump
    QString m_activeMonthLabel;
    QString m_gridGranularity = QStringLiteral("days");
    double m_daysTileZoom = 1.0;
    double m_allTileZoom = 1.0;
    int m_sidebarWidth = 0; // 0 = automatic fluid width
    std::unique_ptr<SettingsStore> m_settings; // settings.ini
    // Changes a setting kept there.
    template <typename T>
    void keep(T &current, const T &value, const QString &key, void (Backend::*changed)());
    QString m_timelineStyle = QStringLiteral("fisheye");
    bool m_heatmapPinned = true;
    bool m_mediaTypesOpen = false;
    bool m_utilitiesOpen = false;
    QVariantList m_yearSummaries;
    QVariantList m_monthSummaries;
    QString m_summariesOf; // the granularity the lists are of, for the view shown now
    // How the photos of the grid look as covers (#843), by flat index: only while Years or Months shows.
    enum class Looks { None, Reading, Known };
    Looks m_looksState = Looks::None;
    bool m_hasIndex = true;            // false: none when the catalog was last read, so there is nothing to wait for
    std::vector<PhotoLook> m_looks;    // empty: no index, so the catalog's facts decide
    std::atomic<int> m_looksRead = 0;  // the newest read: an older one stops, and what it found is for nothing
    qint64 m_lastThumbBytes = -1;
    qint64 m_lastPreviewBytes = 0;
    int m_previewFiles = 0;
    int m_thumbFiles = 0;
    int m_thumbKeptSinceDay = 0;
    std::optional<qint64> m_cacheLimitFixedBytes; // unset: Auto
    // config.toml couldn't be read at startup, so the user's cache limit isn't known yet:
    // until it is, only the low-disk guard evicts (enforcedLimitBytes).
    bool m_cacheLimitUnknown = false;
    std::optional<qint64> enforcedLimitBytes() const;
    // icloud.writes (F0.6): the switch every iCloud write sits behind, read at startup. The
    // sidecar combines it with session health into the capabilities the UI offers.
    bool m_icloudWrites = false;
    config::Values m_config;
    std::unique_ptr<config::Writer> m_configWriter; // null without a config path
    QFileSystemWatcher m_configWatcher;
    QTimer m_configDebounce;
    QStringList m_configWarnings; // shown once per distinct set
    quint64 m_configGeneration = 0; // the newest read or in-app change of config.toml
    bool m_saveProblemShown = false; // the last configProblem was a failed save
    CacheLimit m_cacheLimit;                      // from the last pass; 0 until then
    std::atomic<bool> m_stopping{false};
    qint64 m_thumbBudgetBytes; // ThumbImageProvider's default until the grid reports its viewport
    int m_thumbTilePixels = 0;
    qint64 m_lastOriginalsBytes = -1;
};

} // namespace chitra
