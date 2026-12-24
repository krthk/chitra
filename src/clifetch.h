// Where `chitra export` and the MCP server's `get` have files and links fetched from iCloud: by
// the running app, or, while none runs, by a chitra-sync of their own that lives for the one
// request (#500).

#pragma once

#include <QDBusServiceWatcher>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

#include "backend.h"
#include "catalogquery.h"

namespace chitra {
class ICloudSource;
}

namespace cli {

// Make one per request. Nothing starts before the first download or link, and what was started
// is gone when this is.
//
// One sidecar per library: chitra-sync itself waits until no other one serves the library
// (sync/src/chitra_sync/onlyone.py), so a second command queues behind the first. When the app
// starts meanwhile, its sidecar waits the same way, and this one makes room: it finishes what
// is being downloaded, stops, and has the app fetch the rest.
class Fetcher : public QObject {
    Q_OBJECT
public:
    explicit Fetcher(const chitra::Backend::Options &paths);
    ~Fetcher() override;

    // Ends one download: empty, or why it failed. Called from the event loop, never from download(),
    // and not once `owner` is gone: call forget() then.
    using Answer = std::function<void(const QString &error)>;
    void download(const chitra::query::CachedFile &file, chitra::CacheTier tier, QObject *owner, const Answer &answer);

    // iCloud's own download link to the photo's original: "url", "size" and, when known, "expires"
    // (Unix seconds), or "error" with the reason. The link is a key to the file for whoever has
    // it, for some minutes: never log it. *answered is false when nobody could be asked or
    // nobody answered, which can take minutes to find out and is no use asking again.
    QJsonObject link(const chitra::query::CachedFile &file, int timeoutSec, bool *answered);

    // Nobody waits any more for the downloads that haven't ended.
    void forget();

    // The file is part of the answer: the cache limit doesn't remove it during this request.
    void keep(const QString &path);

private:
    struct Request {
        chitra::query::CachedFile file;
        std::optional<chitra::CacheTier> tier; // none: a link
        QObject *owner; // of the call to the app
        std::function<void(const QJsonObject &)> answer; // "error", or the link, or nothing
        int linkId = 0;
    };
    // Resuming: the sidecar waits its turn or signs in. Leaving: only what is being fetched still is.
    enum class State { None, Resuming, Ready, Leaving, Failed };

    void request(const Request &request);
    void askApp(const Request &request);
    void start();
    void sendNext();
    void authChanged(const QString &state);
    void ended(const std::function<bool(const Request &)> &which, const QJsonObject &answer);
    void fail(const QString &reason);
    void makeRoom();
    void leave();
    void keepCacheLimit();

    chitra::Backend::Options m_paths;
    std::unique_ptr<QDBusServiceWatcher> m_app;
    std::unique_ptr<chitra::CatalogDb> m_db; // read only: chitra-sync records what it downloads
    std::unique_ptr<chitra::CacheManager> m_cache;
    std::unique_ptr<chitra::ICloudSource> m_source;
    State m_state = State::None;
    QString m_reason; // why nothing can be fetched, once it Failed
    QList<Request> m_waiting, m_sent;
    QTimer m_cacheLimit;
    QSet<QString> m_kept; // paths under the cache root
};

} // namespace cli
