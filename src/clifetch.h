// Where `chitra export`, `chitra index --fetch` and the MCP server's `get` have files and links
// fetched from iCloud: by the library's chitra-sync, whether or not the app uses it too (#500, #619).

#pragma once

#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <functional>
#include <memory>
#include <optional>

#include "backendoptions.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "catalogquery.h"

namespace chitra {
class ICloudSource;
}

namespace cli {

// Why the session is no use in this state (ICloudSource::authState()). Only the user can do something
// about most of them, in the app.
QString whyNoSession(const QString &authState);

// Make one per request. Nothing starts before the first download or link, and what was started
// is gone when this is.
//
// It is a guest of the one sidecar the library has (sync/src/chitra_sync/hub.py), which serves the
// app and other commands meanwhile. What the window waits for goes first.
class Fetcher : public QObject {
    Q_OBJECT
public:
    // makeWay: the image index reads the display images once, so they leave a full cache before
    // anything the user opened.
    explicit Fetcher(const chitra::BackendOptions &paths, bool makeWay = false);
    ~Fetcher() override;

    // Ends one download: empty, or why it failed. Called from the event loop, never from
    // download(), and not after forget().
    using Answer = std::function<void(const QString &error)>;
    void download(const chitra::query::CachedFile &file, chitra::CacheTier tier, const Answer &answer);

    // iCloud's own download link to the photo's original: "url", "size" and, when known, "expires"
    // (Unix seconds), or "error" with the reason. The link is a key to the file for whoever has
    // it, for some minutes: never log it. *answered is false when nobody could be asked or
    // nobody answered, which can take minutes to find out and is no use asking again.
    QJsonObject link(const chitra::query::CachedFile &file, int timeoutSec, bool *answered);

    // Nobody waits any more for the downloads that haven't ended.
    void forget();

    // Why nothing can be fetched now, for any photo; empty while something may be.
    QString problem() const { return m_reason; }
    // That reason is where the library is stored, which neither a connection nor a sign-in changes.
    bool isNotShareable() const { return m_notShareable; }

    // The file is part of the answer: the cache limit doesn't remove it during this request.
    void keep(const QString &path);

private:
    struct Request {
        chitra::query::CachedFile file;
        std::optional<chitra::CacheTier> tier; // none: a link
        std::function<void(const QJsonObject &)> answer; // "error", or the link, or nothing
        int linkId = 0;
    };
    // Resuming: the sidecar starts or signs in.
    enum class State { None, Resuming, Ready, Failed };

    void request(const Request &request);
    void start();
    void sendWaiting();
    void authChanged(const QString &state);
    void ended(const std::function<bool(const Request &)> &which, const QJsonObject &answer);
    void sessionEnded();
    void fail(const QString &reason);
    void keepCacheLimit();

    chitra::BackendOptions m_paths;
    const bool m_makeWay;
    std::unique_ptr<chitra::CatalogDb> m_db; // read only: chitra-sync records what it downloads
    std::unique_ptr<chitra::CacheManager> m_cache;
    std::unique_ptr<chitra::ICloudSource> m_source;
    State m_state = State::None;
    QString m_reason; // once it Failed
    bool m_notShareable = false;
    QList<Request> m_waiting, m_sent;
    QTimer m_cacheLimit;
    QSet<QString> m_kept; // paths under the cache root
};

} // namespace cli
