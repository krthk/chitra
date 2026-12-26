// Theme watching follows Omacut (MIT, David Heinemeier Hansson).
#include "theme.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStyleHints>
#include <cmath>

namespace {

// Without Omarchy: dark and light fallback surfaces with clear surface hierarchy.
const QHash<QString, QColor> &fallbackColors(bool light) {
    static const QHash<QString, QColor> darkColors{
        {"accent", QColor("#FFD60A")},
        {"background", QColor("#0e0e10")},
        {"lighter_background", QColor("#18181d")},
        {"foreground", QColor("#e6e6e9")},
        {"selection", QColor("#3a3a40")},
        {"muted", QColor("#9a9aa0")},
        {"red", QColor("#f7768e")},
        {"green", QColor("#9ece6a")},
        {"yellow", QColor("#e0af68")},
        {"orange", QColor("#ff9e64")},
        {"blue", QColor("#7aa2f7")},
        {"magenta", QColor("#bb9af7")},
        {"cyan", QColor("#7dcfff")},
    };
    static const QHash<QString, QColor> lightColors{
        {"accent", QColor("#1d63dc")},
        {"background", QColor("#f6f6f8")},
        {"lighter_background", QColor("#ffffff")},
        {"foreground", QColor("#18181b")},
        {"selection", QColor("#dcdce2")},
        {"muted", QColor("#585862")},
        {"red", QColor("#c62828")},
        {"green", QColor("#2e7d32")},
        {"yellow", QColor("#b26a00")},
        {"orange", QColor("#d84315")},
        {"blue", QColor("#1565c0")},
        {"magenta", QColor("#7b1fa2")},
        {"cyan", QColor("#00838f")},
    };
    return light ? lightColors : darkColors;
}

bool isSystemPrefersLight() {
    if (auto *hints = QGuiApplication::styleHints())
        return hints->colorScheme() == Qt::ColorScheme::Light;
    return false;
}

bool isSharedUserRoot(const QString &path) {
    const QString clean = QDir::cleanPath(path);
    const QString home = QDir::cleanPath(QDir::homePath());
    const QString temp = QDir::cleanPath(QDir::tempPath());
    const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
    return clean == "/" || clean == "/tmp" || clean == "/var/tmp" || clean == "/var"
        || clean == "/home" || clean == "/run" || clean == temp
        || (!runtime.isEmpty() && clean == QDir::cleanPath(runtime))
        || clean == home || clean == home + "/.config"
        || clean == home + "/.local" || clean == home + "/.local/state";
}

// Older and hand-made themes name some colors differently. Each key takes the
// first of its other names the theme has, in the order omarchy-theme-color
// (Omarchy's full resolver) tries them.
const QList<QStringList> &aliases() {
    static const QList<QStringList> aliases{
        {"background", "bg", "color0"}, {"foreground", "fg", "color7"}, {"red", "color1"},
        {"green", "color2"}, {"yellow", "color3"}, {"blue", "color4"}, {"magenta", "color5", "purple"},
        {"cyan", "color6"}, {"muted", "color8", "dark_foreground"},
        {"selection", "selection_background", "color8", "background"}, {"orange", "yellow"},
    };
    return aliases;
}

double luminance(const QColor &c) {
    auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
    return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
}

double contrastRatio(const QColor &a, const QColor &b) {
    const double la = luminance(a);
    const double lb = luminance(b);
    return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

QColor blendColor(const QColor &a, const QColor &b, double weightA) {
    const double wb = 1.0 - weightA;
    return QColor::fromRgbF(
        a.redF() * weightA + b.redF() * wb,
        a.greenF() * weightA + b.greenF() * wb,
        a.blueF() * weightA + b.blueF() * wb);
}

// The foreground toned down towards the background: by 35% where that still
// reads, and by less on themes whose foreground is itself soft, as light ones
// often are.
QColor readableMuted(const QColor &fg, const QColor &bg) {
    for (int percent = 65; percent < 100; percent += 5) {
        const QColor muted = blendColor(fg, bg, percent / 100.0);
        if (contrastRatio(muted, bg) >= 4.5)
            return muted;
    }
    return fg;
}

} // namespace

Theme::Theme(const QString &directory, QObject *parent, const QString &hyprctl, const QString &hyprlandEvents)
    : QObject(parent),
      m_directory(directory.isEmpty() ? QDir::homePath() + "/.local/state/omarchy/current" : directory) {
    m_debounce.setSingleShot(true);
    m_debounce.setInterval(80);
    // Don't restart an armed timer: continuous churn in a watched parent directory
    // must not starve reload() indefinitely (#515).
    const auto scheduleReload = [this] {
        if (!m_debounce.isActive())
            m_debounce.start();
    };
    connect(&m_watcher, &QFileSystemWatcher::directoryChanged, this, scheduleReload);
    connect(&m_watcher, &QFileSystemWatcher::fileChanged, this, scheduleReload);
    connect(&m_debounce, &QTimer::timeout, this, &Theme::reload);

    // Corners follow Hyprland's effective rounding, which themes and personal
    // overrides can both set, so ask hyprctl rather than reading its config.
    // Without Hyprland the corners stay sharp, like Omarchy's default. The same
    // query reads the touchpad scroll_factor (Omarchy sets 0.4), which WheelScroller
    // needs to give touchpads the same feel on every desktop.
    const bool hyprland = directory.isEmpty() && !qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE");
    m_hyprctl = !hyprctl.isEmpty() ? hyprctl : hyprland ? QStandardPaths::findExecutable("hyprctl") : QString();
    m_hyprctlTimeout.setSingleShot(true);
    // Async QProcess hang guard: generous enough that a slow spawn under load never drops a reload.
    m_hyprctlTimeout.setInterval(5000);
    connect(&m_hyprctlTimeout, &QTimer::timeout, &m_hyprctlProcess, &QProcess::kill);
    connect(&m_hyprctlProcess, &QProcess::errorOccurred, this, [this] { m_hyprctlTimeout.stop(); });
    connect(&m_hyprctlProcess, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        m_hyprctlTimeout.stop();
        if (code == 0 && status == QProcess::NormalExit)
            readHyprland(m_hyprctlProcess.readAllStandardOutput());
        if (m_hyprctlAgain) {
            m_hyprctlAgain = false;
            refreshHyprland();
        }
    });

    // Hyprland announces a reload on its event socket once the new values are
    // in effect (a theme switch, the user's own config), so ask again then
    // rather than polling.
    const QString events = !hyprlandEvents.isEmpty() ? hyprlandEvents
                         : hyprland ? qEnvironmentVariable("XDG_RUNTIME_DIR") + "/hypr/"
                                          + qEnvironmentVariable("HYPRLAND_INSTANCE_SIGNATURE") + "/.socket2.sock"
                                    : QString();
    connect(&m_events, &QLocalSocket::readyRead, this, [this] {
        while (m_events.canReadLine())
            if (m_events.readLine().startsWith("configreloaded>>"))
                refreshHyprland();
    });
    // Asked again on every connection, since a reload may have come between.
    connect(&m_events, &QLocalSocket::connected, this, [this] {
        m_reconnect.setInterval(1000);
        refreshHyprland();
    });
    // A socket that can't be reached or drops is tried again, less often each time.
    m_reconnect.setSingleShot(true);
    m_reconnect.setInterval(1000);
    connect(&m_events, &QLocalSocket::disconnected, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_events, &QLocalSocket::errorOccurred, &m_reconnect, qOverload<>(&QTimer::start));
    connect(&m_reconnect, &QTimer::timeout, this, [this, events] {
        m_reconnect.setInterval(std::min(m_reconnect.interval() * 2, 60000));
        m_events.abort();
        m_events.connectToServer(events, QIODevice::ReadOnly);
    });
    if (!events.isEmpty())
        m_events.connectToServer(events, QIODevice::ReadOnly);
    if (auto *hints = QGuiApplication::styleHints()) {
        connect(hints, &QStyleHints::colorSchemeChanged, this, &Theme::reload);
        // Controls take their hover default from the desktop's Qt theme, and a bare compositor
        // has none: tooltips and hover highlights then never showed (#498).
        hints->setUseHoverEffects(true);
    }
    refreshHyprland();
    reload();
}

Theme::~Theme() {
    // Nothing reconnects or asks again while the members go.
    m_events.disconnect();
    m_hyprctlProcess.disconnect();
    if (m_hyprctlProcess.state() != QProcess::NotRunning) {
        m_hyprctlProcess.kill();
        m_hyprctlProcess.waitForFinished(1000);
    }
}

void Theme::refreshHyprland() {
    if (m_hyprctl.isEmpty())
        return;
    // A query still running may have read the values from before the reload.
    if (m_hyprctlProcess.state() != QProcess::NotRunning) {
        m_hyprctlAgain = true;
        return;
    }
    // One process for all options: a batch answers each in order, as JSON
    // objects separated by blank lines ("no such option" for one it lacks).
    m_hyprctlProcess.start(m_hyprctl, {"--batch", "j/getoption decoration:rounding;"
                                                  "j/getoption input:touchpad:scroll_factor;"
                                                  "j/getoption animations:enabled"});
    m_hyprctlTimeout.start();
}

// Anything unreadable leaves the value as it was: a failed query after a reload
// must not undo the scroll compensation mid-session.
void Theme::readHyprland(const QByteArray &replies) {
    static const QRegularExpression blankLine(QStringLiteral("\\n\\s*\\n"));
    for (const QString &reply : QString::fromUtf8(replies).split(blankLine, Qt::SkipEmptyParts)) {
        const QJsonObject option = QJsonDocument::fromJson(reply.toUtf8()).object();
        const QString name = option.value("option").toString();
        if (name == "decoration:rounding") {
            const int radius = option.value("int").toInt(-1);
            if (radius >= 0 && radius != m_radius) {
                m_radius = radius;
                emit changed();
            }
        } else if (name == "animations:enabled") {
            // A bool, or 0 and 1 from an older Hyprland.
            const QJsonValue value = option.contains("bool") ? option.value("bool") : option.value("int");
            const int enabled = value.isBool() ? int(value.toBool()) : value.toInt(-1);
            if (enabled >= 0 && bool(enabled) != m_animations) {
                m_animations = enabled;
                emit changed();
            }
        } else if (name == "input:touchpad:scroll_factor") {
            const double factor = option.value("float").toDouble(-1);
            if (std::isfinite(factor) && factor > 0 && factor != m_touchpadScrollFactor) {
                m_touchpadScrollFactor = factor;
                emit touchpadScrollFactorChanged();
            }
        }
    }
}

// Every `key = "#rrggbb"` in a colors.toml, quoted or bare, with or without a
// trailing comment, and whether the theme is light: its `mode`, a light.mode
// file beside it, or failing both a light background, as Omarchy decides it.
Theme::Palette Theme::readThemeColors(const QString &path) {
    Palette palette;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return palette;
    static const QRegularExpression entry(R"re(^\s*([a-z0-9_]+)\s*=\s*(["']?)(#[0-9a-fA-F]{6}|light|dark)\2\s*(#.*)?$)re");
    QHash<QString, QString> modes;
    while (!file.atEnd()) {
        const auto match = entry.match(QString::fromUtf8(file.readLine()).trimmed());
        if (!match.hasMatch())
            continue;
        const QString key = match.captured(1), value = match.captured(3);
        if (value.startsWith('#'))
            palette.colors.insert(key, QColor(value));
        else
            modes.insert(key, value);
    }
    for (const QStringList &names : aliases())
        for (const QString &name : names.mid(1))
            if (!palette.colors.contains(names.first()) && palette.colors.contains(name))
                palette.colors.insert(names.first(), palette.colors.value(name));

    QString mode = modes.value("mode", modes.value("theme_type"));
    if (mode.isEmpty() && QFileInfo::exists(QFileInfo(path).absolutePath() + "/light.mode"))
        mode = "light";
    if (mode.isEmpty() && palette.colors.contains("background")) {
        const QColor background = palette.colors.value("background");
        mode = background.red() + background.green() + background.blue() > 382 ? "light" : "dark";
    }
    palette.light = mode == "light";

    // Muted is Chitra's secondary text color, but themes use it for anything
    // from comments to borders (Omarchy's light themes set a pale grey, and
    // terminal themes alias color8), so one that is missing or below WCAG AA
    // against the background is replaced by a blend of the two.
    if (palette.colors.contains("background") && palette.colors.contains("foreground")) {
        const QColor bg = palette.colors.value("background");
        if (!palette.colors.contains("muted") || contrastRatio(palette.colors.value("muted"), bg) < 4.5)
            palette.colors.insert("muted", readableMuted(palette.colors.value("foreground"), bg));
    }
    return palette;
}

QColor Theme::color(const QString &key) const {
    if (const auto it = m_colors.constFind(key); it != m_colors.constEnd())
        return *it;
    const auto &fb = fallbackColors(m_light);
    return fb.value(key, fb.value("foreground"));
}

void Theme::rebuildColorMap() {
    QVariantMap colors;
    const auto &fb = fallbackColors(m_light);
    for (auto it = fb.begin(); it != fb.end(); ++it)
        colors.insert(it.key(), it.value());
    for (auto it = m_colors.begin(); it != m_colors.end(); ++it)
        colors.insert(it.key(), it.value());
    m_colorMap = colors;
}

// Black or white, whichever reads on the accent (WCAG relative luminance).
QColor Theme::accentForeground() const {
    return luminance(accent()) > .179 ? QColor("black") : QColor("white");
}

void Theme::reload() {
    const auto paths = m_watcher.files() + m_watcher.directories();
    if (!paths.isEmpty())
        m_watcher.removePaths(paths);

    // A theme switch replaces symlinks and files, so watch the parents too and
    // re-arm after every change. Avoid watching shared roots (~/.local/state, ~/.config,
    // $HOME) on non-Omarchy desktops so unrelated app writes never wake the app.
    QString ancestor = m_directory;
    while (!QFileInfo::exists(ancestor) && ancestor != "/")
        ancestor = QFileInfo(ancestor).absolutePath();
    QStringList candidates{ancestor, QFileInfo(ancestor).absolutePath(), m_directory,
                           m_directory + "/theme", m_directory + "/theme/colors.toml"};
    candidates.removeDuplicates();
    for (const auto &path : candidates)
        if (QFileInfo::exists(path) && !isSharedUserRoot(path))
            m_watcher.addPath(path);

    const Palette palette = readThemeColors(m_directory + "/theme/colors.toml");
    const bool light = palette.colors.isEmpty() ? isSystemPrefersLight() : palette.light;
    if (palette.colors != m_colors || light != m_light || m_colorMap.isEmpty()) {
        const bool paletteChanged = palette.colors != m_colors || light != m_light;
        m_colors = palette.colors;
        m_light = light;
        rebuildColorMap();
        if (paletteChanged)
            emit changed();
    }
}
