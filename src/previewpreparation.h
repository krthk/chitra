// Bounded, event-driven preparation of persistent previews. Network stays in ICloudSource.
#pragma once

#include <QHash>
#include <QObject>
#include <QThreadPool>
#include <atomic>

#include "types.h"

namespace chitra {

class PreviewPreparation : public QObject {
    Q_OBJECT
public:
    PreviewPreparation(const QString &dbPath, const QString &cacheRoot, QObject *parent = nullptr);
    ~PreviewPreparation() override;
    void setEnabled(bool enabled);
    bool isEnabled() const { return m_enabled; }
    void refresh();
    void offline();
    void assetReady(const QString &sourceId, const QString &assetId, CacheTier tier, const QString &path);
    void assetFailed(const QString &sourceId, const QString &assetId, CacheTier tier);
    void cancelled(const QStringList &assetIds);

signals:
    void thumbnailsNeeded(const QString &sourceId, const QStringList &assetIds);
    void previewReady(const QString &compositeKey);
    void finished();
    void error(const QString &message);

private:
    struct Item { QString sourceId; QString assetId; QString cacheKey; };
    void advance();
    QString m_dbPath;
    QString m_cacheRoot;
    QThreadPool m_pool;
    std::atomic<bool> m_stopping{false};
    QHash<QString, Item> m_pending;
    qint64 m_afterRowid = 0;
    qint64 m_passRevision = 0;    // CatalogDb::revision() this pass started at
    qint64 m_preparedRevision = 0; // the last at which a whole pass had nothing to ask for, 0: none. A photo
                                   // iCloud has no picture of may lack its preview: one comes with a sync.
    bool m_foundWork = false;     // this pass asked or failed, so the next one has to look again
    int m_jobs = 0;
    bool m_enabled = false;
    bool m_active = false;
    bool m_scanBusy = false;
    bool m_exhausted = false;
    bool m_refreshAgain = false;
};

} // namespace chitra
