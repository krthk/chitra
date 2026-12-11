#include "cachelimit.h"

#include <QDir>
#include <QSettings>

namespace chitra::cachelimit {

namespace {
const QString kKey = QStringLiteral("cache/limit_gb");

QString settingsPath(const QString &dataDir) {
    return QDir(dataDir).filePath(QStringLiteral("settings.ini"));
}
} // namespace

bool diskGuardEnabled() {
    static const bool enabled = qEnvironmentVariable("CHITRA_CACHE_DISK_GUARD") != QLatin1String("0");
    return enabled;
}

std::optional<qint64> readFixedBytes(const QString &dataDir) {
    QSettings settings(settingsPath(dataDir), QSettings::IniFormat);
    bool ok = false;
    const double gb = settings.value(kKey).toDouble(&ok);
    if (!ok || !(gb > 0))
        return std::nullopt;
    return qint64(qMin(gb, double(kMaxFixedGb)) * double(kGiB));
}

void writeFixedGb(const QString &dataDir, int gb) {
    QSettings settings(settingsPath(dataDir), QSettings::IniFormat);
    if (gb <= 0)
        settings.remove(kKey);
    else
        settings.setValue(kKey, qMin(gb, kMaxFixedGb));
}

CacheLimit compute(std::optional<qint64> fixedBytes, qint64 diskTotal, qint64 diskFree, qint64 thumbBytes,
                   qint64 tier2Bytes, qint64 previewBytes) {
    previewBytes = qMax<qint64>(0, previewBytes);
    const qint64 ceiling = fixedBytes ? *fixedBytes
                           : diskTotal > 0 ? qMax(kFloorBytes, qint64(double(diskTotal) * kAutoDiskShare))
                                           : kUnknownDiskBytes;
    CacheLimit out;
    out.limitBytes = ceiling;
    if (diskTotal > 0 && diskFree >= 0) {
        const qint64 room = qMax<qint64>(0, thumbBytes) + qMax<qint64>(0, tier2Bytes) + previewBytes + diskFree
                            - qint64(double(diskTotal) * kReserveDiskShare);
        const qint64 guarded = qMax(kFloorBytes, room);
        if (guarded < ceiling) {
            out.limitBytes = guarded;
            out.lowDisk = true;
        }
    }
    out.thumbCapBytes = qMax<qint64>(0, qint64(double(out.limitBytes) * kThumbShare) - previewBytes);
    out.tier2BudgetBytes = qMax<qint64>(0, out.limitBytes - previewBytes
                                      - qMin(qMax<qint64>(0, thumbBytes), out.thumbCapBytes));
    return out;
}

} // namespace chitra::cachelimit
