// Abstract file/folder picker interface so tests can inject a fake and GUI uses xdg-desktop-portal.

#pragma once

#include <QObject>
#include <QString>
#include <QStringList>

namespace chitra {

class FilePicker : public QObject {
    Q_OBJECT
public:
    explicit FilePicker(QObject *parent = nullptr) : QObject(parent) {}
    ~FilePicker() override = default;

    virtual void pickDirectory(const QString &title) = 0;
    virtual void saveFile(const QString &title, const QString &suggestedName) = 0;
    // Several existing files; answers filesPicked.
    virtual void openFiles(const QString &title) = 0;

signals:
    void directoryPicked(const QString &path);
    void savePathPicked(const QString &path);
    void filesPicked(const QStringList &paths);
    void cancelled();
    void failed(const QString &message);
};

} // namespace chitra
