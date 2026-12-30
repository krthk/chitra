// Coordinates the Export dialog (ExportSheet.qml): gathers targets (viewer photo, grid selection,
// focused photo, or sidebar album), persists last-used format/privacy options in settings.ini,
// and hands confirmed exports to Backend's file picker and conversion pipeline.

#pragma once

#include <QObject>
#include <QString>
#include <QVector>

#include <functional>

#include "imageexporter.h"
#include "types.h"

class QThreadPool;

namespace chitra {

class CatalogDb;
class SettingsStore;

class ExportController : public QObject {
    Q_OBJECT
    Q_PROPERTY(bool asking READ asking NOTIFY changed)
    Q_PROPERTY(bool loading READ loading NOTIFY changed)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY changed)
    Q_PROPERTY(int photoCount READ photoCount NOTIFY changed)
    Q_PROPERTY(int videoCount READ videoCount NOTIFY changed)
    Q_PROPERTY(QString singleFilename READ singleFilename NOTIFY changed)
    Q_PROPERTY(QString albumTitle READ albumTitle NOTIFY changed)
    Q_PROPERTY(bool hasOnlyVideos READ hasOnlyVideos NOTIFY changed)
    Q_PROPERTY(bool canExport READ canExport NOTIFY optionsChanged)

    Q_PROPERTY(QString format READ format WRITE setFormat NOTIFY optionsChanged)
    Q_PROPERTY(int jpegQuality READ jpegQuality WRITE setJpegQuality NOTIFY optionsChanged)
    Q_PROPERTY(int maxEdgePx READ maxEdgePx WRITE setMaxEdgePx NOTIFY optionsChanged)
    Q_PROPERTY(QString pdfPageSize READ pdfPageSize WRITE setPdfPageSize NOTIFY optionsChanged)
    Q_PROPERTY(bool combinePdf READ combinePdf WRITE setCombinePdf NOTIFY optionsChanged)
    Q_PROPERTY(bool includeMetadata READ includeMetadata WRITE setIncludeMetadata NOTIFY optionsChanged)
    Q_PROPERTY(bool includeLocation READ includeLocation WRITE setIncludeLocation NOTIFY optionsChanged)
    Q_PROPERTY(QString standardPdfPage READ standardPdfPage CONSTANT)

public:
    struct TargetBundle {
        QVector<LightAsset> assets;
        QString albumTitle; // non-empty when exporting an album or while viewing an album
    };

    struct Hooks {
        std::function<TargetBundle()> currentOrSelected;
        std::function<bool()> viewerOpen; // then the above is its photo
        std::function<Library()> effectiveLibrary;
        std::function<void(const QVector<LightAsset> &assets, const exporting::Options &options,
                           const QString &albumTitle)> startWithPicker;
        std::function<void(const QString &)> notice;
        std::function<void(const QString &)> error;
        std::function<QString(int)> skippedUploads; // the notice for this many files left out
    };

    ExportController(QThreadPool *pool, CatalogDb *db, SettingsStore *settings, Hooks hooks,
                     QObject *parent = nullptr);

    bool asking() const { return m_asking; }
    bool loading() const { return m_loading; }
    int totalCount() const { return int(m_targets.size()); }
    int photoCount() const { return m_photoCount; }
    int videoCount() const { return m_videoCount; }
    QString singleFilename() const { return m_targets.size() == 1 ? m_targets.first().filename : QString(); }
    QString albumTitle() const { return m_albumTitle; }
    bool hasOnlyVideos() const { return m_photoCount == 0 && m_videoCount > 0; }
    bool canExport() const;

    QString format() const { return exporting::formatId(m_options.format); }
    void setFormat(const QString &id);

    int jpegQuality() const { return m_options.jpegQuality; }
    void setJpegQuality(int quality);

    int maxEdgePx() const { return m_options.maxEdgePx; }
    void setMaxEdgePx(int px);

    QString pdfPageSize() const { return exporting::pdfPageId(m_options.pdfPageSize); }
    void setPdfPageSize(const QString &id);

    bool combinePdf() const { return m_options.combinePdf; }
    void setCombinePdf(bool combine);

    bool includeMetadata() const { return m_options.includeMetadata; }
    void setIncludeMetadata(bool include);

    bool includeLocation() const { return m_options.includeLocation; }
    void setIncludeLocation(bool include);

    QString standardPdfPage() const { return exporting::pdfPageId(exporting::defaultStandardPdfPage()); }
    exporting::Options options() const { return m_options; }

    Q_INVOKABLE void openForCurrentOrSelected();
    Q_INVOKABLE void openForViewer();
    Q_INVOKABLE void openForAlbum(const QString &sourceId, const QString &albumId, const QString &albumTitle);
    Q_INVOKABLE void confirm();
    Q_INVOKABLE void cancel();

signals:
    void changed();
    void optionsChanged();

private:
    void openWithBundle(TargetBundle bundle);
    void close();
    template <typename T>
    void setOption(T &option, T value);
    void persistOptions();

    QThreadPool *m_pool;
    CatalogDb *m_db;
    SettingsStore *m_settings;
    Hooks m_hooks;

    bool m_asking = false;
    bool m_loading = false;
    int m_albumLoadGen = 0;
    QVector<LightAsset> m_targets;
    int m_photoCount = 0;
    int m_videoCount = 0;
    QString m_albumTitle;
    exporting::Options m_options;
    exporting::Format m_savedFormat = exporting::Format::Jpeg;
    bool m_forcedOriginalForVideo = false;
};

} // namespace chitra
