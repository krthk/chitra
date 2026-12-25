// Add to Album (#573): puts the photos the user chose in Chitra in one of their albums, or in a
// new one, and makes empty albums. Nothing is written to iCloud before addTo() or create(),
// which only a row and the Create button of AlbumPickerSheet.qml lead to; each then writes once
// (AlbumWrite). See docs/architecture.md, "Adding to albums".

#pragma once

#include <QObject>
#include <QStringList>
#include <QVariant>

#include <functional>

#include "albumwrite.h"
#include "catalogdb.h"

class QThreadPool;

namespace chitra {

class ICloudSource;

class AlbumPicker : public QObject {
    Q_OBJECT
    // The photos are being looked up; the sheet comes next.
    Q_PROPERTY(bool checking READ checking NOTIFY changed)
    // The sheet is up, waiting for addTo(), create() or cancel().
    Q_PROPERTY(bool asking READ asking NOTIFY changed)
    // How many photos would be added; none when it only makes an album.
    Q_PROPERTY(int count READ count NOTIFY changed)
    // How many of the chosen photos can't be added.
    Q_PROPERTY(int leftOut READ leftOut NOTIFY changed)
    // The albums to choose from, as they were when the sheet opened, so that no row moves under
    // the pointer: {albumId, title, itemCount, coverKey, coverUrl}.
    Q_PROPERTY(QVariantList albums READ albums NOTIFY changed)
    // Why nothing can be added right now, or "" when it can.
    Q_PROPERTY(QString blocked READ blocked NOTIFY blockedChanged)
public:
    struct Target {
        QStringList ids; // photos of the iCloud library, in order
        int leftOut = 0; // chosen too, but not such photos
    };
    struct Hooks {
        std::function<bool()> canAlbums;  // the sidecar's canAlbums, right now
        std::function<bool()> connecting; // under way, so canAlbums may still turn on
        std::function<bool()> busy;       // an album another program proposed is asked about or written
        std::function<Target()> target;   // what to add, right now; no ids when nothing can be
        std::function<QVariantList()> albums;
        std::function<void(const QString &)> notice;
        std::function<void(const QString &)> error;
        std::function<void()> makingEmpty;                     // an album without photos is being created
        std::function<void(const QString &albumId)> madeEmpty; // and here it is
    };

    AlbumPicker(QThreadPool *pool, CatalogDb *db, ICloudSource *source, Hooks hooks, QObject *parent = nullptr);

    bool idle() const { return m_state == State::Idle; }
    bool checking() const { return m_state == State::Checking; }
    bool asking() const { return m_state == State::Asking; }
    int count() const { return int(m_ids.size()); }
    int leftOut() const { return m_leftOut; }
    QVariantList albums() const { return m_albums; }
    QString blocked() const;

    // As AlbumProposal's.
    void connectionChanged();

    // Photos dropped on a sidebar album (#574): the choice is made, so there is no sheet. The
    // caller has seen that there are photos and that the album takes them.
    bool addDropped(const QString &albumId, const Target &target);

    // Asks where to put the photos chosen right now. What is added is what was chosen here,
    // whatever is selected later.
    Q_INVOKABLE void open();
    // Asks for the name of an empty album.
    Q_INVOKABLE void openNew();
    Q_INVOKABLE void addTo(const QString &albumId);
    Q_INVOKABLE void create(const QString &title);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE bool titleOk(const QString &title) const;

signals:
    void changed();
    void blockedChanged();

private:
    enum class State { Idle, Checking, Asking, Writing };

    bool refused();
    bool stillAdding();
    void lookUp(const QStringList &ids);
    void checked(const QVector<CatalogDb::AlbumCandidate> &candidates);
    void sent(const QString &title, bool creating, const QString &notice);
    void written(const AlbumWrite::Result &result);
    void reset();
    bool unreachable() const { return !m_hooks.canAlbums() && !m_hooks.connecting(); }
    QString notConnected() const;

    QThreadPool *m_pool;
    CatalogDb *m_db;
    Hooks m_hooks;
    AlbumWrite m_write;

    State m_state = State::Idle;
    int m_generation = 0; // of the open() a catalog check belongs to
    QStringList m_ids;
    int m_leftOut = 0;
    QVariantList m_albums;
    QString m_title; // of the album being written to
    QString m_dropAlbum; // the photos were dropped on it
    bool m_creating = false;
};

} // namespace chitra
