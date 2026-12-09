// Flattened virtualized row model for 50,000+ photos grouped by capture-local date.

#pragma once

#include <QAbstractListModel>
#include <QVariantList>
#include <QVariantMap>
#include <QVector>

#include "types.h"

namespace chitra {

class PhotoRowModel : public QAbstractListModel {
    Q_OBJECT
    Q_PROPERTY(int columns READ columns WRITE setColumns NOTIFY columnsChanged)
    Q_PROPERTY(int totalAssets READ totalAssets NOTIFY assetsChanged)
    Q_PROPERTY(QVariantList dateBuckets READ dateBuckets NOTIFY assetsChanged)
    Q_PROPERTY(qint64 newCutoffEpochMs READ newCutoffEpochMs WRITE setNewCutoffEpochMs NOTIFY assetsChanged)

public:
    enum Roles {
        IsHeaderRole = Qt::UserRole + 1,
        LocalDayRole,
        HeaderLabelRole,
        HeaderCountRole,
        RowStartIndexRole,
        RowTileCountRole,
        RowTilesRole,
    };

    struct GridRow {
        bool isHeader = false;
        int localDay = 0;
        QString headerLabel;
        int startIndex = 0;
        int count = 0;
    };

    explicit PhotoRowModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QHash<int, QByteArray> roleNames() const override;

    int columns() const { return m_columns; }
    void setColumns(int cols);

    int totalAssets() const { return m_items.size(); }
    QVariantList dateBuckets() const { return m_dateBuckets; }

    qint64 newCutoffEpochMs() const { return m_newCutoffEpochMs; }
    void setNewCutoffEpochMs(qint64 epochMs);

    void setAssets(QVector<LightAsset> assets);
    void reformatLabels();
    const QVector<LightAsset> &assets() const { return m_items; }

    // Notify QML that a specific asset's cached thumbnail just arrived so its tile reloads cleanly.
    void notifyAssetUpdated(const QString &sourceId, const QString &assetId);

    Q_INVOKABLE QVariantMap assetAt(int flatIndex) const;
    Q_INVOKABLE int rowForAssetIndex(int flatIndex) const;
    Q_INVOKABLE int firstRowForYearMonth(int year, int month) const;
    Q_INVOKABLE int assetIndexAt(int row, int col) const;

signals:
    void columnsChanged();
    void assetsChanged();

private:
    void rebuildRows();
    QString formatDayLabel(int localDay) const;
    QVariantMap lightAssetToMap(int flatIndex) const;

    QVector<LightAsset> m_items;
    QVector<GridRow> m_rows;
    QVector<int> m_assetToRow;
    QHash<QString, int> m_keyToAssetIndex;
    QHash<QString, int> m_assetRevision;
    QVariantList m_dateBuckets;
    int m_columns = 5;
    qint64 m_newCutoffEpochMs = 0;
};

} // namespace chitra
