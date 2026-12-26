// Info panel (F1.4): the details of the photo on screen, or a summary of a selection.
//
// What the in-RAM LightAsset holds (dates, size, flags) shows at once. Location, place name,
// albums and camera/exposure are read on one worker thread: two indexed SQLite lookups, the
// offline basemap's reverse geocoder and the EXIF in the cached thumbnail JPEG (Apple keeps
// camera and exposure tags in it). Results are kept in a small LRU and the neighbours of the
// subject are read ahead, so stepping through photos with the panel open never waits.
// Nothing runs while neither the panel nor the viewer shows anything.

#pragma once

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QThreadPool>
#include <QVariantMap>
#include <QVector>

#include <atomic>
#include <memory>

#include "catalogsnapshot.h"
#include "types.h"

namespace chitra {

class Basemap;
class CacheManager;
class CatalogDb;
class SettingsStore;

class InfoPanel : public QObject {
    Q_OBJECT
    // The drawer: toggled with the info button, I (tap) or held I (peek). Remembered in settings.ini.
    Q_PROPERTY(bool open READ isOpen WRITE setOpen NOTIFY openChanged)
    // Details of the current subject (keys documented in infopanel.cpp), or {} when there is none.
    Q_PROPERTY(QVariantMap details READ details NOTIFY detailsChanged)

public:
    // How long I must be held for its release to close the drawer again (a peek).
    static constexpr int kPeekHoldMs = 300;
    static constexpr int kCacheEntries = 64;

    InfoPanel(CatalogDb *db, CacheManager *cache, SettingsStore *settings, QObject *parent = nullptr);
    ~InfoPanel() override;

    bool isOpen() const { return m_open; }
    void setOpen(bool open);
    QVariantMap details() const { return m_details; }

    // The reverse geocoder lives in the map tile provider, which QML owns. Null detaches it
    // (and waits for any lookup using it).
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
    // The albums changed: what was read of every photo may name an album that is gone or renamed.
    void albumsChanged();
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
    // Whether a photo's slow details are already read (read-ahead has reached it).
    bool isCached(const QString &compositeKey) const { return m_fetched.contains(compositeKey); }
    // Puts the subject's coordinates on the clipboard; false when it has none.
    bool copyCoordinates() const;

    // Formatting, public for tests.
    static QString gpsText(double lat, double lon);
    static QString offsetText(int tzOffsetSec);

signals:
    void openChanged();
    void detailsChanged();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct Fetched {
        bool hadThumbnail = false;
        bool hasLocation = false;
        double latitude = 0;
        double longitude = 0;
        QString place;
        QStringList albums;
        QVariantMap exif;
    };

    static QVariantMap immediateDetails(const LightAsset &a);
    static void mergeFetched(QVariantMap &details, const Fetched &f);
    Fetched fetch(const LightAsset &a) const; // worker thread
    void request(const LightAsset &a);
    LightAsset m_subject; // the single photo shown, to read again when its thumbnail arrives
    void onFetched(const QString &key, const Fetched &f, quint64 generation);
    void cachePut(const QString &key, const Fetched &f);
    void publish(QVariantMap details);
    void persistOpen();

    CatalogDb *m_db;
    CacheManager *m_cache;
    SettingsStore *m_settings; // remembers whether the drawer is open
    std::atomic<Basemap *> m_basemap{nullptr};
    QThreadPool m_pool;

    bool m_open = false;
    QVariantMap m_details;
    QString m_subjectKey;             // single photo shown, or empty
    size_t m_selectionHash = 0;       // keys of the selection summarised, or 0
    int m_selectionFirstDay = 0;      // earliest local_day in the multi-selection, or 0
    int m_selectionLastDay = 0;       // latest local_day in the multi-selection
    std::atomic<quint64> m_selectionGeneration{0}; // drops stale results (read by the worker)
    QHash<QString, Fetched> m_fetched; // LRU by m_fetchOrder
    QStringList m_fetchOrder;
    QSet<QString> m_inFlight;
    std::atomic<quint64> m_fetchGeneration{0}; // drops reads asked for before albumsChanged() (read by the worker)

    int m_peekHoldMs = kPeekHoldMs;
    qint64 m_keyDownAtMs = -1;
    bool m_openBeforeKey = false;
};

} // namespace chitra
