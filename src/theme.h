#pragma once

#include <QColor>
#include <QFileSystemWatcher>
#include <QHash>
#include <QLocalSocket>
#include <QObject>
#include <QProcess>
#include <QTimer>
#include <QVariantMap>

// Follows the Omarchy theme live: its whole palette, whether it is light or
// dark, and from Hyprland its window rounding as radius, whether it animates and the touchpad
// scroll_factor that scales every touchpad delta before Chitra sees it.
class Theme : public QObject {
    Q_OBJECT
    Q_PROPERTY(QColor accent READ accent NOTIFY changed)
    Q_PROPERTY(QColor accentForeground READ accentForeground NOTIFY changed)
    Q_PROPERTY(QColor background READ background NOTIFY changed)
    Q_PROPERTY(QColor foreground READ foreground NOTIFY changed)
    Q_PROPERTY(QVariantMap colors READ colors NOTIFY changed)
    Q_PROPERTY(bool light READ light NOTIFY changed)
    Q_PROPERTY(int radius READ radius NOTIFY changed)
    // The desktop's animations:enabled; on without Hyprland.
    Q_PROPERTY(bool animations READ animations NOTIFY changed)
    // 1 without Hyprland, or until it answers.
    Q_PROPERTY(qreal touchpadScrollFactor READ touchpadScrollFactor NOTIFY touchpadScrollFactorChanged)

public:
    // Tests pass a temp directory, a fake hyprctl, and their own event socket.
    explicit Theme(const QString &currentDirectory = {}, QObject *parent = nullptr, const QString &hyprctl = {},
                   const QString &hyprlandEvents = {});
    ~Theme() override;

    QColor accent() const { return color("accent"); }
    QColor accentForeground() const;
    QColor background() const { return color("background"); }
    QColor foreground() const { return color("foreground"); }
    // Built once per palette change, so QML reading theme.colors.<name> in every
    // binding gets a shared copy instead of a fresh map.
    QVariantMap colors() const { return m_colorMap; }
    bool light() const { return m_light; }
    int radius() const { return m_radius; }
    qreal touchpadScrollFactor() const { return m_touchpadScrollFactor; }
    bool animations() const { return m_animations; }

    struct Palette {
        QHash<QString, QColor> colors;
        bool light = false;
    };
    static Palette readThemeColors(const QString &path);

signals:
    void changed();
    // Its own signal: a scroll factor change must not re-evaluate every color binding.
    void touchpadScrollFactorChanged();

private:
    QColor color(const QString &key) const;
    void reload();
    void rebuildColorMap();
    void refreshHyprland();
    void readHyprland(const QByteArray &replies);

    QString m_directory;
    QHash<QString, QColor> m_colors;
    QVariantMap m_colorMap;
    bool m_light = false;
    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
    QString m_hyprctl;
    int m_radius = 0;
    qreal m_touchpadScrollFactor = 1;
    bool m_animations = true;
    bool m_hyprctlAgain = false;
    QProcess m_hyprctlProcess;
    QTimer m_hyprctlTimeout;
    QLocalSocket m_events;
    QTimer m_reconnect;
};
