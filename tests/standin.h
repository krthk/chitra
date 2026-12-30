// The tests' stand-in chitra-sync scripts speak the sync protocol on stdin and stdout, as one
// client's connection; the app and the commands connect to the library's socket and run
// `chitra-sync start` when nobody listens there. tests/standin_server.py joins the two.

#pragma once

#include "source_dir.h"

#include <QDir>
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

// A stand-in chitra-sync made of `body`, Python that has everything in tests/fake_sidecar.py. As it
// is, a signed-in sidecar that leaves every other command unanswered. Empty if it can't be written.
inline QString fakeSidecar(const QString &folder, const QByteArray &body = "serve()\n",
                           const QString &name = QStringLiteral("fake-sync")) {
    const QString script = QDir(folder).filePath(name);
    QFile file(script);
    const QByteArray start = "#!/usr/bin/env python3\nimport json, os, sys, threading, time\n"
                             "sys.path.insert(0, '" + sourcePath("tests").toUtf8() + "')\nfrom fake_sidecar import *\n";
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(start + body) < 0)
        return {};
    file.close();
    return file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner) ? standIn(script) : QString();
}
