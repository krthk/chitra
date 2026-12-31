// Info panel (F1.4): the details of the photo on screen, or a summary of a selection.
//
// What the in-RAM LightAsset holds (dates, size, flags) shows at once. The rest is read on one worker
// thread: InfoReader's lookups in the catalog, the image index and a cached file, and the offline
// basemap's reverse geocoder. Results are kept in a small LRU and the neighbours of the subject are read
// ahead, so stepping through photos with the panel open never waits. With the drawer closed only the
// place is read, for the viewer's header, and nothing while neither shows anything. The other years in the
// photo's town come last, by themselves: they can take 40 ms.

#pragma once

#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QThreadPool>
#include <QVariantMap>
#include <QVector>

#include <atomic>
#include <functional>
#include <optional>

#include "catalogsnapshot.h"
#include "inforeader.h"
#include "types.h"

namespace chitra {

class Basemap;
class SettingsStore;

class InfoPanel : public QObject {
    Q_OBJECT
    // The drawer: toggled with the info button, I (tap) or held I (peek). Remembered in settings.ini.
    Q_PROPERTY(bool open READ isOpen WRITE setOpen NOTIFY openChanged)
    // Details of the current subject (keys documented in infopanel.cpp), or {} when there is none.
    Q_PROPERTY(QVariantMap details READ details NOTIFY detailsChanged)
    Q_PROPERTY(int mapZoom READ mapZoom CONSTANT)
    // Whether the File section shows more than the name. Remembered in settings.ini.
    Q_PROPERTY(bool fileOpen READ isFileOpen WRITE setFileOpen NOTIFY fileOpenChanged)

public:
    // How long I must be held for its release to close the drawer again (a peek).
    static constexpr int kPeekHoldMs = 300;
    static constexpr int kCacheEntries = 64;
    // The map in the drawer, some 65 km across: the town and those around it. The offline map has no streets, so
    // closer up many places are a blank with a road or two, and further out a town is a speck.
    static constexpr int kMapZoom = 9;

    InfoPanel(const QString &dataDir, const QString &cacheDir, SettingsStore *settings, QObject *parent = nullptr);
    ~InfoPanel() override;

    bool isOpen() const { return m_open; }
    void setOpen(bool open);
    QVariantMap details() const { return m_details; }
    int mapZoom() const { return kMapZoom; }
    bool isFileOpen() const { return m_fileOpen; }
    void setFileOpen(bool open);

    // The reverse geocoder lives in the map tile provider, which QML owns. Null detaches it: the
    // app quits, so what is being read is stopped first.
    void setBasemap(Basemap *basemap);

    // What to describe. `active` is false when nothing is on screen that needs details
    // (grid with the drawer closed, Places). Neighbours are read ahead into the cache.
    void setSubject(const LightAsset &asset, const QVector<LightAsset> &neighbours, bool active);
    // A summary of several photos. They share their text with the snapshot, so a
    // selection of the whole library is copied without building a string per photo.
    void setSelection(const GridPhotos &photos);
    void clearSubject();
    // A photo's thumbnail (where its EXIF lives) just arrived: read it again if it was read without.
    void thumbnailArrived(const QString &compositeKey);
    // Albums, people, towns or the index changed: what was read of every photo may no longer be so. What is
    // shown stays until setSubject() or setSelection(), which have to follow, have read it again.
    // summary: also of a selection, which doesn't say anything a sync could have changed since otherwise.
    void forget(bool summary = true);
    // The library to count the photos of a day and the years in.
    void setLibrary(Library library);
    // How many photos an album has, as the sidebar shows it: those of the library shown, which an album opens with.
    // Asked for the few albums shown; -1 when it doesn't know one. albumsCounted(): it may say something else now.
    void setAlbumCounter(std::function<int(const QString &sourceId, const QString &albumId)> count) { m_albumCount = std::move(count); }
    void albumsCounted();
    // Re-formats visible dates and numbers after a live locale/language change.
    void reformatDates();

    // The I key: a tap toggles the drawer; holding it past kPeekHoldMs peeks, and the release
    // puts the drawer back as it was.
    // The info button: flips the drawer and remembers it.
    Q_INVOKABLE void toggle();
    Q_INVOKABLE void keyPressed();
    Q_INVOKABLE void keyReleased();
    // Tests make taps and holds deterministic with 0 (every release is a hold) or a large value.
    void setPeekHoldMs(int ms) { m_peekHoldMs = ms; }
    void waitForReads() { m_pool.waitForDone(); } // for tests; what was read arrives with the next events
    // Whether a photo's slow details are already read (read-ahead has reached it).
    bool isCached(const QString &compositeKey) const { return m_fetched.contains(compositeKey); }
    // Puts the subject's coordinates on the clipboard; false when it has none.
    bool copyCoordinates() const;

    // Formatting, public for tests.
    static QString gpsText(double lat, double lon);
    static QString offsetText(int tzOffsetSec);
    // The web and email addresses in a photo's text, at most kLinks: {label, url}. Only http, https and mailto, and
    // the label is all of where it leads.
    static constexpr int kLinks = 3;
    static QVariantList linksIn(const QString &text);

signals:
    void openChanged();
    void detailsChanged();
    void fileOpenChanged();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Fetched {
        bool full = false; // more than the viewer's header needs
        bool partial = false; // the index couldn't be read just then: to read again the next time
        bool hadThumbnail = false;
        QString town;        // to look for other years in
        QVariantMap details; // all there is of it
    };

    static QVariantMap immediateDetails(const LightAsset &a);
    Fetched fetch(const LightAsset &a, Library library, bool full, quint64 generation); // worker thread
    QString placeAt(double latitude, double longitude) const;                            // worker thread
    QVariantList townsAround(double latitude, double longitude) const;                   // worker thread
    bool hasRead(const QString &key) const; // as much as is asked for now
    void request(const LightAsset &a, int priority);
    LightAsset m_subject; // the single photo shown, to read again when its thumbnail arrives
    std::optional<Fetched> m_shown; // what was read of it, also after it left the cache
    void onFetched(const QString &key, const Fetched &f);
    void cachePut(const QString &key, const Fetched &f);
    void publishSubject();
    void requestYears();
    void stopYears();
    void publish(QVariantMap details);
    void persistOpen();

    InfoReader m_reader; // the worker's
    std::atomic<bool> m_forgetPeople{false}; // before its next read
    SettingsStore *m_settings; // remembers whether the drawer is open
    Library m_library = Library::Both;
    std::atomic<Basemap *> m_basemap{nullptr};
    QThreadPool m_pool;

    std::atomic<bool> m_open{false}; // read by the worker
    bool m_fileOpen = false;
    QVariantMap m_details;
    QString m_subjectKey;             // single photo shown, or empty
    size_t m_selectionHash = 0;       // keys of the selection summarised, or 0
    size_t m_summarisedHash = 0;      // the same, also after forget()
    int m_selectionFirstDay = 0;      // earliest local_day in the multi-selection, or 0
    int m_selectionLastDay = 0;       // latest local_day in the multi-selection
    std::atomic<quint64> m_selectionGeneration{0}; // drops stale results (read by the worker)
    QHash<QString, Fetched> m_fetched; // LRU by m_fetchOrder
    QStringList m_fetchOrder;
    QSet<QString> m_inFlight;
    std::atomic<quint64> m_fetchGeneration{0}; // drops reads asked for before forget() (read by the worker)
    std::atomic<quint64> m_shownGeneration{0}; // drops reads still queued for a photo no longer shown (read by the worker)
    std::function<int(const QString &, const QString &)> m_albumCount;
    QHash<QString, InfoReader::Years> m_years; // by town
    QString m_yearsAsked;                      // the town whose years are being read, or empty
    std::atomic<quint64> m_yearsGeneration{0}; // drops those of a town no longer shown (read by the worker)

    int m_peekHoldMs = kPeekHoldMs;
    qint64 m_keyDownAtMs = -1;
    bool m_openBeforeKey = false;
};

} // namespace chitra
