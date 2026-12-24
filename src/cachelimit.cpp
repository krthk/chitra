#include "cachelimit.h"

namespace chitra::cachelimit {

bool diskGuardEnabled() {
    static const bool enabled = qEnvironmentVariable("CHITRA_CACHE_DISK_GUARD") != QLatin1String("0");
    return enabled;
}

std::optional<qint64> fixedBytes(const QVariant &limitGb) {
    bool ok = false;
    const double gb = limitGb.toDouble(&ok);
    if (!ok || !(gb > 0))
        return std::nullopt;
    return qint64(qMin(gb, double(kMaxFixedGb)) * double(kGiB));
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

CacheLimit least(std::optional<qint64> fixedBytes) {
    return compute(qMin(kFloorBytes, fixedBytes.value_or(kFloorBytes)), 0, -1, 0, 0);
}

} // namespace chitra::cachelimit
