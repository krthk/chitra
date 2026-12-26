// The town each photo is named by (#744): the city or town the info panel names it after
// (Basemap::nearestTownName, the city of nearestPlaceName), kept in the catalog's asset_towns so the
// search field can read the towns of the library as places without naming 300k photos each time.
// Derived data: the app fills it in the background and may empty it whenever the map changes.

#pragma once

#include <QObject>
#include <QString>
#include <QThreadPool>
#include <QTimer>

#include <atomic>
#include <functional>

namespace chitra {

class Basemap;

namespace townnames {

struct Pass {
    qint64 named = 0;   // photos named, with a town or none, in this pass
    qint64 removed = 0; // names of photos that are gone, or no longer have a location
    bool remapped = false; // another map: every name was dropped first
    bool stopped = false;
    QString error;
};

// Names each photo of the library that has a location and no name yet, or has moved since it was named;
// with `tidy`, first drops the names of photos that are gone or have no location now. A name is written
// only while its photo is still where it was named. In short transactions on a connection of its own,
// stopping between them once stopped() says so. Call off the GUI thread.
Pass fill(const QString &dbPath, Basemap &basemap, const std::function<bool()> &stopped, bool tidy = true);

} // namespace townnames

// Runs townnames::fill() on a thread of low priority, a while after it is asked to, one pass at a time.
class TownNames : public QObject {
    Q_OBJECT
public:
    explicit TownNames(const QString &dbPath, QObject *parent = nullptr);
    ~TownNames() override; // stops a pass and waits for it

    void consider(); // the catalog may have changed
    void forget();   // the library goes: a pass under way stops

    // For tests: how long it waits after being asked.
    void setDelay(int ms) { m_timer.setInterval(ms); }
    bool isIdle() const { return !m_running && !m_timer.isActive(); }

signals:
    void changed(); // towns were named, or names dropped
    void logged(const QString &line);

private:
    void run();

    QString m_dbPath;
    QTimer m_timer;
    bool m_running = false;
    bool m_again = false;
    bool m_tidied = false; // by a pass of this run
    std::atomic<int> m_generation{0};
    QThreadPool m_pool;
};

} // namespace chitra
