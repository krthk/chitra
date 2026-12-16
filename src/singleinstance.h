// One Chitra per catalog: the first process owns a session-bus name, a later
// launch hands its arguments over and exits (F0.5).
//
// The service speaks the freedesktop.org Application interface (Activate / Open),
// so file managers and launchers can call it directly, and the CLI (#18) and the
// file-manager entry (#238) only add senders and listeners on top of this.

#pragma once

#include <QObject>
#include <QStringList>
#include <QVariantMap>

namespace chitra {

class SingleInstance : public QObject {
    Q_OBJECT
public:
    // The account's own catalog (~/.local/share/chitra of the login's home) gets the
    // plain name org.chitra.Chitra, so a file manager can activate Chitra by name
    // (#238). Any other data directory (a sandboxed XDG_DATA_HOME or HOME, a bench,
    // a test) gets a name scoped to it, so it never reaches the installed app, and
    // the installed app never loses its name.
    static QString serviceName();

    ~SingleInstance() override;

    // Becomes the running instance. False when another process already holds the
    // name. With no session bus at all it succeeds without registering, so the app
    // still starts (and forward() then has nobody to talk to).
    bool claim();

    // Hands `uris` (empty: just bring the window forward) and the activation token
    // to the running instance, and returns true once it has accepted them.
    // `token` is typically XDG_ACTIVATION_TOKEN. Blocking: call before the window exists.
    static bool forward(const QStringList &uris, const QString &token);

    // Called by the bus adaptor.
    void handleActivate(const QVariantMap &platformData);
    void handleOpen(const QStringList &uris, const QVariantMap &platformData);

private:
    bool m_claimed = false;

signals:
    // The user launched Chitra again: bring the window forward.
    void activateRequested(const QString &activationToken);
    // The user launched Chitra again with files or URLs.
    void openRequested(const QStringList &uris, const QString &activationToken);
};

// The positional arguments of a launch as URIs: existing paths become file:// URLs
// (absolute, so they mean the same in the running instance), URLs pass through,
// flags and anything else are dropped.
QStringList urisFromArguments(const QStringList &args, const QString &workingDir);

// Platform data of the freedesktop Application interface carries the token under this key.
QString activationTokenFrom(const QVariantMap &platformData);

} // namespace chitra
