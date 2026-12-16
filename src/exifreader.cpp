#include "exifreader.h"

#include <QFile>

#include <cmath>
#include <cstring>

namespace chitra {

namespace {

// APP1 sits right after SOI (and maybe JFIF APP0); 128 KB covers it with room to spare.
constexpr qint64 kReadLimit = 128 * 1024;

enum Tag : quint16 {
    TagMake = 0x010F,
    TagModel = 0x0110,
    TagExifIfd = 0x8769,
    TagExposureTime = 0x829A,
    TagFNumber = 0x829D,
    TagIso = 0x8827,
    TagExposureBias = 0x9204,
    TagFocalLength = 0x920A,
    TagFocalLength35mm = 0xA405,
    TagLensModel = 0xA434,
    TagDateTimeOriginal = 0x9003,
    TagOffsetTimeOriginal = 0x9011,
};

enum Type : quint16 { TypeShort = 3, TypeLong = 4, TypeRational = 5, TypeAscii = 2, TypeSRational = 10 };

class Tiff {
public:
    explicit Tiff(QByteArray bytes) : m_d(std::move(bytes)) {
        if (m_d.size() < 8)
            return;
        if (m_d.startsWith(QByteArray("II*\0", 4)))
            m_le = true;
        else if (m_d.startsWith(QByteArray("MM\0*", 4)))
            m_le = false;
        else
            return;
        m_ok = true;
    }

    bool ok() const { return m_ok; }
    quint32 firstIfd() const { return u32(4); }

    bool has(quint32 off, quint32 len) const { return quint64(off) + len <= quint64(m_d.size()); }
    quint16 u16(quint32 off) const {
        if (!has(off, 2))
            return 0;
        const auto *p = reinterpret_cast<const uchar *>(m_d.constData()) + off;
        return m_le ? quint16(p[0] | p[1] << 8) : quint16(p[0] << 8 | p[1]);
    }
    quint32 u32(quint32 off) const {
        if (!has(off, 4))
            return 0;
        const auto *p = reinterpret_cast<const uchar *>(m_d.constData()) + off;
        return m_le ? quint32(p[0]) | quint32(p[1]) << 8 | quint32(p[2]) << 16 | quint32(p[3]) << 24
                    : quint32(p[0]) << 24 | quint32(p[1]) << 16 | quint32(p[2]) << 8 | quint32(p[3]);
    }

    // One IFD entry at `entry`.
    QString ascii(quint32 entry) const {
        const quint32 count = u32(entry + 4);
        if (count == 0 || count > 256)
            return {};
        const quint32 off = count <= 4 ? entry + 8 : u32(entry + 8);
        if (!has(off, count))
            return {};
        QByteArray s = m_d.mid(int(off), int(count));
        const int nul = s.indexOf('\0');
        if (nul >= 0)
            s.truncate(nul);
        return QString::fromUtf8(s).trimmed();
    }
    double number(quint32 entry) const {
        const quint16 type = u16(entry + 2);
        switch (type) {
        case TypeShort:
            return u16(entry + 8);
        case TypeLong:
            return u32(entry + 8);
        case TypeRational:
        case TypeSRational: {
            const quint32 off = u32(entry + 8);
            if (!has(off, 8))
                return 0;
            const double num = type == TypeSRational ? double(qint32(u32(off))) : double(u32(off));
            const double den = type == TypeSRational ? double(qint32(u32(off + 4))) : double(u32(off + 4));
            return den != 0 ? num / den : 0;
        }
        default:
            return 0;
        }
    }

private:
    QByteArray m_d;
    bool m_le = true;
    bool m_ok = false;
};

void readIfd(const Tiff &t, quint32 ifd, ExifInfo &out, int depth) {
    if (depth > 2 || !t.has(ifd, 2))
        return;
    const quint16 n = t.u16(ifd);
    for (quint32 i = 0; i < n && i < 512; ++i) {
        const quint32 e = ifd + 2 + i * 12;
        if (!t.has(e, 12))
            return;
        switch (t.u16(e)) {
        case TagMake: out.make = t.ascii(e); break;
        case TagModel: out.model = t.ascii(e); break;
        case TagLensModel: out.lensModel = t.ascii(e); break;
        case TagDateTimeOriginal: out.dateTimeOriginal = t.ascii(e); break;
        case TagOffsetTimeOriginal: out.offsetTimeOriginal = t.ascii(e); break;
        case TagExposureTime: out.exposureTime = t.number(e); break;
        case TagFNumber: out.fNumber = t.number(e); break;
        case TagIso: out.iso = int(t.number(e)); break;
        case TagExposureBias:
            out.exposureBias = t.number(e);
            out.hasExposureBias = t.has(t.u32(e + 8), 8);
            break;
        case TagFocalLength: out.focalLength = t.number(e); break;
        case TagFocalLength35mm: out.focalLength35mm = int(t.number(e)); break;
        case TagExifIfd: readIfd(t, t.u32(e + 8), out, depth + 1); break;
        default: break;
        }
    }
}

// "1.78", "2", "2.8": at most two decimals, no trailing zeros.
QString shortNumber(double v) {
    QString s = QString::number(v, 'f', 2);
    while (s.contains(QLatin1Char('.')) && (s.endsWith(QLatin1Char('0')) || s.endsWith(QLatin1Char('.'))))
        s.chop(1);
    return s;
}

} // namespace

QString ExifInfo::cameraName() const {
    if (model.isEmpty())
        return make;
    if (make.isEmpty() || model.startsWith(make.section(QLatin1Char(' '), 0, 0), Qt::CaseInsensitive))
        return model;
    return make + QLatin1Char(' ') + model;
}

QString ExifInfo::lensName() const {
    QString lens = lensModel;
    if (!model.isEmpty() && lens.startsWith(model, Qt::CaseInsensitive))
        lens = lens.mid(model.size()).trimmed();
    if (!lens.isEmpty())
        lens[0] = lens[0].toUpper();
    return lens;
}

QString ExifInfo::apertureText() const {
    return fNumber > 0 ? QStringLiteral("ƒ") + shortNumber(fNumber) : QString();
}

QString ExifInfo::shutterText() const {
    if (exposureTime <= 0)
        return {};
    if (exposureTime < 0.95)
        return QStringLiteral("1/%1 s").arg(qRound(1.0 / exposureTime));
    return shortNumber(exposureTime) + QStringLiteral(" s");
}

QString ExifInfo::isoText() const {
    return iso > 0 ? QStringLiteral("ISO %1").arg(iso) : QString();
}

QString ExifInfo::focalText() const {
    if (focalLength35mm > 0)
        return QStringLiteral("%1 mm").arg(focalLength35mm);
    return focalLength > 0 ? shortNumber(focalLength) + QStringLiteral(" mm") : QString();
}

QString ExifInfo::exposureBiasText() const {
    if (!hasExposureBias)
        return {};
    const double ev = std::round(exposureBias * 10.0) / 10.0;
    if (ev == 0)
        return QStringLiteral("0 ev");
    // U+2212 MINUS SIGN reads better than a hyphen next to digits.
    return (ev > 0 ? QStringLiteral("+") : QStringLiteral("−")) + shortNumber(std::abs(ev)) + QStringLiteral(" ev");
}

ExifInfo ExifReader::parseJpeg(const QByteArray &data) {
    ExifInfo out;
    const auto *p = reinterpret_cast<const uchar *>(data.constData());
    const qint64 size = data.size();
    if (size < 4 || p[0] != 0xFF || p[1] != 0xD8)
        return out;
    qint64 i = 2;
    while (i + 4 <= size) {
        if (p[i] != 0xFF)
            return out;
        const uchar marker = p[i + 1];
        if (marker == 0xFF) { // fill byte
            ++i;
            continue;
        }
        if (marker == 0xD9 || marker == 0xDA) // EOI, or image data: no more metadata
            return out;
        const qint64 len = (qint64(p[i + 2]) << 8) | p[i + 3];
        if (len < 2 || i + 2 + len > size)
            return out;
        if (marker == 0xE1 && len >= 8 && std::memcmp(p + i + 4, "Exif\0\0", 6) == 0) {
            const Tiff tiff(data.mid(int(i + 10), int(len - 8)));
            if (tiff.ok())
                readIfd(tiff, tiff.firstIfd(), out, 0);
            return out;
        }
        i += 2 + len;
    }
    return out;
}

ExifInfo ExifReader::readFile(const QString &path) {
    if (path.isEmpty())
        return {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return parseJpeg(f.read(kReadLimit));
}

} // namespace chitra
