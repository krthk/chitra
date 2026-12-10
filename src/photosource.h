// Abstract PhotoSource interface implemented by ICloudSource and LocalFolderSource.

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

#include "types.h"

namespace chitra {

class PhotoSource : public QObject {
    Q_OBJECT
public:
    explicit PhotoSource(QObject *parent = nullptr) : QObject(parent) {}
    ~PhotoSource() override = default;

    virtual QString sourceId() const = 0;
    virtual QString kind() const = 0;
    virtual QString displayName() const = 0;

    virtual void refresh() = 0;
    virtual void requestAsset(const QString &assetId, CacheTier tier, bool highPriority) = 0;
    virtual void requestAssets(const QStringList &assetIds, CacheTier tier, bool highPriority) {
        for (const QString &id : assetIds)
            requestAsset(id, tier, highPriority);
    }
    virtual void cancelAssetRequests(const QStringList &assetIds, CacheTier tier) {
        Q_UNUSED(assetIds);
        Q_UNUSED(tier);
    }

signals:
    void catalogChanged();
    void assetReady(const QString &sourceId, const QString &assetId, chitra::CacheTier tier, const QString &localPath);
    void assetProgress(const QString &sourceId, const QString &assetId, chitra::CacheTier tier, qint64 receivedBytes, qint64 totalBytes);
    void assetFailed(const QString &sourceId, const QString &assetId, chitra::CacheTier tier, const QString &reason);
    void syncProgress(const QString &sourceId, int synced, int total, const QString &phase);
    void authRequired(const QString &state, const QString &hint);
    void errorOccurred(const QString &message);
};

} // namespace chitra
