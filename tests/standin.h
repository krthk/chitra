// The tests' stand-in chitra-sync scripts speak the sync protocol on stdin and stdout, as one
// client's connection; the app and the commands connect to the library's socket and run
// `chitra-sync start` when nobody listens there. tests/standin_server.py joins the two.

#pragma once

#include "source_dir.h"

#include <QFile>
#include <QString>

// What to use as chitra-sync for a stand-in script: a launcher written beside it, which puts the
// script behind the socket for `start` and runs it for everything else.
inline QString standIn(const QString &script) {
    const QString launcher = script + QStringLiteral(".standin");
    QFile file(launcher);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || file.write("#!/bin/sh\nexec python3 -I -S '" + sourcePath("tests/standin_server.py").toUtf8() + "' '" + QFile::encodeName(script)
                      + "' \"$@\"\n") < 0)
        return {};
    file.close();
    return file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner) ? launcher : QString();
}
