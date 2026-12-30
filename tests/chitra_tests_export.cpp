// Core tests: export. Run with `chitra_tests ExportTests [testFunction...]`.
#include "chitra_test_support.h"
#include "infopanel.h"

#include <QRegularExpression>

#define VERIFY_EXPORTED(expr)                                                                                          \
    do {                                                                                                               \
        const chitra::exporting::Result result_ = (expr);                                                              \
        QVERIFY2(result_.ok, qPrintable(result_.detail));                                                              \
    } while (false)

namespace {

// --- An oracle for written PDFs: only startxref -> xref -> objects, no exporter code ---

struct PdfPage {
    QSizeF box;
    double a = 0, b = 0, c = 0, d = 0, e = 0, f = 0; // the content stream's cm matrix
    QImage image;
};

struct PdfFile {
    QVector<PdfPage> pages;
    bool hasInfo = false;
};

// Returns what is wrong with `bytes`, or nothing.
QString parsePdf(const QByteArray &bytes, PdfFile &out) {
    const auto match = [](const QByteArray &text, const char *pattern) {
        return QRegularExpression(QString::fromLatin1(pattern)).match(QString::fromLatin1(text));
    };
    const auto startXref = match(bytes.right(64), "startxref\\s+(\\d+)\\s+%%EOF");
    if (!bytes.startsWith("%PDF-1.") || !startXref.hasMatch())
        return "no header or startxref";
    const QByteArray table = bytes.mid(startXref.captured(1).toLongLong());
    const auto head = match(table.left(40), "^xref\\n0 (\\d+)\\n");
    if (!head.hasMatch())
        return "startxref doesn't point at the xref table";
    const int size = head.captured(1).toInt();
    const qsizetype first = head.capturedLength(0);
    const qsizetype trailerAt = first + qsizetype(size) * 20;
    const QByteArray trailer = table.mid(trailerAt);
    const auto root = match(trailer, "/Root (\\d+) 0 R");
    if (!trailer.startsWith("trailer") || match(trailer, "/Size (\\d+)").captured(1).toInt() != size || !root.hasMatch())
        return "bad trailer";
    out.hasInfo = trailer.contains("/Info ");

    QVector<QByteArray> dicts(size), streams(size);
    for (int n = 1; n < size; ++n) {
        const QByteArray entry = table.mid(first + n * 20, 20);
        const qsizetype at = entry.left(10).toLongLong();
        const QByteArray opening = QByteArray::number(n) + " 0 obj\n";
        if (!entry.endsWith(" n \n") || bytes.mid(at, opening.size()) != opening)
            return QStringLiteral("xref entry %1 doesn't point at its object").arg(n);
        const qsizetype body = at + opening.size();
        const qsizetype stream = bytes.indexOf(">>\nstream\n", body);
        const qsizetype end = bytes.indexOf("endobj", body);
        if (end < 0)
            return "unterminated object";
        if (stream < 0 || stream > end) {
            dicts[n] = bytes.mid(body, end - body);
            continue;
        }
        dicts[n] = bytes.mid(body, stream + 2 - body);
        const auto length = match(dicts[n], "/Length (\\d+)");
        const qsizetype data = stream + 10, count = length.captured(1).toLongLong();
        if (!length.hasMatch() || !bytes.mid(data + count, 11).trimmed().startsWith("endstream"))
            return QStringLiteral("object %1: /Length doesn't end at endstream").arg(n);
        streams[n] = bytes.mid(data, count);
    }
    const auto ref = [&](const QByteArray &dict, const char *pattern) {
        const int n = match(dict, pattern).captured(1).toInt();
        return n > 0 && n < size ? n : 0;
    };
    const int catalog = ref(trailer, "/Root (\\d+) 0 R");
    if (!dicts.value(catalog).contains("/Type /Catalog"))
        return "/Root isn't the catalog";
    const QByteArray tree = dicts.value(ref(dicts.value(catalog), "/Pages (\\d+) 0 R"));
    const QString kids = match(tree, "/Kids \\[([^\\]]*)\\]").captured(1);
    auto kid = QRegularExpression(QStringLiteral("(\\d+) 0 R")).globalMatch(kids);
    while (kid.hasNext()) {
        const QByteArray dict = dicts.value(kid.next().captured(1).toInt());
        const auto box = match(dict, "/MediaBox \\[0 0 ([\\d.]+) ([\\d.]+)\\]");
        const int content = ref(dict, "/Contents (\\d+) 0 R");
        const int image = ref(dict, "/XObject << /Im0 (\\d+) 0 R");
        if (!dict.contains("/Type /Page ") || !box.hasMatch() || !content || !image)
            return "incomplete page";
        const auto cm = match(streams[content],
                              "^q (\\S+) (\\S+) (\\S+) (\\S+) (\\S+) (\\S+) cm /Im0 Do Q$");
        if (!cm.hasMatch() || !dicts[image].contains("/Filter /DCTDecode"))
            return "page doesn't draw one JPEG";
        PdfPage page;
        page.box = QSizeF(box.captured(1).toDouble(), box.captured(2).toDouble());
        double *matrix[] = {&page.a, &page.b, &page.c, &page.d, &page.e, &page.f};
        for (int i = 0; i < 6; ++i)
            *matrix[i] = cm.captured(i + 1).toDouble();
        if (!page.image.loadFromData(streams[image], "JPEG")
            || page.image.width() != match(dicts[image], "/Width (\\d+)").captured(1).toInt()
            || page.image.height() != match(dicts[image], "/Height (\\d+)").captured(1).toInt())
            return "image doesn't decode to its declared size";
        out.pages.push_back(page);
    }
    if (out.pages.isEmpty() || match(tree, "/Count (\\d+)").captured(1).toInt() != out.pages.size())
        return "/Count doesn't match /Kids";
    return {};
}

bool nearColor(const QColor &got, const QColor &want) {
    return qAbs(got.red() - want.red()) < 16 && qAbs(got.green() - want.green()) < 16
        && qAbs(got.blue() - want.blue()) < 16;
}

// The page shows `pixels` of `color`, undistorted and centred, filling the page less `margin`.
QString checkPage(const PdfPage &page, const QSizeF &box, const QSize &pixels, const QColor &color, double margin) {
    const auto near = [](double x, double y) { return qAbs(x - y) < 0.02; };
    if (!near(page.box.width(), box.width()) || !near(page.box.height(), box.height()))
        return QStringLiteral("page is %1x%2").arg(page.box.width()).arg(page.box.height());
    if (page.image.size() != pixels)
        return QStringLiteral("image is %1x%2").arg(page.image.width()).arg(page.image.height());
    const QColor got = page.image.pixelColor(pixels.width() / 2, pixels.height() / 2);
    if (!nearColor(got, color))
        return "image is " + got.name();
    if (page.b != 0 || page.c != 0 || !near(page.e, (box.width() - page.a) / 2)
        || !near(page.f, (box.height() - page.d) / 2))
        return "image isn't centred";
    if (qAbs(page.a / page.d - double(pixels.width()) / pixels.height()) > 0.01)
        return "image is distorted";
    if (page.e < margin - 0.02 || page.f < margin - 0.02 || (!near(page.e, margin) && !near(page.f, margin)))
        return "image doesn't fit the page";
    return {};
}

// --- TIFF/EXIF written and read by the test itself, in either byte order ---

QByteArray num16(quint16 v, bool le) {
    QByteArray b(2, '\0');
    le ? qToLittleEndian(v, b.data()) : qToBigEndian(v, b.data());
    return b;
}

QByteArray num32(quint32 v, bool le) {
    QByteArray b(4, '\0');
    le ? qToLittleEndian(v, b.data()) : qToBigEndian(v, b.data());
    return b;
}

struct Field {
    quint16 tag;
    quint16 type;
    quint32 count;
    QByteArray value; // already in the block's byte order
};

Field asciiField(quint16 tag, const QByteArray &text) {
    return {tag, 2, quint32(text.size() + 1), text + '\0'};
}
Field bytesField(quint16 tag, const QByteArray &bytes) { return {tag, 7, quint32(bytes.size()), bytes}; }
Field shortField(quint16 tag, quint16 v, bool le = true) { return {tag, 3, 1, num16(v, le)}; }
Field longField(quint16 tag, quint32 v, bool le = true) { return {tag, 4, 1, num32(v, le)}; }

// Latitude rationals that nothing else in a file would contain.
const quint32 kLatitude[] = {0x2E5C9A71, 1, 0x0571D3B9, 7, 0x6A3F1E4D, 10007};

QByteArray latitudeBytes(bool le) {
    QByteArray out;
    for (quint32 v : kLatitude)
        out += num32(v, le);
    return out;
}

struct ExifSpec {
    bool le = true;
    QVector<Field> ifd0, exif, gps;
    QByteArray thumbnail; // IFD1's JPEG
};

ExifSpec cameraSpec(bool le = true) {
    ExifSpec spec;
    spec.le = le;
    spec.ifd0 = {asciiField(0x010F, "Apple"), asciiField(0x0110, "iPhone 16 Pro"), shortField(0x0112, 1, le)};
    spec.exif = {asciiField(0x9003, "2025:09:12 14:30:05")};
    spec.gps = {asciiField(0x0001, "N"), {0x0002, 5, 3, latitudeBytes(le)}};
    return spec;
}

QByteArray buildTiff(const ExifSpec &spec) {
    const bool le = spec.le;
    QByteArray out = (le ? QByteArray("II*\0", 4) : QByteArray("MM\0*", 4)) + num32(0, le);
    const auto appendIfd = [&](QVector<Field> fields, quint32 next) {
        std::sort(fields.begin(), fields.end(), [](const Field &x, const Field &y) { return x.tag < y.tag; });
        const quint32 at = quint32(out.size());
        quint32 valueAt = at + 2 + quint32(fields.size()) * 12 + 4;
        QByteArray table = num16(quint16(fields.size()), le), values;
        for (const Field &f : std::as_const(fields)) {
            table += num16(f.tag, le) + num16(f.type, le) + num32(f.count, le);
            if (f.value.size() <= 4) {
                table += f.value + QByteArray(4 - f.value.size(), '\0');
            } else {
                table += num32(valueAt + quint32(values.size()), le);
                values += f.value;
                if (values.size() & 1)
                    values += '\0';
            }
        }
        out += table + num32(next, le) + values;
        return at;
    };
    QVector<Field> ifd0 = spec.ifd0;
    if (!spec.exif.isEmpty())
        ifd0 << longField(0x8769, appendIfd(spec.exif, 0), le);
    if (!spec.gps.isEmpty())
        ifd0 << longField(0x8825, appendIfd(spec.gps, 0), le);
    quint32 ifd1 = 0;
    if (!spec.thumbnail.isEmpty()) {
        const quint32 at = quint32(out.size());
        out += spec.thumbnail;
        if (out.size() & 1)
            out += '\0';
        ifd1 = appendIfd({longField(0x0201, at, le), longField(0x0202, quint32(spec.thumbnail.size()), le)}, 0);
    }
    const quint32 first = appendIfd(ifd0, ifd1);
    out.replace(4, 4, num32(first, le));
    return out;
}

struct ParsedTiff {
    bool le = true;
    quint32 next = 0;
    QMap<quint16, QByteArray> ifd0, exif, gps; // raw values

    quint32 number(const QByteArray &value) const {
        if (value.size() == 2)
            return le ? qFromLittleEndian<quint16>(value.constData()) : qFromBigEndian<quint16>(value.constData());
        if (value.size() == 4)
            return le ? qFromLittleEndian<quint32>(value.constData()) : qFromBigEndian<quint32>(value.constData());
        return 0;
    }
};

ParsedTiff parseTiff(const QByteArray &tiff) {
    ParsedTiff out;
    out.le = tiff.startsWith("II");
    const auto at = [&](qsizetype off, int bytes) { return out.number(tiff.mid(off, bytes)); };
    const auto read = [&](quint32 off, quint32 *next) {
        QMap<quint16, QByteArray> ifd;
        const quint32 count = off >= 8 ? at(off, 2) : 0;
        for (quint32 i = 0; i < count; ++i) {
            const qsizetype e = qsizetype(off) + 2 + i * 12;
            static const int kSizes[] = {0, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4, 8};
            const quint32 type = at(e + 2, 2);
            const qsizetype bytes = qsizetype(at(e + 4, 4)) * (type < 13 ? kSizes[type] : 0);
            ifd.insert(quint16(at(e, 2)), bytes <= 4 ? tiff.mid(e + 8, bytes) : tiff.mid(at(e + 8, 4), bytes));
        }
        if (next)
            *next = at(qsizetype(off) + 2 + count * 12, 4);
        return ifd;
    };
    if (tiff.size() < 8)
        return out;
    out.ifd0 = read(at(4, 4), &out.next);
    out.exif = read(out.number(out.ifd0.value(0x8769)), nullptr);
    out.gps = read(out.number(out.ifd0.value(0x8825)), nullptr);
    return out;
}

// The EXIF block of a JPEG, PNG or TIFF file.
QByteArray exifOf(const QByteArray &file) {
    if (file.startsWith("\xFF\xD8")) {
        const qsizetype at = file.indexOf(QByteArray("Exif\0\0", 6));
        return at < 4 ? QByteArray() : file.mid(at + 6, qFromBigEndian<quint16>(file.constData() + at - 2) - 8);
    }
    if (file.startsWith("\x89PNG")) {
        const qsizetype at = file.indexOf("eXIf");
        return at < 4 ? QByteArray() : file.mid(at + 4, qFromBigEndian<quint32>(file.constData() + at - 4));
    }
    return file;
}

QByteArray pngChunk(const QByteArray &type, const QByteArray &data) {
    quint32 crc = 0xFFFFFFFFu;
    quint32 table[256];
    for (quint32 i = 0; i < 256; ++i) {
        quint32 c = i;
        for (int k = 0; k < 8; ++k)
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        table[i] = c;
    }
    const QByteArray body = type + data;
    for (char ch : body)
        crc = table[(crc ^ uchar(ch)) & 0xFF] ^ (crc >> 8);
    return num32(quint32(data.size()), false) + body + num32(~crc, false);
}

QImage solid(const QColor &color, const QSize &size) {
    QImage img(size, QImage::Format_RGB32);
    img.fill(color);
    return img;
}

// A PNG of `img` with `chunks` right after IHDR.
QByteArray pngWith(const QImage &img, const QByteArray &chunks) {
    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    img.save(&buf, "PNG");
    return png.left(33) + chunks + png.mid(33);
}

// A sidecar that answers fetch_assets only when told to: the test puts each download in
// remote/<tier>-<asset>.<ext> and says "ready" or "fail".
struct ConvertHarness {
    QTemporaryDir dir;
    FakeFilePicker picker;
    std::unique_ptr<chitra::Backend> backend;

    bool start(int assets) {
        const QString script = dir.filePath("fake-sync");
        if (!write(dir.filePath("control"), "") || !QDir(dir.path()).mkpath("remote") || !write(script, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, shutil, sys, threading, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "here = Path(__file__).parent\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def act(cmd, arg, tier='original'):\n"
            "    if cmd == 'ready':\n"
            "        src = next((here / 'remote').glob(tier + '-' + arg + '.*'))\n"
            "        rel = tier + '/dd/ee/' + arg + src.suffix\n"
            "        (cache_dir / rel).parent.mkdir(parents=True, exist_ok=True)\n"
            "        shutil.copyfile(src, cache_dir / rel)\n"
            "        emit({'event': 'asset_ready', 'asset_id': arg, 'tier': tier, 'cache_key': 'icloud|' + arg, 'rel_path': rel})\n"
            "    elif cmd == 'fail':\n"
            "        emit({'event': 'asset_failed', 'asset_id': arg, 'tier': tier, 'reason': 'CDN said no'})\n"
            "    elif cmd == 'auth':\n"
            "        emit({'event': 'auth_state', 'state': arg, 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'crash':\n"
            "        os._exit(3)\n"
            "def follow():\n"
            "    with (here / 'control').open() as f:\n"
            "        while True:\n"
            "            line = f.readline()\n"
            "            if line:\n"
            "                act(*line.split())\n"
            "            else:\n"
            "                time.sleep(0.01)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        threading.Thread(target=follow, daemon=True).start()\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        act('auth', 'authenticated')\n"
            "    elif cmd == 'fetch_assets':\n"
            "        with (here / 'fetches').open('a') as f:\n"
            "            for aid in msg.get('asset_ids', []):\n"
            "                f.write(f\"{msg.get('tier')} {aid}\\n\")\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n")))
            return false;
        if (!QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
            return false;
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(script);
        backend = std::make_unique<chitra::Backend>(opts, &picker);
        return QTest::qWaitFor([&] {
            return backend->totalCount() == assets && backend->rowModel()->loadedCount() == assets
                && backend->authState() == QLatin1String("authenticated");
        }, 10000);
    }

    bool fetched(const QString &entry) const {
        return QTest::qWaitFor([&] {
            return QString::fromUtf8(readFile(dir.filePath("fetches"))).split('\n').contains(entry);
        }, 10000);
    }

    bool sidecar(const QByteArray &line) {
        QFile f(dir.filePath("control"));
        return f.open(QIODevice::WriteOnly | QIODevice::Append) && f.write(line + '\n') == line.size() + 1;
    }

    // Exports the selected grid positions through the dialog's controller.
    void exportSelection(std::initializer_list<int> indices, const QString &format, const QString &target) {
        backend->clearSelection();
        for (int i : indices)
            backend->toggleSelected(i);
        picker.nextSavePath = target;
        picker.nextDirectory = target;
        backend->exporter()->openForCurrentOrSelected();
        backend->exporter()->setFormat(format);
        backend->exporter()->confirm();
    }

    // Folders still holding copies of pages for a combined PDF.
    QStringList stagedPdfs() const {
        return QDir(dir.filePath("cache/export")).entryList({"pdf-*"}, QDir::Dirs | QDir::NoDotAndDotDot);
    }
};

// Seeds iCloud photos (newest first in the order given) and caches the originals that have a colour.
bool seedPhotos(const QTemporaryDir &dir, const QStringList &ids, const QMap<QString, QColor> &cached,
                const QString &filename = QString()) {
    if (!QDir(dir.path()).mkpath("data") || !QDir(dir.path()).mkpath("cache"))
        return false;
    chitra::CatalogDb db(dir.filePath("data/catalog.db"));
    if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
        return false;
    QVector<chitra::LightAsset> assets;
    qint64 capture = 1760000010000LL;
    for (const QString &id : ids) {
        chitra::LightAsset a = lightAsset(id, 20251009, capture--);
        a.filename = filename.isEmpty() ? id + ".HEIC" : filename;
        a.originalChecksum = "orig_" + id;
        assets << a;
    }
    if (!fixtures::seedAssets(db, "icloud", assets))
        return false;
    chitra::CacheManager cache(&db, dir.filePath("cache"));
    for (auto it = cached.cbegin(); it != cached.cend(); ++it) {
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        solid(it.value(), {64, 48}).save(&buffer, "JPG", 95);
        if (cache.storeBytes("orig_" + it.key(), chitra::CacheTier::Original, "jpg", bytes).isEmpty())
            return false;
    }
    return true;
}

// What a drag or a copy of one photo of seedHandoutLibrary() should hand over.
struct Handout {
    QString name;
    QByteArray bytes;
    QString format; // sniffed from the file itself
};

// A cached library with one photo of each kind, newest first in the order returned: edited,
// unedited JPEG, PNG, GIF and WebP, HEIC, RAW, a video, and a HEIC whose display file is a HEIC.
// Display files and originals differ, so the bytes tell which was handed over. Empty on failure.
QVector<Handout> seedHandoutLibrary(const QTemporaryDir &dir) {
    using chitra::CacheTier;
    const auto jpegBytes = [](QRgb color, int size) {
        QImage img(size, size, QImage::Format_RGB32);
        img.fill(color);
        QByteArray bytes;
        QBuffer buffer(&bytes);
        buffer.open(QIODevice::WriteOnly);
        img.save(&buffer, "JPG");
        return bytes;
    };
    const QByteArray editedDisplay = jpegBytes(0xffd02040, 40); // what the photo shows, with the edit
    const QByteArray editedOriginal = jpegBytes(0xff2040d0, 48); // what the camera made
    const QByteArray plainDisplay = jpegBytes(0xff20d040, 32);
    const QByteArray plainOriginal = jpegBytes(0xff20d040, 64);
    const QByteArray heicDisplay = jpegBytes(0xffd0d020, 36);
    const QByteArray rawDisplay = jpegBytes(0xff20d0d0, 36);
    const QByteArray png = QByteArray::fromHex("89504e470d0a1a0a") + "pixels";
    const QByteArray gif = "GIF89a-pixels";
    const QByteArray webp = QByteArray("RIFF") + QByteArray(4, '\x10') + "WEBP-pixels";
    const QByteArray heic = QByteArray::fromHex("0000001866747970686569630000000068656963") + "pixels";
    const QByteArray video = QByteArray::fromHex("0000001466747970717420200000000071742020") + "frames";

    if (!QDir(dir.path()).mkpath("data") || !QDir(dir.path()).mkpath("cache"))
        return {};
    chitra::CatalogDb db(dir.filePath("data/catalog.db"));
    if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
        return {};
    struct Row {
        const char *id;
        const char *filename;
        const char *originalSuffix;
        QByteArray original, display;
        Handout handout;
    };
    const QVector<Row> rows = {
        {"edited", "IMG_E.JPG", "JPG", editedOriginal, {}, {"IMG_E.jpg", editedDisplay, "jpg"}},
        {"plain", "IMG_P.JPG", "JPG", plainOriginal, plainDisplay, {"IMG_P.JPG", plainOriginal, "jpg"}},
        {"png", "IMG_N.PNG", "PNG", png, plainDisplay, {"IMG_N.PNG", png, "png"}},
        {"gif", "IMG_G.GIF", "GIF", gif, plainDisplay, {"IMG_G.GIF", gif, "gif"}},
        {"webp", "IMG_W.WEBP", "WEBP", webp, plainDisplay, {"IMG_W.WEBP", webp, "webp"}},
        {"heic", "IMG_H.HEIC", "HEIC", heic, heicDisplay, {"IMG_H.jpg", heicDisplay, "jpg"}},
        {"raw", "IMG_R.DNG", "DNG", "raw-sensor-data", rawDisplay, {"IMG_R.jpg", rawDisplay, "jpg"}},
        {"video", "CLIP.MOV", "MOV", video, {}, {"CLIP.MOV", video, {}}}, // no image format to sniff
        // iCloud sometimes serves the HEIC itself as the display file: it is never relabeled a JPEG.
        {"odd", "IMG_O.HEIC", "HEIC", {}, heic, {"IMG_O.heic", heic, "heic"}},
    };
    QVector<chitra::LightAsset> assets;
    qint64 capture = 1760000040000LL;
    for (const Row &row : rows) {
        chitra::LightAsset a = lightAsset(row.id, 20251009, capture -= 1000);
        a.filename = row.filename;
        a.originalChecksum = QStringLiteral("orig_") + row.id;
        if (a.assetId == "video")
            a.flags = chitra::FlagVideo;
        assets << a;
    }
    if (!fixtures::seedAssets(db, "icloud", assets)
        || !execSql(dir.filePath("data/catalog.db"),
                    "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"))
        return {};
    chitra::CacheManager cache(&db, dir.filePath("cache"));
    if (cache.storeBytes("edit_cs", CacheTier::Display, "jpg", editedDisplay).isEmpty())
        return {};
    QVector<Handout> expected;
    for (const Row &row : rows) {
        if (!row.original.isEmpty()
            && cache.storeBytes(QStringLiteral("orig_") + row.id, CacheTier::Original, row.originalSuffix, row.original).isEmpty())
            return {};
        if (!row.display.isEmpty()
            && cache.storeBytes(QStringLiteral("icloud|") + row.id, CacheTier::Display, "jpg", row.display).isEmpty())
            return {};
        expected << row.handout;
    }
    return expected;
}

} // namespace

class ExportTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    // #523: an edited photo, an original and a Shared Album's photo are cached under checksums
    // that the viewer, export and drag-out get from the grid's snapshot.
    void singlePhotoActionsGetChecksumsFromTheGrid() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")) && QDir().mkpath(dir.filePath("out")));
        const auto jpeg = [](QRgb color, const QSize &size) {
            QImage img(size, QImage::Format_RGB32);
            img.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            img.save(&buffer, "JPG");
            return bytes;
        };
        const QByteArray edit = jpeg(0xffd02040, {60, 40}), camera = jpeg(0xff2040d0, {90, 30}),
                         shared = jpeg(0xff20d040, {50, 70});
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            const auto photo = [](const char *source, const char *id, const char *name, const char *original) {
                chitra::LightAsset a = lightAsset(id, 20261209, 1765000000000LL);
                a.sourceId = source;
                a.filename = name;
                a.originalChecksum = original;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {photo("icloud", "edited", "IMG_E.JPG", "orig_e")}));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {photo("icloud_shared", "theirs", "IMG_S.JPG", "orig_s")}));
            QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"
                                    "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud_shared', 'S', '', 'shared', 'S');"
                                    "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud_shared', 'S', 'theirs');"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", edit).isEmpty());
            QVERIFY(!cache.storeBytes("orig_e", CacheTier::Original, "JPG", camera).isEmpty());
            QVERIFY(!cache.storeBytes("orig_s", CacheTier::Original, "JPG", shared).isEmpty());
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QList<QList<QUrl>> dragged;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { dragged.push_back(urls); });
        const auto check = [&](const QString &key, const QSize &shown, const QString &name, const QByteArray &exported,
                               const QString &dragName, const QByteArray &drag) {
            QTRY_COMPARE(backend.rowModel()->compositeKeyAt(0), key);
            backend.openViewer(0);
            QTRY_COMPARE(QSize(backend.viewerContentWidth(), backend.viewerContentHeight()), shown);
            QTRY_COMPARE(backend.info()->details().value("key").toString(), key);
            backend.closeViewer();
            picker.nextSavePath = dir.filePath("out/" + name);
            backend.setFocusedIndex(0);
            backend.exportCurrentOrSelected();
            QTRY_COMPARE(readFile(dir.filePath("out/" + name)), exported);
            const int before = dragged.size();
            backend.beginDragOut(0);
            QTRY_COMPARE(dragged.size(), before + 1);
            const QString path = dragged.last().value(0).toLocalFile();
            QCOMPARE(QFileInfo(path).fileName(), dragName);
            QCOMPARE(readFile(path), drag);
        };
        check("icloud|edited", QSize(60, 40), "IMG_E.JPG", camera, "IMG_E.jpg", edit);
        backend.openAlbum("icloud_shared", "S");
        check("icloud_shared|theirs", QSize(50, 70), "IMG_S.JPG", shared, "IMG_S.JPG", shared);
    }

    // #2: a drag of a large selection that would need too many downloads is refused at once.
    void dragRefusesASelectionThatNeedsTooManyDownloads() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(seedICloudCatalog(QDir(opts.dataDir).filePath("catalog.db"),
                                  syncRows("d", QDate(2025, 3, 16), 4, 15))); // 60, none cached
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 60);
        backend.selectAll();
        backend.beginDragOut(10);
        QTRY_COMPARE(backend.dragOutCount(), 0);
        QVERIFY(backend.noticeMessage().contains("Too many of these photos still need downloading"));
        // Fifty is still allowed.
        backend.clearNotice();
        for (int i = 50; i < 60; ++i)
            backend.toggleSelected(i);
        QCOMPARE(backend.selectedCount(), 50);
        backend.beginDragOut(10);
        QTRY_VERIFY(!backend.errorMessage().isEmpty()); // offline, not refused as too many
        QVERIFY(!backend.noticeMessage().contains("Too many"));
    }

    // #183: the portal is told which window to open its dialog over. On X11 that is the
    // window's id in hex; Wayland would need an xdg-foreign handle (see portalParentWindow).
    void portalParentWindowNamesTheX11Window() {
        QCOMPARE(chitra::portalParentWindow("xcb", 0x3a00007), QString("x11:3a00007"));
        QCOMPARE(chitra::portalParentWindow("xcb", 0), QString());
        QCOMPARE(chitra::portalParentWindow("wayland", 42), QString());
        QCOMPARE(chitra::portalParentWindow("offscreen", 42), QString());
    }

    // #183: against a stand-in portal. With no portal, or a portal without a file chooser
    // backend, the picker says what to install; it then cancels and picks normally once one
    // is there, without restarting the app.
    void portalPickerExplainsAMissingPortalAndRecovers() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        chitra::PortalFilePicker picker(QDBusConnection::sessionBus(), service);
        QSignalSpy failed(&picker, &chitra::FilePicker::failed);
        QSignalSpy cancelled(&picker, &chitra::FilePicker::cancelled);
        QSignalSpy saved(&picker, &chitra::FilePicker::savePathPicked);
        const auto explainsTheFix = [](const QString &message) {
            return message.contains("xdg-desktop-portal ") && message.contains("xdg-desktop-portal-gtk")
                && !message.contains("org.freedesktop");
        };

        picker.pickDirectory("Choose Export Folder");
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY2(explainsTheFix(failed.at(0).at(0).toString()), qPrintable(failed.at(0).at(0).toString()));

        FakePortal portal(service);
        portal.fileChooser = false;
        QVERIFY(portal.start());
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(failed.size(), 2);
        QVERIFY2(explainsTheFix(failed.at(1).at(0).toString()), qPrintable(failed.at(1).at(0).toString()));

        // A backend is installed; the user tries again.
        portal.fileChooser = true;
        portal.response = 1;
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(cancelled.size(), 1);
        portal.response = 0;
        portal.uris = {QUrl::fromLocalFile(dir.filePath("a.jpg")).toString()};
        picker.saveFile("Export Original", "a.jpg");
        QTRY_COMPARE(saved.size(), 1);
        QCOMPARE(saved.at(0).at(0).toString(), dir.filePath("a.jpg"));
        QCOMPARE(failed.size(), 2);
        QCOMPARE(cancelled.size(), 1);

        QCOMPARE(portal.calls.size(), 2);
        const QDBusMessage &call = portal.calls.last();
        QCOMPARE(call.member(), QString("SaveFile"));
        QCOMPARE(call.arguments().value(1).toString(), QString("Export Original"));
        QCOMPARE(portal.options(1).value("current_name").toString(), QString("a.jpg"));
        QCOMPARE(portal.options(1).value("modal").toBool(), true);
    }

    // #183, export's side: no portal leaves the selection unexported with the fix named, and
    // exporting again once a portal is there writes the files.
    void exportWithoutAPortalSaysWhatToInstallAndWorksOnRetry() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos") && QDir(dir.path()).mkpath("exports"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (const char *id : {"red", "blue"}) {
                chitra::LightAsset a = lightAsset(id, 20261209, 1765000000000LL);
                a.filename = QStringLiteral("%1.png").arg(id);
                files.insert(a.assetId, dir.filePath("photos/" + a.filename));
                QVERIFY(writeTestImage(files.value(a.assetId), id == QLatin1String("red") ? Qt::red : Qt::blue));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }
        FakePortal portal(service);
        chitra::PortalFilePicker picker(QDBusConnection::sessionBus(), service);
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);
        backend.toggleSelected(0);
        backend.toggleSelected(1);

        backend.exportCurrentOrSelected();
        QTRY_VERIFY2(backend.errorMessage().contains("xdg-desktop-portal"), qPrintable(backend.errorMessage()));
        QVERIFY(QDir(dir.filePath("exports")).isEmpty());

        QVERIFY(portal.start());
        portal.uris = {QUrl::fromLocalFile(dir.filePath("exports")).toString()};
        backend.exportCurrentOrSelected();
        QTRY_COMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files),
                     QStringList({"blue.png", "red.png"}));
        QCOMPARE(portal.calls.size(), 1);
        QCOMPARE(portal.calls.first().member(), QString("OpenFile"));
        QCOMPARE(portal.options(0).value("directory").toBool(), true);
    }

    // The viewer's Export is for the photo on screen: a selection left in the grid behind it
    // (a double-click while selecting keeps it) must not go out in its place.
    void viewerExportTakesThePhotoOnScreenNotTheSelection() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos") && QDir(dir.path()).mkpath("exports"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            qint64 taken = 1765000000000LL;
            for (const char *id : {"red", "green", "blue"}) {
                chitra::LightAsset a = lightAsset(id, 20261209, taken--); // newest first: red, green, blue
                a.filename = QStringLiteral("%1.png").arg(id);
                files.insert(a.assetId, dir.filePath("photos/" + a.filename));
                QVERIFY(writeTestImage(files.value(a.assetId), QColor(id)));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 3);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        backend.openViewer(2);
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerAsset().value("assetId").toString(), QString("blue"));
        QCOMPARE(backend.selectedCount(), 2);

        picker.nextSavePath = dir.filePath("exports/out.png");
        picker.nextDirectory = dir.filePath("exports"); // where a batch would go
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.saveRequests, 1);
        QCOMPARE(picker.directoryRequests, 0);
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/out.png")));
        QCOMPARE(QImage(dir.filePath("exports/out.png")).pixelColor(4, 4), QColor("blue"));
        QCOMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files), QStringList{"out.png"});

        // Back in the grid, Export is the selection's again.
        backend.closeViewer();
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.directoryRequests, 1);
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/red.png"))
                    && QFileInfo::exists(dir.filePath("exports/green.png")));
    }

    void backendBatchExportHandlesDuplicateFilenames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos/sub1"));
        QVERIFY(QDir(dir.path()).mkpath("photos/sub2"));
        QVERIFY(QDir(dir.path()).mkpath("exports"));
        QVERIFY(writeTestImage(dir.filePath("photos/sub1/IMG_0001.png"), Qt::red, 32, 24));
        QVERIFY(writeTestImage(dir.filePath("photos/sub2/IMG_0001.png"), Qt::blue, 32, 24));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")) && db.open());
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (const char *sub : {"sub1", "sub2"}) {
                chitra::LightAsset a = lightAsset(sub, 20261209, 1765000000000LL);
                a.filename = QStringLiteral("IMG%1%3.png"); // no place markers
                files.insert(a.assetId, dir.filePath(QStringLiteral("photos/%1/IMG_0001.png").arg(sub)));
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), assets, files));
        }

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = dir.filePath("exports");
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/IMG%1%3.png"))
                    && QFileInfo::exists(dir.filePath("exports/IMG%1%3_1.png")));
        QTRY_COMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files).size(), 2);
        const QStringList exported = QDir(dir.filePath("exports")).entryList(QDir::Files);
        QVERIFY(exported.contains("IMG%1%3.png"));
        QVERIFY(exported.contains("IMG%1%3_1.png"));
    }

    void backendSanitizesPathTraversalExportFilenames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(QDir(dir.path()).mkpath("cache"));
        const QString destDir = dir.filePath("exports/nested/dest");
        QVERIFY(QDir().mkpath(destDir));

        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = QStringLiteral("icloud");
            src.kind = QStringLiteral("icloud");
            src.label = QStringLiteral("iCloud Photos");
            QVERIFY(db.upsertSource(src));

            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("chk_evil", chitra::CacheTier::Original, "jpg", QByteArray("evil-bytes")).isEmpty());
            QVERIFY(!cache.storeBytes("chk_dotdot", chitra::CacheTier::Original, "jpg", QByteArray("dotdot-bytes")).isEmpty());

            chitra::LightAsset a1;
            a1.sourceId = QStringLiteral("icloud");
            a1.assetId = QStringLiteral("asset-evil");
            a1.filename = QStringLiteral("../../evil.jpg");
            a1.originalChecksum = QStringLiteral("chk_evil");
            a1.captureEpochMs = 1700000002000LL;
            a1.localDay = 20261209;

            chitra::LightAsset a2;
            a2.sourceId = QStringLiteral("icloud");
            a2.assetId = QStringLiteral("asset-dotdot");
            a2.filename = QStringLiteral("..");
            a2.originalChecksum = QStringLiteral("chk_dotdot");
            a2.captureEpochMs = 1700000001000LL;
            a2.localDay = 20261209;

            QVERIFY(fixtures::seedAssets(db, QStringLiteral("icloud"), {a1, a2}));
        }

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;

        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = destDir;
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(QDir(destDir).filePath("evil.jpg"))
                    && QFileInfo::exists(QDir(destDir).filePath("asset-dotdot.jpg")));
        QTRY_COMPARE(QDir(destDir).entryList(QDir::Files).size(), 2);
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/evil.jpg")));
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/nested/evil.jpg")));
    }

    // #2: what each kind of photo becomes when dragged out, and what is downloaded when missing.
    void dragOutPicksFormatsAndNames() {
        using chitra::CacheTier;
        using chitra::dragout::resolveSource;
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        const auto cloud = [](const char *id, const char *name, quint8 flags = chitra::FlagNone) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = id;
            a.filename = name;
            a.flags = flags;
            return a;
        };

        // HEIC: the display JPEG under the photo's own name, even when the HEIC is cached.
        chitra::LightAsset heic = cloud("heic", "IMG_0001.HEIC");
        const QString heicDisplay = cache.storeBytes(heic.compositeKey(), CacheTier::Display, "jpg", "display");
        QVERIFY(!heicDisplay.isEmpty());
        heic.originalChecksum = "orig_heic";
        QVERIFY(!cache.storeBytes("orig_heic", CacheTier::Original, "HEIC", "heic").isEmpty());
        chitra::dragout::Source s = resolveSource(heic, cache);
        QCOMPARE(s.path, heicDisplay);
        QCOMPARE(s.fileName, QString("IMG_0001.jpg"));

        s = resolveSource(cloud("heic2", "IMG_0002.HEIC"), cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_0002.jpg"));

        // Unedited JPEG: the original bytes, downloaded as an original when missing.
        chitra::LightAsset jpg = cloud("jpg", "IMG_0003.JPG");
        jpg.originalChecksum = "orig_jpg";
        s = resolveSource(jpg, cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Original);
        QCOMPARE(s.fileName, QString("IMG_0003.JPG"));
        const QString jpgOriginal = cache.storeBytes("orig_jpg", CacheTier::Original, "JPG", "jpeg");
        QCOMPARE(resolveSource(jpg, cache).path, jpgOriginal);

        // Edited JPEG: the display rendition, which carries the edit.
        chitra::LightAsset edited = cloud("edited", "IMG_0004.JPG", chitra::FlagEdited);
        edited.originalChecksum = "orig_jpg";
        edited.editedChecksum = "edit_cs";
        const QString editedDisplay = cache.storeBytes("edit_cs", CacheTier::Display, "jpg", "edited");
        s = resolveSource(edited, cache);
        QCOMPARE(s.path, editedDisplay);
        QCOMPARE(s.fileName, QString("IMG_0004.jpg"));

        // Live Photo: the still.
        s = resolveSource(cloud("live", "IMG_0005.HEIC", chitra::FlagLivePhoto), cache);
        QCOMPARE(s.fetchTier, CacheTier::Display);
        QCOMPARE(s.fileName, QString("IMG_0005.jpg"));

        // Video: the original when cached, else the playback copy, else download the playback copy.
        chitra::LightAsset video = cloud("vid", "CLIP.MOV", chitra::FlagVideo);
        s = resolveSource(video, cache);
        QVERIFY(s.path.isEmpty());
        QCOMPARE(s.fetchTier, CacheTier::Video);
        QCOMPARE(s.fileName, QString("CLIP.MOV"));
        const QString playback = cache.storeBytes(video.compositeKey(), CacheTier::Video, "mp4", "playback");
        s = resolveSource(video, cache);
        QCOMPARE(s.path, playback);
        QCOMPARE(s.fileName, QString("CLIP.mp4"));
        video.originalChecksum = "orig_vid";
        const QString videoOriginal = cache.storeBytes("orig_vid", CacheTier::Original, "MOV", "original");
        s = resolveSource(video, cache);
        QCOMPARE(s.path, videoOriginal);
        QCOMPARE(s.fileName, QString("CLIP.MOV"));

        // A catalog filename never names a path outside the staging folder.
        QCOMPARE(resolveSource(cloud("evil", "../../etc/IMG.HEIC"), cache).fileName, QString("IMG.jpg"));
    }

    // A drag hands over what other apps can read: an edited photo as iCloud's display JPEG, an
    // unedited JPEG, PNG, GIF or WebP as its original, HEIC and RAW as the display JPEG and a
    // video as it is. Checked on the bytes and the real format of the staged file.
    void dragOutHandsOverTheFileOtherAppsCanRead() {
        QTemporaryDir dir;
        const QVector<Handout> expected = seedHandoutLibrary(dir);
        QCOMPARE(expected.size(), 9);
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QCOMPARE(backend.totalCount(), expected.size());
        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { launched.push_back(urls); });

        for (int i = 0; i < expected.size(); ++i) {
            const Handout &e = expected.at(i);
            backend.beginDragOut(i);
            QTRY_COMPARE(launched.size(), i + 1);
            const QString path = launched.last().value(0).toLocalFile();
            // Only a staged copy counts, never the cache's own file.
            QVERIFY2(path.startsWith(backend.dragStagingRoot() + "/"), qPrintable(path));
            QCOMPARE(QFileInfo(path).fileName(), e.name);
            QVERIFY2(readFile(path) == e.bytes, qPrintable(e.name + ": handed over other bytes"));
            QCOMPARE(chitra::dragout::sniffImageSuffix(path), e.format);
        }
    }

    // A drag and a copy of the same selected photos hand over the same files.
    void dragAndCopyOfASelectionHandOverTheSameFiles() {
        QTemporaryDir dir;
        const QVector<Handout> expected = seedHandoutLibrary(dir);
        QCOMPARE(expected.size(), 9);
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), expected.size());
        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { launched.push_back(urls); });
        QGuiApplication::clipboard()->clear();
        backend.selectAll();

        backend.beginDragOut(0);
        QTRY_COMPARE(launched.size(), 1);
        backend.copyAssetToClipboard(-1);
        QTRY_VERIFY(QGuiApplication::clipboard()->mimeData()
                    && QGuiApplication::clipboard()->mimeData()->urls().size() == expected.size());
        const QList<QUrl> dragged = launched.first();
        const QList<QUrl> copied = QGuiApplication::clipboard()->mimeData()->urls();
        QCOMPARE(dragged.size(), expected.size());
        for (int i = 0; i < expected.size(); ++i) {
            const Handout &e = expected.at(i);
            for (const QUrl &url : {dragged.at(i), copied.at(i)}) {
                QCOMPARE(QFileInfo(url.toLocalFile()).fileName(), e.name);
                QVERIFY2(readFile(url.toLocalFile()) == e.bytes, qPrintable(e.name + ": handed over other bytes"));
            }
        }
    }

    // #283: what isn't cached is fetched as the kind of file that is handed over: an original that
    // other apps can read is never replaced by the display JPEG.
    void dragOutPicksWhatToDownload() {
        using chitra::CacheTier;
        using chitra::dragout::resolveSource;
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"));
        const auto check = [&](const char *name, int flags, CacheTier tier, const char *fileName) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = name;
            a.filename = name;
            a.originalChecksum = "orig";
            a.flags = flags;
            const auto s = resolveSource(a, cache);
            QVERIFY2(s.path.isEmpty(), name);
            QVERIFY2(s.fetchTier == tier, name);
            QVERIFY2(chitra::dragout::handoutTier(a) == tier, name);
            QCOMPARE(s.fileName, QString(fileName));
        };
        check("IMG_1.JPG", 0, CacheTier::Original, "IMG_1.JPG");
        check("IMG_2.JPEG", 0, CacheTier::Original, "IMG_2.JPEG");
        check("IMG_3.PNG", 0, CacheTier::Original, "IMG_3.PNG");
        check("IMG_4.GIF", 0, CacheTier::Original, "IMG_4.GIF");
        check("IMG_5.WEBP", 0, CacheTier::Original, "IMG_5.WEBP");
        check("IMG_6.HEIC", 0, CacheTier::Display, "IMG_6.jpg");
        check("IMG_7.DNG", 0, CacheTier::Display, "IMG_7.jpg");
        check("IMG_8.PNG", chitra::FlagEdited, CacheTier::Display, "IMG_8.jpg");
        check("CLIP.MOV", chitra::FlagVideo, CacheTier::Video, "CLIP.MOV");
    }

    void dragOutStagingNamesFilesAndPreview() {
        using namespace chitra::dragout;
        QTemporaryDir dir;

        QSet<QString> claimed;
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1.jpg"));
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1_1.jpg"));
        QCOMPARE(uniqueName("IMG_1.jpg", claimed), QString("IMG_1_2.jpg"));
        QCOMPARE(uniqueName("IMG%1%3.jpg", claimed), QString("IMG%1%3.jpg"));
        QCOMPARE(uniqueName("IMG%1%3.jpg", claimed), QString("IMG%1%3_1.jpg"));

        // iCloud sometimes serves the HEIC itself as the display rendition.
        const QString servedHeic = dir.filePath("served.jpg");
        QVERIFY(write(servedHeic, QByteArray("\0\0\0\x18" "ftypheic", 12) + QByteArray(32, 'x')));
        QCOMPARE(nameMatchingContent("IMG_7.jpg", servedHeic), QString("IMG_7.heic"));
        const QString realJpeg = dir.filePath("real.jpg");
        QVERIFY(writeTestImage(realJpeg, Qt::red, 64, 48));
        QCOMPARE(nameMatchingContent("IMG_8.JPEG", realJpeg), QString("IMG_8.JPEG"));
        const QString unknown = dir.filePath("unknown.bin");
        QVERIFY(write(unknown, "not an image"));
        QCOMPARE(nameMatchingContent("IMG_9.jpg", unknown), QString("IMG_9.jpg"));

        // Staged files have the cached bytes; removing one leaves the cache alone.
        QVERIFY(QDir().mkpath(dir.filePath("stage")));
        const QString cached = dir.filePath("cached.bin");
        QVERIFY(write(cached, "cached-bytes"));
        const QString staged = dir.filePath("stage/IMG_1.jpg");
        QString err;
        QVERIFY2(placeFile(cached, staged, &err), qPrintable(err));
        QCOMPARE(readFile(staged), QByteArray("cached-bytes"));
        QVERIFY(!placeFile(cached, staged, &err));
        QVERIFY(QFile::remove(staged));
        QCOMPARE(readFile(cached), QByteArray("cached-bytes"));

        // Fresh batches survive the sweep on each drag; the sweep at startup removes all.
        const QString root = dir.filePath("drag");
        QVERIFY(QDir().mkpath(root + "/1-1"));
        QVERIFY(write(root + "/1-1/a.jpg", "x"));
        QCOMPARE(pruneStaging(root, 3600), 0);
        QVERIFY(QFileInfo::exists(root + "/1-1/a.jpg"));
        QCOMPARE(pruneStaging(root, 0), 1);
        QVERIFY(!QFileInfo::exists(root + "/1-1"));

        // Preview: the thumbnail, with a count badge in the accent colour only for several.
        const QColor accent("#22aa44");
        const auto accentPixels = [&](const QImage &img) {
            int n = 0;
            for (int y = 0; y < img.height(); ++y)
                for (int x = 0; x < img.width(); ++x)
                    n += img.pixelColor(x, y) == accent ? 1 : 0;
            return n;
        };
        const QImage single = composePreview(realJpeg, 1, accent, Qt::white, 2.0);
        QVERIFY(!single.isNull());
        QCOMPARE(single.devicePixelRatio(), 2.0);
        const QColor middle = single.pixelColor(single.width() / 2, single.height() / 2);
        QVERIFY2(middle.red() > 200 && middle.green() < 60 && middle.blue() < 60, qPrintable(middle.name()));
        QCOMPARE(accentPixels(single), 0);
        QVERIFY(accentPixels(composePreview(realJpeg, 3, accent, Qt::white, 2.0)) > 100);
        QVERIFY(!composePreview(QString(), 2, accent, Qt::white, 1.0).isNull());
    }

    // #155: an app that edits a dropped file in place must not change the cached original. A btrfs
    // reflink hides a shared inode, so this runs on tmpfs, which can hard-link but not reflink.
    void placedFileNeverSharesBytesWithCache() {
        using namespace chitra::dragout;
        QTemporaryDir dir(QStringLiteral("/dev/shm/chitra-test-XXXXXX"));
        if (!dir.isValid())
            QSKIP("needs a writable /dev/shm");
        const QString cached = dir.filePath("cached.bin");
        const QByteArray original(1024 * 1024, 'x');
        QVERIFY(write(cached, original));
        QVERIFY(QDir().mkpath(dir.filePath("stage")));
        const QString staged = dir.filePath("stage/IMG_1.jpg");
        QString err;

        QVERIFY2(placeFile(cached, staged, &err), qPrintable(err));
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(staged).constData(), &st), 0);
        QCOMPARE(st.st_nlink, nlink_t(1));
        QCOMPARE(readFile(staged), original);
        QFile edit(staged);
        QVERIFY(edit.open(QIODevice::ReadWrite));
        QCOMPARE(edit.write("edited"), qint64(6));
        edit.close();
        QVERIFY(readFile(staged).startsWith("edited"));
        QCOMPARE(readFile(cached), original);

        // A copy that runs out of room (here: past the file size limit) leaves nothing behind.
        rlimit before{};
        QCOMPARE(getrlimit(RLIMIT_FSIZE, &before), 0);
        const auto oldHandler = std::signal(SIGXFSZ, SIG_IGN);
        const rlimit small{64 * 1024, before.rlim_max};
        QCOMPARE(setrlimit(RLIMIT_FSIZE, &small), 0);
        const bool placedTruncated = placeFile(cached, dir.filePath("stage/IMG_2.jpg"), &err);
        setrlimit(RLIMIT_FSIZE, &before);
        std::signal(SIGXFSZ, oldHandler);
        QVERIFY(!placedTruncated);
        QVERIFY(!err.isEmpty());
        QCOMPARE(QDir(dir.filePath("stage")).entryList(QDir::Files | QDir::Hidden), QStringList{"IMG_1.jpg"});
    }

    // #2: with iCloud sync offline, dragging an uncached photo says so instead of doing nothing.
    void backendDragOutOfflineSaysWhy() {
        QTemporaryDir dir;
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(QDir().mkpath(dir.filePath("data")));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "a";
            a.filename = "IMG_0001.HEIC";
            a.captureEpochMs = 1760000010000LL;
            a.localDay = 20251009;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a}));
        }
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QCOMPARE(backend.totalCount(), 1);
        int launches = 0;
        backend.setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });
        backend.beginDragOut(0);
        QTRY_COMPARE(backend.errorMessage(), QString("This photo isn’t downloaded, and iCloud can’t be reached."));
        QVERIFY(!backend.dragOutPreparing());
        backend.endDragGesture();
        QCOMPARE(launches, 0);
    }

    // Ctrl+C on a video puts the video file on the clipboard, not its poster frame,
    // downloading it first if needed.
    void backendCopyVideoPutsFileOnClipboard() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][2] = {{"cached", "IMG_0001.MOV"}, {"remote", "IMG_0002.MOV"}};
            qint64 capture = 1760000010000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.flags = chitra::FlagVideo;
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|cached", chitra::CacheTier::Video, "mp4", "video-cached").isEmpty());
            // Both have a poster frame cached, which must not be what gets copied.
            QVERIFY(!cache.storeBytes("icloud|cached", chitra::CacheTier::Display, "jpg", "poster").isEmpty());
            QVERIFY(!cache.storeBytes("icloud|remote", chitra::CacheTier::Display, "jpg", "poster").isEmpty());
        }

        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'video':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            rel = 'video/dd/ee/' + aid + '.mp4'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(('video-' + aid).encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 2);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        const auto copied = [] {
            const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
            if (!mime || mime->hasImage() || mime->urls().size() != 1)
                return QString();
            const QString path = mime->urls().first().toLocalFile();
            return QFileInfo(path).fileName() + "=" + QString::fromUtf8(readFile(path));
        };

        QGuiApplication::clipboard()->clear();
        backend.copyAssetToClipboard(0);
        QTRY_COMPARE(copied(), QString("IMG_0001.mp4=video-cached"));

        backend.copyAssetToClipboard(1);
        QTRY_COMPARE(copied(), QString("IMG_0002.mp4=video-remote"));
    }

    // #2 with a fake sidecar: a selection drag waits for its missing photo and goes out in grid
    // order under real, unique names; releasing early or a failed download never starts a drag.
    void backendDragOutDownloadsStagesAndRecovers() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            const char *rows[][2] = {{"a", "IMG_0001.HEIC"}, {"b", "IMG_0002.HEIC"}, {"c", "IMG_0001.HEIC"},
                                     {"slow", "IMG_0004.HEIC"}, {"bad", "IMG_0005.HEIC"}};
            qint64 capture = 1760000010000LL;
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row[0];
                a.filename = row[1];
                a.captureEpochMs = capture--;
                a.localDay = 20251009;
                assets.push_back(a);
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("icloud|a", chitra::CacheTier::Display, "jpg", "display-a").isEmpty());
            QVERIFY(!cache.storeBytes("icloud|c", chitra::CacheTier::Display, "jpg", "display-c").isEmpty());
        }

        const QString fakeSync = dir.filePath("fake-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'display':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            if aid == 'bad':\n"
            "                emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'display', 'reason': 'CDN said no'})\n"
            "                continue\n"
            "            if aid == 'slow':\n"
            "                time.sleep(1.0)\n"
            "            rel = 'display/dd/ee/' + aid + '.jpg'\n"
            "            p = cache_dir / rel\n"
            "            p.parent.mkdir(parents=True, exist_ok=True)\n"
            "            p.write_bytes(('display-' + aid).encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'display', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = standIn(fakeSync);
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 5);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &preview) {
            QVERIFY(!preview.isNull());
            launched.push_back(urls);
        });
        const auto stagedFiles = [&](int drag) {
            QStringList out;
            for (const QUrl &url : launched.at(drag)) {
                const QString path = url.toLocalFile();
                if (!path.startsWith(backend.dragStagingRoot() + "/"))
                    out << QStringLiteral("unstaged:") + path;
                else
                    out << QFileInfo(path).fileName() + "=" + QString::fromUtf8(readFile(path));
            }
            return out;
        };

        // Pressing a selected tile drags the whole selection, once "b" has downloaded.
        backend.toggleSelected(0);
        backend.toggleSelected(1);
        backend.toggleSelected(2);
        backend.beginDragOut(1);
        QVERIFY(backend.dragOutPreparing());
        QCOMPARE(backend.dragOutCount(), 3);
        QTRY_COMPARE(launched.size(), 1);
        QVERIFY(!backend.dragOutPreparing());
        QCOMPARE(stagedFiles(0), QStringList({"IMG_0001.jpg=display-a", "IMG_0002.jpg=display-b",
                                              "IMG_0001_1.jpg=display-c"}));
        backend.endDragGesture(); // the release after the system drag ends changes nothing
        QVERIFY(!backend.noticeMessage().contains("Still downloading"));

        // An unselected tile drags only itself.
        backend.clearSelection();
        backend.beginDragOut(1);
        QTRY_COMPARE(launched.size(), 2);
        QCOMPARE(stagedFiles(1), QStringList({"IMG_0002.jpg=display-b"}));

        // Released while the files are being staged: no drag, and the copies are not kept.
        const auto batches = [&] {
            return QDir(backend.dragStagingRoot()).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        };
        const QStringList kept = batches();
        QCOMPARE(kept.size(), 2);
        backend.beginDragOut(1);
        backend.endDragGesture();
        QTest::qWait(300);
        QCOMPARE(launched.size(), 2);
        QTRY_COMPARE(batches(), kept);

        // Released before the download lands: a notice, and no drag when it does land.
        backend.clearNotice();
        backend.beginDragOut(3);
        QVERIFY(backend.dragOutPreparing());
        QTRY_VERIFY(QGuiApplication::overrideCursor() != nullptr); // off-thread lookup finished and download queued
        backend.endDragGesture();
        QVERIFY(!backend.dragOutPreparing());
        QVERIFY(backend.noticeMessage().contains("Still downloading"));
        QTRY_VERIFY(QFileInfo::exists(dir.filePath("cache/display/dd/ee/slow.jpg")));
        QTest::qWait(300);
        QCOMPARE(launched.size(), 2);
        // It kept downloading, so the next drag of it goes out.
        backend.beginDragOut(3);
        QTRY_COMPARE(launched.size(), 3);
        QCOMPARE(stagedFiles(2), QStringList({"IMG_0004.jpg=display-slow"}));

        // A failed download shows its reason and leaves nothing waiting.
        backend.beginDragOut(4);
        QTRY_COMPARE(backend.errorMessage(), QString("CDN said no"));
        QVERIFY(!backend.dragOutPreparing());
        QTest::qWait(100);
        QCOMPARE(launched.size(), 3);

        // Select All drags the whole view less the photos taken out; one taken out drags only itself.
        backend.clearNotice();
        backend.selectAll();
        backend.toggleSelected(4); // "bad" never downloads
        backend.beginDragOut(1);
        QCOMPARE(backend.dragOutCount(), 4);
        QTRY_COMPARE(launched.size(), 4);
        QCOMPARE(stagedFiles(3), QStringList({"IMG_0001.jpg=display-a", "IMG_0002.jpg=display-b",
                                              "IMG_0001_1.jpg=display-c", "IMG_0004.jpg=display-slow"}));
        backend.endDragGesture();
        backend.toggleSelected(3);
        backend.beginDragOut(3);
        QTRY_COMPARE(launched.size(), 5);
        QCOMPARE(stagedFiles(4), QStringList({"IMG_0004.jpg=display-slow"}));
    }

    // #152: one export ends in one message that counts every photo, whatever order the cached
    // copies, downloads and failures finish in.
    void backendExportReportsOneResult() {
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        // A failure, then successes.
        QString out = h.exportTo("one", {0, 1, 2});
        QTRY_COMPARE(backend.noticeMessage(), QString("Downloading 2 originals for export…"));
        QVERIFY(h.waitForFetch("original a") && h.waitForFetch("original b"));
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(h.sidecar("fail a"));
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("icloud|a original"));
        QCOMPARE(backend.errorMessage(), QString()); // still waiting for b
        QVERIFY(h.sidecar("ready b"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 2 of 3 photos. CDN said no"));
        QCOMPARE(filesIn(out), QStringList({"b.HEIC=original-b", "cached.HEIC=original-cached"}));

        // A success, then a failure. "a" can be tried again.
        out = h.exportTo("two", {3, 1});
        QVERIFY(h.waitForFetch("original c") && h.waitForFetch("original a", 2));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(filesIn(out), QStringList{"c.HEIC=original-c"});
        QVERIFY(backend.errorMessage().isEmpty());
        QVERIFY(h.sidecar("fail a"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 1 of 2 photos. CDN said no"));

        // Every photo fails.
        h.exportTo("three", {1, 4});
        QVERIFY(h.waitForFetch("original a", 3) && h.waitForFetch("original d"));
        QVERIFY(h.sidecar("fail a"));
        QVERIFY(h.sidecar("fail d"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 0 of 2 photos. CDN said no"));

        // Every photo works.
        h.exportTo("four", {0, 4});
        QVERIFY(h.waitForFetch("original d", 2));
        QVERIFY(h.sidecar("ready d"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported 2 photos"));
        QCOMPARE(backend.errorMessage(), QString());

        // One photo, by name.
        h.exportTo("five", {5});
        QVERIFY(h.waitForFetch("original e"));
        QVERIFY(h.sidecar("fail e"));
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t export single.heic. CDN said no"));
        out = h.exportTo("five", {5});
        QVERIFY(h.waitForFetch("original e", 2));
        QVERIFY(h.sidecar("ready e"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported single.heic"));
        QCOMPARE(filesIn(out), QStringList{"single.heic=original-e"});

        // The folder goes away before the download lands.
        out = h.exportTo("six", {0, 6});
        QVERIFY(h.waitForFetch("original f"));
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(QDir(out).removeRecursively());
        QVERIFY(h.sidecar("ready f"));
        QTRY_VERIFY2(backend.errorMessage().startsWith("Exported 1 of 2 photos. "), qPrintable(backend.errorMessage()));
    }

    void backendOverlappingExportsKeepTheirResults() {
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        // The same photo in two exports: one download serves both.
        const QString one = h.exportTo("one", {1, 2});
        const QString two = h.exportTo("two", {1, 3});
        QVERIFY(h.waitForFetch("original a", 2) && h.waitForFetch("original b") && h.waitForFetch("original c"));
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(filesIn(one), QStringList{"a.HEIC=original-a"});
        QTRY_COMPARE(filesIn(two), QStringList{"a.HEIC=original-a"});
        // The second export's success must not hide the first one's failure.
        QVERIFY(h.sidecar("fail b"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 1 of 2 photos. CDN said no"));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(backend.errorMessage(),
                     QString("Exported 1 of 2 photos. CDN said no\nExported 2 photos"));

        // Dismissed is dismissed: a later success is a plain notice.
        backend.clearNotice();
        h.exportTo("three", {0, 1});
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported 2 photos"));
        QCOMPARE(backend.errorMessage(), QString());

        // Into one folder, a name still being downloaded is taken.
        const QString shared = h.exportTo("shared", {4, 5});
        h.exportTo("shared", {4, 6});
        QVERIFY(h.waitForFetch("original d", 2));
        QVERIFY(h.sidecar("ready d"));
        QTRY_COMPARE(filesIn(shared), QStringList({"d.HEIC=original-d", "d_1.HEIC=original-d"}));
    }

    // #17: copies for other apps are private files of their own under the real name, and are
    // swept once nobody has touched them for a while. Nothing else in the shared root goes.
    void handoutCopiesArePrivateAndSweptByAge() {
        namespace handout = chitra::handout;
        QTemporaryDir dir(QStringLiteral("/dev/shm/chitra-test-XXXXXX")); // tmpfs: no reflinks to hide a shared inode
        if (!dir.isValid())
            QSKIP("needs a writable /dev/shm");
        const QString root = dir.filePath("root");
        QVERIFY(QDir().mkpath(root));
        const QString cached = dir.filePath("ab12.heic");
        QVERIFY(write(cached, "cached-bytes"));
        QVERIFY(QFile::setPermissions(cached, QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther));

        QString err;
        const QString first = handout::create(root, cached, "IMG 1; rm -rf $HOME.HEIC", &err);
        QVERIFY2(!first.isEmpty(), qPrintable(err));
        QCOMPARE(QFileInfo(first).fileName(), QString("IMG 1; rm -rf $HOME.HEIC"));
        QCOMPARE(readFile(first), QByteArray("cached-bytes"));
        struct stat st{};
        QCOMPARE(::stat(QFile::encodeName(first).constData(), &st), 0);
        QCOMPARE(st.st_nlink, nlink_t(1));
        QCOMPARE(st.st_mode & 0777, mode_t(0600));
        QCOMPARE(::stat(QFile::encodeName(QFileInfo(first).path()).constData(), &st), 0);
        QCOMPARE(st.st_mode & 0777, mode_t(0700));

        // The same photo again is another file; changing or deleting one leaves the rest alone.
        const QString second = handout::create(root, cached, "IMG 1; rm -rf $HOME.HEIC", &err);
        QVERIFY(second != first);
        QVERIFY(write(first, "edited"));
        QVERIFY(QFile::remove(second));
        QCOMPARE(readFile(cached), QByteArray("cached-bytes"));

        // A JPEG that iCloud named .HEIC opens as what it is.
        const QString jpeg = dir.filePath("cd34.heic");
        QVERIFY(write(jpeg, "\xFF\xD8\xFF\xE0jpeg"));
        const QString renamed = handout::create(root, jpeg, "IMG_2.HEIC", &err);
        QCOMPARE(QFileInfo(renamed).fileName(), QString("IMG_2.jpg"));

        // A failed copy says why and leaves nothing.
        const auto count = [&] { return QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size(); };
        QCOMPARE(count(), 3);
        QVERIFY(handout::create(root, dir.filePath("gone.heic"), "gone.heic", &err).isEmpty());
        QVERIFY(!err.isEmpty());
        QCOMPARE(count(), 3);
        handout::remove(second);
        QCOMPARE(count(), 2);

        // Age counts from the last change to the file, also one made in place: "first" was
        // edited a moment ago in an old directory.
        const auto age = [](const QString &path, qint64 hours) {
            const time_t then = QDateTime::currentSecsSinceEpoch() - hours * 3600;
            const timespec times[2] = {{then, 0}, {then, 0}};
            return ::utimensat(AT_FDCWD, QFile::encodeName(path).constData(), times, 0) == 0;
        };
        const QString other = root + "/someone-elses";
        const QString outside = dir.filePath("outside");
        QVERIFY(QDir().mkpath(other) && QDir().mkpath(outside) && write(outside + "/keep", "keep"));
        QVERIFY(QFile::link(outside, root + "/chitra-open-link"));
        QVERIFY(age(other, 100) && age(outside, 100));
        QVERIFY(age(QFileInfo(first).path(), 100));
        QVERIFY(age(renamed, 23) && age(QFileInfo(renamed).path(), 23));
        QCOMPARE(handout::prune(root), 0);
        QVERIFY(age(renamed, 25) && age(QFileInfo(renamed).path(), 25));
        QCOMPARE(handout::prune(root), 1);
        QVERIFY(!QFileInfo::exists(renamed));
        QCOMPARE(readFile(first), QByteArray("edited"));
        QVERIFY(QFileInfo::exists(other));
        QCOMPARE(readFile(outside + "/keep"), QByteArray("keep"));
    }

    // #17: Open with… gives the desktop's app chooser a copy of exactly the photo asked for.
    // Cancelling is silent; errors say why and the next try works.
    void openWithHandsTheOriginalToTheAppChooser() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        FakePortal portal(service);
        QVERIFY(portal.start());
        ExportHarness h;
        h.portalService = service;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;
        const auto copies = [&] {
            return QDir(h.dir.filePath("handout")).entryList(QDir::Dirs | QDir::NoDotAndDotDot).size();
        };
        const auto cachedBytes = [&] {
            chitra::CatalogDb db(h.dir.filePath("data/catalog.db"));
            if (!db.open())
                return QByteArray();
            chitra::CacheManager cache(&db, h.dir.filePath("cache"));
            return readFile(cache.lookupPath("icloud|cached", chitra::CacheTier::Original, false));
        };

        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 1);
        const FakePortal::Opened opened = portal.opened().at(0);
        QCOMPARE(QFileInfo(opened.path).fileName(), QString("cached.HEIC"));
        QCOMPARE(opened.bytes, QByteArray("original-cached"));
        QCOMPARE(opened.options.value("ask").toBool(), true);
        QVERIFY(!opened.writable);
        QVERIFY(opened.path.startsWith(h.dir.filePath("handout/")));
        // The other app edits, then deletes, its file.
        QVERIFY(write(opened.path, "edited by another app"));
        QCOMPARE(cachedBytes(), QByteArray("original-cached"));
        QVERIFY(QFile::remove(opened.path));
        QCOMPARE(cachedBytes(), QByteArray("original-cached"));
        QCOMPARE(copies(), 1); // only age removes what an app was given

        // Cancelled: no message, no copy left.
        portal.openResponse = 1;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 2);
        QTRY_COMPARE(copies(), 1);
        QCOMPARE(backend.errorMessage(), QString());
        QCOMPARE(backend.noticeMessage(), QString());

        // The chooser fails, then the call itself; then it works again.
        portal.openResponse = 2;
        backend.openWith(0);
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open cached.HEIC. The app chooser couldn’t be opened."));
        portal.openError = "Out of patience";
        backend.openWith(0);
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open cached.HEIC. Out of patience"));
        QTRY_COMPARE(copies(), 1);
        portal.openError.clear();
        portal.openResponse = 0;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 4);
        QCOMPARE(backend.errorMessage(), QString()); // the old failure is answered
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-cached"));

        // Not downloaded yet: fetched first. A failed download says so; trying again works.
        backend.openWith(1);
        QTRY_COMPARE(backend.noticeMessage(), QString("Downloading original to open it…"));
        QVERIFY(h.waitForFetch("original a"));
        QVERIFY(h.sidecar("fail a"));
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open a.HEIC. CDN said no"));
        backend.openWith(1);
        QVERIFY(h.waitForFetch("original a", 2));
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(portal.opened().size(), 5);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-a"));
        QCOMPARE(QFileInfo(portal.opened().last().path).fileName(), QString("a.HEIC"));

        // The newest request wins over one still downloading, and over an open chooser.
        portal.holdOpen = true;
        backend.openWith(2);
        backend.openWith(3);
        QVERIFY(h.waitForFetch("original c"));
        QVERIFY(h.sidecar("ready b"));
        QVERIFY(h.sidecar("ready c"));
        QTRY_COMPARE(portal.opened().size(), 6);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-c"));
        const QString earlier = portal.opened().last().path;
        const int closed = int(portal.closed().size());
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 7);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-cached"));
        QTRY_COMPARE(portal.closed().size(), closed + 1);
        // An app may have been chosen just before, with the portal's answer still on its way:
        // its copy must not vanish.
        QCOMPARE(readFile(earlier), QByteArray("original-c"));

        // Pressed again and again: one chooser, for the last one, and no pile of copies.
        const auto before = copies();
        for (int i = 0; i < 20; ++i)
            backend.openWith(i % 2);
        QTRY_COMPARE(portal.opened().size(), 8);
        QCOMPARE(portal.opened().last().bytes, QByteArray("original-a"));
        QTRY_COMPARE(copies(), before + 1);

        // The portal dies with the chooser open.
        backend.clearNotice();
        portal.stop();
        QTRY_COMPARE(backend.errorMessage(), QString("Couldn’t open a.HEIC. The app chooser couldn’t be opened."));
    }

    // #17: a download that can't arrive ends with a message instead of a wait, and works after
    // signing in again.
    void openWithOfflineSaysWhyAndRecovers() {
        const QString gone = "Couldn’t open a.HEIC. Sign in to iCloud to download this.";
        QList<QUrl> opened;
        ExportHarness h;
        h.openUrl = [&](const QUrl &url) { opened << url; return true; };
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        backend.openWith(1);
        QVERIFY(h.waitForFetch("original a"));
        QVERIFY(h.sidecar("auth session_expired"));
        QTRY_COMPARE(backend.errorMessage(), gone);
        backend.clearNotice();
        backend.openWith(1);
        QTRY_COMPARE(backend.errorMessage(), gone);
        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.openWith(1);
        QVERIFY(h.waitForFetch("original a", 2));
        QVERIFY(h.sidecar("ready a"));
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(readFile(opened.at(0).toLocalFile()), QByteArray("original-a"));

        // The sidecar crashes while it downloads: nothing opens when it is back.
        backend.openWith(2);
        QVERIFY(h.waitForFetch("original b"));
        QVERIFY(h.sidecar("crash now"));
        QVERIFY(h.waitForAuth("offline"));
        QTRY_VERIFY(!backend.errorMessage().isEmpty());
        QCOMPARE(opened.size(), 1);
    }

    // #17: without an app chooser the copy goes to the default app, and says so; with neither,
    // the message says what to install.
    void openWithoutAnAppChooserUsesTheDefaultApp() {
        const QString service = FakePortal::serviceName();
        if (service.isEmpty())
            QSKIP("no session bus");
        QList<QUrl> opened;
        bool openerWorks = true;
        ExportHarness h;
        h.portalService = service;
        h.openUrl = [&](const QUrl &url) { opened << url; return openerWorks; };
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;
        const QString sent = "No app chooser is available, so cached.HEIC was sent to its default app.";

        // No portal at all.
        backend.openWith(0);
        QTRY_COMPARE(backend.noticeMessage(), sent);
        QCOMPARE(opened.size(), 1);
        QCOMPARE(opened.at(0).fileName(), QString("cached.HEIC"));
        QCOMPARE(readFile(opened.at(0).toLocalFile()), QByteArray("original-cached"));

        // A portal without an app chooser for this desktop.
        FakePortal portal(service);
        portal.appChooser = false;
        QVERIFY(portal.start());
        backend.clearNotice();
        backend.openWith(0);
        QTRY_COMPARE(backend.noticeMessage(), sent);
        QCOMPARE(opened.size(), 2);

        openerWorks = false;
        backend.openWith(0);
        QTRY_VERIFY2(backend.errorMessage().contains("xdg-desktop-portal-gtk"), qPrintable(backend.errorMessage()));
        QTRY_VERIFY(!QFileInfo::exists(opened.last().toLocalFile()));

        // A backend is installed: the chooser opens without restarting the app.
        portal.appChooser = true;
        backend.openWith(0);
        QTRY_COMPARE(portal.opened().size(), 1);
        QCOMPARE(opened.size(), 3);
    }

    // Downloads that can no longer arrive end the export instead of leaving it waiting.
    void backendExportFinishesWhenICloudGoesAway() {
        const QString gone = "Sign in to iCloud to download this.";
        ExportHarness h;
        QVERIFY(h.init());
        chitra::Backend &backend = *h.backend;

        QString out = h.exportTo("expired", {0, 1});
        QVERIFY(h.waitForFetch("original a"));
        QTRY_COMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});
        QVERIFY(h.sidecar("auth session_expired"));
        QTRY_COMPARE(backend.errorMessage(), "Exported 1 of 2 photos. " + gone);
        QCOMPARE(filesIn(out), QStringList{"cached.HEIC=original-cached"});

        // Started while signed out: the sidecar would queue it until the next sign-in.
        backend.clearNotice();
        h.exportTo("still-expired", {0, 1});
        QTRY_COMPARE(backend.errorMessage(), "Exported 1 of 2 photos. " + gone);
        backend.clearNotice();
        h.exportTo("still-expired-single", {1});
        QTRY_COMPARE(backend.errorMessage(), "Couldn’t export single.heic. " + gone);

        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.clearNotice();
        h.exportTo("signed-out", {1, 2});
        QVERIFY(h.waitForFetch("original a", 2) && h.waitForFetch("original b"));
        backend.signOut();
        QTRY_COMPARE(backend.errorMessage(), "Exported 0 of 2 photos. " + gone);

        QVERIFY(h.sidecar("auth authenticated"));
        QVERIFY(h.waitForAuth("authenticated"));
        backend.clearNotice();
        h.exportTo("crashed", {1, 2});
        QVERIFY(h.waitForFetch("original a", 3) && h.waitForFetch("original b", 2));
        QVERIFY(h.sidecar("crash now"));
        QVERIFY(h.waitForAuth("offline"));
        QTRY_VERIFY2(backend.errorMessage().contains("Sync stopped unexpectedly"), qPrintable(backend.errorMessage()));
        QVERIFY2(backend.errorMessage().startsWith("Exported 0 of 2 photos. Can’t reach iCloud right now."), qPrintable(backend.errorMessage()));
    }

    void cachePathContainmentAndExportDotfileSanitization() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath("catalog.db");
        const QString cacheRoot = dir.filePath("cache");
        QDir().mkpath(cacheRoot);
        const QString outsideFile = dir.filePath("outside.txt");
        {
            QFile out(outsideFile);
            QVERIFY(out.open(QIODevice::WriteOnly));
            out.write("keep-me");
        }

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, cacheRoot);

        // Registering or looking up an escaping or absolute rel_path must fail and never delete outside files.
        QVERIFY(cache.registerExistingFile("esc1", chitra::CacheTier::Original, "../outside.txt").isEmpty());
        QVERIFY(cache.registerExistingFile("esc2", chitra::CacheTier::Original, outsideFile).isEmpty());
        db.recordCacheEntry("esc1", chitra::CacheTier::Original, "../outside.txt", 7, 1);
        db.recordCacheEntry("esc2", chitra::CacheTier::Display, outsideFile, 7, 2);
        QVERIFY(cache.lookupPath("esc1", chitra::CacheTier::Original, false).isEmpty());
        QVERIFY(cache.lookupPath("esc2", chitra::CacheTier::Display, false).isEmpty());
        QCOMPARE(cache.clearOriginalsTier(), 2);
        QVERIFY(QFileInfo::exists(outsideFile));

        // Remote filenames starting with '.' must not produce hidden dotfiles on export.
        QCOMPARE(chitra::sanitizeExportFilename(".bashrc", "asset-1"), QString("bashrc"));
        QCOMPARE(chitra::sanitizeExportFilename("...secret.jpg", "asset-1"), QString("secret.jpg"));
        QCOMPARE(chitra::sanitizeExportFilename("...", "asset-1"), QString("asset-1.jpg"));
        // Longer than a file system takes: cut between characters, extension kept.
        const QString cut = chitra::sanitizeExportFilename(QString::fromUtf8("🏔").repeated(100) + ".HEIC", "asset-1");
        QVERIFY(cut.toUtf8().size() <= 240 && cut.toUtf8().size() > 230);
        QCOMPARE(cut, QString::fromUtf8("🏔").repeated((cut.size() - 5) / 2) + ".HEIC");
        QVERIFY(chitra::sanitizeExportFilename("a." + QString(400, 'x'), "asset-1").size() <= 240);
    }

    // #528 / #537: a large cached selection's file and checksum lookups run off the GUI thread,
    // never querying SQLite on the GUI thread, and releasing early cancels cleanly.
    void dragLargeCachedSelectionRunsOffTheGuiThread() {
        constexpr int kCount = 5000;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const auto opts0 = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts0.dataDir) && QDir().mkpath(opts0.cacheDir));
        const QString dbPath = QDir(opts0.dataDir).filePath("catalog.db");
        const QString rel = QStringLiteral("originals/ab/cd/shared.jpg");
        const QString abs = QDir(opts0.cacheDir).filePath(rel);
        QVERIFY(QDir().mkpath(QFileInfo(abs).absolutePath()));
        QVERIFY(writeTestImage(abs, Qt::green, 32, 24));
        const qint64 bytes = QFileInfo(abs).size();
        QVERIFY(seedICloudCatalog(dbPath, {}));
        const QByteArray seq = "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < "
            + QByteArray::number(kCount) + "), p AS (SELECT i, printf('%05d', i) AS id FROM n) ";
        QVERIFY(execSql(dbPath, "BEGIN;"
            + seq + "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, thumb_checksum) "
            "SELECT 'icloud', 'm' || id, 'IMG_' || id || '.JPG', 'image', 32, 24, 'orig_' || id, 'th_' || id FROM p;"
            + seq + "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, added_epoch_ms) "
            "SELECT 'icloud', 'a' || id, 'PrimarySync', 'm' || id, 1765000000000 - i, 20261130 - i / 500, 1 FROM p;"
            + seq + "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) "
            "SELECT 'orig_' || id, 'original', '" + rel.toUtf8() + "', " + QByteArray::number(bytes) + ", 1 FROM p;"
            "COMMIT;"));

        QThreadPool *pool = nullptr;
        auto opts = opts0;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), kCount);
        QVERIFY(pool->waitForDone(10000));

        QList<QList<QUrl>> launched;
        backend.setDragLauncher([&](const QList<QUrl> &urls, const QImage &) { launched.push_back(urls); });

        struct Trace {
            QThread *gui = QThread::currentThread();
            std::atomic<int> guiSql{0};
        } trace;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *, void *) {
            auto *t = static_cast<Trace *>(ctx);
            if (QThread::currentThread() == t->gui)
                ++t->guiSql;
            return 0;
        }, &trace);
        const auto untrace = qScopeGuard([shared] { sqlite3_trace_v2(shared, 0, nullptr, nullptr); });

        backend.selectAll();
        QCOMPARE(backend.selectedCount(), kCount);

        backend.beginDragOut(0);
        QCOMPARE(trace.guiSql.load(), 0);
        QVERIFY(backend.dragOutPreparing());
        QCOMPARE(backend.dragOutCount(), kCount);
        // Releasing early cancels the lookup/staging cleanly without launching a drag.
        backend.endDragGesture();
        QVERIFY(!backend.dragOutPreparing());
        QVERIFY(pool->waitForDone(15000));
        QCoreApplication::processEvents();
        QCOMPARE(launched.size(), 0);

        // Full drag of a large cached selection completes off-thread and hands over all files.
        backend.beginDragOut(0);
        QCOMPARE(trace.guiSql.load(), 0);
        // The waits for 5,000 staged files guard against a hang, not a speed: a sanitizer build on
        // a busy runner has needed more than 20 s.
        constexpr int kStageAllMs = 90000;
        QTRY_COMPARE_WITH_TIMEOUT(launched.size(), 1, kStageAllMs);
        QCOMPARE(launched.at(0).size(), kCount);
        QCOMPARE(QFileInfo(launched.at(0).first().toLocalFile()).fileName(), QString("IMG_00000.JPG"));
        QCOMPARE(QFileInfo(launched.at(0).last().toLocalFile()).fileName(), QString("IMG_04999.JPG"));

        // #528: copying the same 5,000-photo cached selection also runs off the GUI thread,
        // with zero GUI-thread SQL, and puts all staged files on the clipboard.
        QGuiApplication::clipboard()->clear();
        backend.clearNotice();
        backend.copyAssetToClipboard();
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_VERIFY_WITH_TIMEOUT(QGuiApplication::clipboard()->mimeData()
                                     && QGuiApplication::clipboard()->mimeData()->urls().size() == kCount,
                                 kStageAllMs);
        QCOMPARE(backend.noticeMessage(), QString("Copied %1 photos").arg(QLocale().toString(kCount)));
        const QMimeData *copiedMime = QGuiApplication::clipboard()->mimeData();
        QCOMPARE(QFileInfo(copiedMime->urls().first().toLocalFile()).fileName(), QString("IMG_00000.JPG"));
        QCOMPARE(QFileInfo(copiedMime->urls().last().toLocalFile()).fileName(), QString("IMG_04999.JPG"));
    }

    // Only the original of an edited photo is here: a copy of it would lack the edits.
    void copyOfAnEditedPhotoIsNeverTheOriginal() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        const QString png = dir.filePath("o.png"), dbPath = dir.filePath("data/catalog.db");
        QVERIFY(writeTestImage(png, Qt::blue, 32, 24));
        QVERIFY(seedICloudCatalog(dbPath, syncRows("e", QDate(2026, 12, 1), 1, 1)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit';"));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("o-e-0000-000", chitra::CacheTier::Original, "png", readFile(png)).isEmpty());
        }
        chitra::Backend backend(backendOptions(dir));
        QTRY_COMPARE(backend.totalCount(), 1);
        QGuiApplication::clipboard()->clear();
        backend.copyAssetToClipboard(0);
        QTRY_VERIFY(!backend.errorMessage().isEmpty() || !backend.noticeMessage().isEmpty());
        QVERIFY(QGuiApplication::clipboard()->image().isNull());
    }

    // #537: video open, clipboard copy (photo & video), open-with, export and drag-out resolve
    // original/edited checksums via CatalogDb::getAsset on m_ioPool with zero GUI-thread SQL,
    // and a newer clipboard copy supersedes one whose lookup is still queued.
    void allChecksumDependentActionsResolveOffTheGuiThread() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache"))
                && QDir().mkpath(dir.filePath("out")) && QDir().mkpath(dir.filePath("handout")));
        const auto jpeg = [](QRgb color) {
            QImage img(24, 16, QImage::Format_RGB32);
            img.fill(color);
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            img.save(&buffer, "JPG");
            return bytes;
        };
        const QByteArray editBytes = jpeg(0xffd02040);
        const QByteArray origPhotoBytes = jpeg(0xff2040d0);
        const QByteArray origVideoBytes = QByteArray("video-original-bytes");
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            const auto make = [](const char *id, const char *name, const char *orig, quint8 flags, qint64 ts) {
                chitra::LightAsset a = lightAsset(id, 20261209, ts);
                a.sourceId = "icloud";
                a.filename = name;
                a.originalChecksum = orig;
                a.flags = flags;
                return a;
            };
            // Grid order newest first: 0 edited, 1 orig-photo, 2 orig-video.
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                make("edited", "IMG_E.JPG", "orig_e", chitra::FlagEdited, 1765000003000LL),
                make("orig-photo", "IMG_O.JPG", "orig_p", chitra::FlagNone, 1765000002000LL),
                make("orig-video", "CLIP.MOV", "orig_v", chitra::FlagVideo, 1765000001000LL),
            }));
            QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_cs' WHERE asset_id = 'edited';"));
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_cs", CacheTier::Display, "jpg", editBytes).isEmpty());
            QVERIFY(!cache.storeBytes("orig_e", CacheTier::Original, "JPG", origPhotoBytes).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p", CacheTier::Original, "JPG", origPhotoBytes).isEmpty());
            QVERIFY(!cache.storeBytes("orig_v", CacheTier::Original, "MOV", origVideoBytes).isEmpty());
        }

        QThreadPool *pool = nullptr;
        QList<QUrl> opened;
        auto opts = backendOptions(dir);
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        opts.openUrl = [&](const QUrl &u) { opened << u; return true; };
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QTRY_COMPARE(backend.totalCount(), 3);
        QVERIFY(pool->waitForDone(10000));

        // Grid snapshot holds neither editedChecksum nor originalChecksum in RAM.
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(backend.rowModel()->assetDetail(i).editedChecksum, QString());
            QCOMPARE(backend.rowModel()->assetDetail(i).originalChecksum, QString());
        }

        struct Trace {
            QThread *gui = QThread::currentThread();
            std::atomic<int> guiSql{0};
        } trace;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *, void *) {
            auto *t = static_cast<Trace *>(ctx);
            if (QThread::currentThread() == t->gui)
                ++t->guiSql;
            return 0;
        }, &trace);
        const auto untrace = qScopeGuard([shared] { sqlite3_trace_v2(shared, 0, nullptr, nullptr); });

        // 1. Video open resolves original_checksum off the GUI thread.
        backend.openViewer(2);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QCOMPARE(readFile(QUrl(backend.viewerMediaUrl()).toLocalFile()), origVideoBytes);
        backend.closeViewer();

        // 2. Clipboard copy resolves edited_checksum, original_checksum photo, and original_checksum video.
        QGuiApplication::clipboard()->clear();
        backend.copyAssetToClipboard(0);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        QVERIFY(QGuiApplication::clipboard()->image().pixelColor(4, 4).red() > 180);
        // A file manager gets the file too, but a chat or a document isn't offered it.
        QCOMPARE(QFileInfo(copiedFile()).fileName(), QString("IMG_E.jpg"));
        QCOMPARE(readFile(copiedFile()), editBytes);
        QVERIFY(!QGuiApplication::clipboard()->mimeData()->hasUrls());

        backend.clearNotice();
        backend.copyAssetToClipboard(1);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        QVERIFY(QGuiApplication::clipboard()->image().pixelColor(4, 4).blue() > 180);
        QCOMPARE(QFileInfo(copiedFile()).fileName(), QString("IMG_O.JPG"));
        QCOMPARE(readFile(copiedFile()), origPhotoBytes);

        backend.clearNotice();
        backend.copyAssetToClipboard(2);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied video to clipboard"));
        const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
        QVERIFY(mime && mime->urls().size() == 1);
        QCOMPARE(readFile(mime->urls().first().toLocalFile()), origVideoBytes);
        QCOMPARE(copiedFile(), mime->urls().first().toLocalFile());

        // 3. Superseded clipboard copy while m_ioPool is busy lands only the newer copy,
        // and cached video playback still opens without waiting for m_ioPool.
        QVERIFY(pool->waitForDone(10000));
        QSemaphore started, release;
        const auto unpark = qScopeGuard([&] { release.release(16); pool->waitForDone(10000); });
        const int workers = pool->maxThreadCount();
        for (int i = 0; i < workers; ++i)
            pool->start([&] { started.release(); release.tryAcquire(1, 10000); });
        QVERIFY(started.tryAcquire(workers, 10000));
        backend.openViewer(2);
        QTRY_VERIFY(backend.viewerMediaUrl().startsWith("file:"));
        QCOMPARE(readFile(QUrl(backend.viewerMediaUrl()).toLocalFile()), origVideoBytes);
        backend.closeViewer();
        backend.clearNotice();
        backend.copyAssetToClipboard(0); // red edited photo (queued, superseded)
        backend.copyAssetToClipboard(1); // blue original photo (winner)
        release.release(workers);
        QTRY_COMPARE(backend.noticeMessage(), QString("Copied photo to clipboard"));
        QVERIFY(pool->waitForDone(10000));
        QCoreApplication::processEvents();
        QVERIFY(QGuiApplication::clipboard()->image().pixelColor(4, 4).blue() > 180);

        // 4. Open with resolves original_checksum off the GUI thread.
        backend.openWith(1);
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(readFile(opened.first().toLocalFile()), origPhotoBytes);

        // 5. Export resolves original_checksum off the GUI thread.
        picker.nextSavePath = dir.filePath("out/IMG_O.JPG");
        backend.setFocusedIndex(1);
        backend.exportCurrentOrSelected();
        QCOMPARE(trace.guiSql.load(), 0);
        QTRY_COMPARE(readFile(dir.filePath("out/IMG_O.JPG")), origPhotoBytes);
    }

    // Builds a minimal valid little-endian TIFF EXIF block containing Make, Model,
    // Orientation, ExifIFD (DateTimeOriginal, PixelXDimension, PixelYDimension), and a GPS IFD
    // with latitude/longitude so preservation and privacy stripping can be asserted byte-for-byte.
    static QByteArray buildSyntheticExifTiff(quint16 orientation = 6, bool withGps = true) {
        QByteArray d;
        auto pushU16 = [&](quint16 v) { d.append(char(v & 0xFF)); d.append(char((v >> 8) & 0xFF)); };
        auto pushU32 = [&](quint32 v) {
            d.append(char(v & 0xFF)); d.append(char((v >> 8) & 0xFF));
            d.append(char((v >> 16) & 0xFF)); d.append(char((v >> 24) & 0xFF));
        };
        auto patchU32 = [&](int off, quint32 v) {
            d[off] = char(v & 0xFF); d[off + 1] = char((v >> 8) & 0xFF);
            d[off + 2] = char((v >> 16) & 0xFF); d[off + 3] = char((v >> 24) & 0xFF);
        };
        auto addEntry = [&](quint16 tag, quint16 type, quint32 count, quint32 valOrOff) {
            pushU16(tag); pushU16(type); pushU32(count); pushU32(valOrOff);
        };

        // Header: II*\0 + IFD0 offset (8)
        d.append("II*\0", 4);
        pushU32(8);

        // IFD0: Make(0x010F), Model(0x0110), Orientation(0x0112), ExifIFD(0x8769), [GPSIFD(0x8825)]
        const quint16 ifd0Count = withGps ? 5 : 4;
        pushU16(ifd0Count);
        const int makeOffPos = d.size() + 8;  addEntry(0x010F, 2, 6, 0);   // "Apple\0"
        const int modelOffPos = d.size() + 8; addEntry(0x0110, 2, 14, 0);  // "iPhone 16 Pro\0"
        addEntry(0x0112, 3, 1, orientation);
        const int exifPtrPos = d.size() + 8;  addEntry(0x8769, 4, 1, 0);
        int gpsPtrPos = -1;
        if (withGps) {
            gpsPtrPos = d.size() + 8;
            addEntry(0x8825, 4, 1, 0);
        }
        pushU32(0); // next IFD = 0

        patchU32(makeOffPos, quint32(d.size()));
        d.append("Apple\0", 6);
        patchU32(modelOffPos, quint32(d.size()));
        d.append("iPhone 16 Pro\0", 14);

        // ExifIFD: DateTimeOriginal(0x9003), PixelXDimension(0xA002), PixelYDimension(0xA003)
        patchU32(exifPtrPos, quint32(d.size()));
        pushU16(3);
        const int dtOffPos = d.size() + 8; addEntry(0x9003, 2, 20, 0);
        addEntry(0xA002, 4, 1, 120);
        addEntry(0xA003, 4, 1, 80);
        pushU32(0);
        patchU32(dtOffPos, quint32(d.size()));
        d.append("2025:09:12 14:30:05\0", 20);

        if (withGps) {
            patchU32(gpsPtrPos, quint32(d.size()));
            pushU16(2);
            // GPSLatitudeRef (0x0001): "N\0" inline
            addEntry(0x0001, 2, 2, quint32('N'));
            // GPSLatitude (0x0002): 3 rationals (37, 46, 29)
            const int latOffPos = d.size() + 8;
            addEntry(0x0002, 5, 3, 0);
            pushU32(0);
            patchU32(latOffPos, quint32(d.size()));
            pushU32(37); pushU32(1);
            pushU32(46); pushU32(1);
            pushU32(29); pushU32(1);
        }
        return d;
    }

    static QByteArray makeJpegWithExif(const QImage &img, const QByteArray &exifTiff) {
        QByteArray raw;
        QBuffer buf(&raw);
        buf.open(QIODevice::WriteOnly);
        img.save(&buf, "JPEG", 95);
        if (exifTiff.isEmpty())
            return raw;
        QByteArray seg;
        const quint16 len = quint16(2 + 6 + exifTiff.size());
        seg.append('\xFF'); seg.append('\xE1');
        seg.append(char((len >> 8) & 0xFF)); seg.append(char(len & 0xFF));
        seg.append("Exif\0\0", 6);
        seg.append(exifTiff);
        return raw.left(2) + seg + raw.mid(2);
    }

    static bool tiffHasTag(const QByteArray &tiff, quint16 wantTag) {
        if (tiff.size() < 8)
            return false;
        const bool le = tiff.startsWith(QByteArray("II*\0", 4));
        if (!le && !tiff.startsWith(QByteArray("MM\0*", 4)))
            return false;
        const auto *p = reinterpret_cast<const uchar *>(tiff.constData());
        const auto u16 = [&](int o) { return le ? quint16(p[o] | (p[o + 1] << 8)) : quint16((p[o] << 8) | p[o + 1]); };
        const auto u32 = [&](int o) {
            return le ? (quint32(p[o]) | (quint32(p[o + 1]) << 8) | (quint32(p[o + 2]) << 16) | (quint32(p[o + 3]) << 24))
                      : ((quint32(p[o]) << 24) | (quint32(p[o + 1]) << 16) | (quint32(p[o + 2]) << 8) | quint32(p[o + 3]));
        };
        const quint32 ifd0 = u32(4);
        if (ifd0 + 2 > quint32(tiff.size()))
            return false;
        const quint16 n = u16(int(ifd0));
        for (quint16 i = 0; i < n; ++i) {
            const int e = int(ifd0) + 2 + i * 12;
            if (e + 12 > tiff.size())
                return false;
            if (u16(e) == wantTag)
                return true;
        }
        return false;
    }

    static quint16 tiffOrientation(const QByteArray &tiff) {
        if (tiff.size() < 8)
            return 0;
        const bool le = tiff.startsWith(QByteArray("II*\0", 4));
        const auto *p = reinterpret_cast<const uchar *>(tiff.constData());
        const auto u16 = [&](int o) { return le ? quint16(p[o] | (p[o + 1] << 8)) : quint16((p[o] << 8) | p[o + 1]); };
        const auto u32 = [&](int o) {
            return le ? (quint32(p[o]) | (quint32(p[o + 1]) << 8) | (quint32(p[o + 2]) << 16) | (quint32(p[o + 3]) << 24))
                      : ((quint32(p[o]) << 24) | (quint32(p[o + 1]) << 16) | (quint32(p[o + 2]) << 8) | quint32(p[o + 3]));
        };
        const quint32 ifd0 = u32(4);
        const quint16 n = u16(int(ifd0));
        for (quint16 i = 0; i < n; ++i) {
            const int e = int(ifd0) + 2 + i * 12;
            if (u16(e) == 0x0112)
                return u16(e + 8);
        }
        return 0;
    }

    void exportImageFormatsSizingAndOrientation() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // Create a 120x80 landscape JPEG with EXIF Orientation=6 (90° CW -> displayed 80x120 portrait).
        QImage srcImg(120, 80, QImage::Format_RGB32);
        srcImg.fill(QColor(220, 40, 60));
        const QString srcJpg = dir.filePath("rotated.jpg");
        QVERIFY(write(srcJpg, makeJpegWithExif(srcImg, buildSyntheticExifTiff(6, true))));

        // Create a PNG with transparency so JPEG alpha-flattening vs PNG alpha preservation is verified.
        QImage alphaImg(64, 48, QImage::Format_ARGB32);
        alphaImg.fill(Qt::transparent);
        alphaImg.setPixelColor(10, 10, QColor(30, 120, 210, 255));
        const QString srcPng = dir.filePath("alpha.png");
        QVERIFY(alphaImg.save(srcPng, "PNG"));

        PhotoMeta meta;
        meta.title = "Sunset";
        meta.captureEpochMs = 1757687405000LL;
        meta.tzOffsetSec = 0;

        // 1. JPEG: auto-orients 120x80 (rot 6) -> 80x120, flattens transparent PNG onto white, downscales without upscaling.
        Options opt;
        opt.format = Format::Jpeg;
        opt.jpegQuality = 92;
        const QString outJpg = dir.filePath("out.jpg");
        VERIFY_EXPORTED(exportSingleImage(srcJpg, outJpg, opt, meta));
        QImage decodedJpg(outJpg);
        QCOMPARE(decodedJpg.size(), QSize(80, 120));
        QVERIFY(decodedJpg.pixelColor(40, 60).red() > 190);

        const QString outFlatJpg = dir.filePath("flat.jpg");
        VERIFY_EXPORTED(exportSingleImage(srcPng, outFlatJpg, opt, meta));
        QImage flatImg(outFlatJpg);
        QCOMPARE(flatImg.size(), QSize(64, 48));
        QVERIFY(flatImg.pixelColor(0, 0).red() > 240 && flatImg.pixelColor(0, 0).green() > 240 && flatImg.pixelColor(0, 0).blue() > 240);

        // Downscale to maxEdge 60 -> 40x60; never upscale when maxEdge 2048 > 120.
        opt.maxEdgePx = 60;
        const QString outSmall = dir.filePath("small.jpg");
        VERIFY_EXPORTED(exportSingleImage(srcJpg, outSmall, opt, meta));
        QCOMPARE(QImage(outSmall).size(), QSize(40, 60));

        opt.maxEdgePx = 2048;
        const QString outNoUpscale = dir.filePath("noupscale.jpg");
        VERIFY_EXPORTED(exportSingleImage(srcJpg, outNoUpscale, opt, meta));
        QCOMPARE(QImage(outNoUpscale).size(), QSize(80, 120));

        // 2. PNG: preserves transparency from RGBA source, outputs upright dimensions.
        opt.format = Format::Png;
        opt.maxEdgePx = 0;
        const QString outPng = dir.filePath("out.png");
        VERIFY_EXPORTED(exportSingleImage(srcPng, outPng, opt, meta));
        QImage decodedPng(outPng);
        QVERIFY(decodedPng.hasAlphaChannel());
        QCOMPARE(decodedPng.pixelColor(0, 0).alpha(), 0);
        QCOMPARE(decodedPng.pixelColor(10, 10), QColor(30, 120, 210, 255));

        // 3. TIFF: LZW lossless, round-trips pixels via QImageReader.
        opt.format = Format::Tiff;
        const QString outTiff = dir.filePath("out.tiff");
        VERIFY_EXPORTED(exportSingleImage(srcJpg, outTiff, opt, meta));
        QImage decodedTiff(outTiff);
        QCOMPARE(decodedTiff.size(), QSize(80, 120));
        QVERIFY(decodedTiff.pixelColor(40, 60).red() > 190);
        const QByteArray tiffBytes = readFile(outTiff);
        QVERIFY(tiffBytes.startsWith(QByteArray("II*\0", 4)) || tiffBytes.startsWith(QByteArray("MM\0*", 4)));

        // 4. PDF: Fit to photo, Letter, A4, plus multi-page combined PDF.
        opt.format = Format::Pdf;
        opt.pdfPageSize = PdfPageSize::Fit;
        const QString outPdfFit = dir.filePath("fit.pdf");
        VERIFY_EXPORTED(exportSingleImage(srcJpg, outPdfFit, opt, meta));
        const QColor red(220, 40, 60), green(40, 200, 80);
        PdfFile fit;
        QCOMPARE(parsePdf(readFile(outPdfFit), fit), QString());
        QCOMPARE(fit.pages.size(), 1);
        QCOMPARE(checkPage(fit.pages[0], {528, 792}, {80, 120}, red, 0), QString()); // 792pt long edge
        QVERIFY(fit.hasInfo);

        opt.pdfPageSize = PdfPageSize::A4;
        opt.includeMetadata = false;
        const QString outPdfA4 = dir.filePath("a4.pdf");
        VERIFY_EXPORTED(exportSingleImage(srcPng, outPdfA4, opt, meta));
        PdfFile a4;
        QCOMPARE(parsePdf(readFile(outPdfA4), a4), QString());
        QCOMPARE(a4.pages.size(), 1);
        // Landscape 64x48 turns the paper; the transparent corner is flattened onto white.
        QCOMPARE(checkPage(a4.pages[0], {841.89, 595.28}, {64, 48}, Qt::white, 36), QString());
        QVERIFY(!a4.hasInfo); // metadata stripped

        // Multi-page combined PDF: pages in the order added, each with its own picture.
        const QString srcGreen = dir.filePath("green.png");
        QVERIFY(solid(green, {90, 90}).save(srcGreen, "PNG"));
        opt.pdfPageSize = PdfPageSize::Letter;
        opt.includeMetadata = true;
        const QString outMulti = dir.filePath("combined.pdf");
        PdfDocumentExporter pdf;
        VERIFY_EXPORTED(pdf.begin(outMulti, opt, "Trip", meta.captureEpochMs, 0));
        VERIFY_EXPORTED(pdf.addImagePage(srcJpg));
        VERIFY_EXPORTED(pdf.addImagePage(srcPng));
        VERIFY_EXPORTED(pdf.addImagePage(srcGreen));
        QCOMPARE(pdf.pageCount(), 3);
        VERIFY_EXPORTED(pdf.finish());
        PdfFile multi;
        QCOMPARE(parsePdf(readFile(outMulti), multi), QString());
        QCOMPARE(multi.pages.size(), 3);
        QCOMPARE(checkPage(multi.pages[0], {612, 792}, {80, 120}, red, 36), QString());
        QCOMPARE(checkPage(multi.pages[1], {792, 612}, {64, 48}, Qt::white, 36), QString());
        QCOMPARE(checkPage(multi.pages[2], {612, 792}, {90, 90}, green, 36), QString());
    }

    void exportPreservesAndStripsExifAndLocationAcrossFormats() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        QImage srcImg(100, 60, QImage::Format_RGB32);
        srcImg.fill(QColor(40, 140, 200));
        const QString srcJpg = dir.filePath("with-gps.jpg");
        QVERIFY(write(srcJpg, makeJpegWithExif(srcImg, buildSyntheticExifTiff(6, true))));

        PhotoMeta meta;
        meta.captureEpochMs = 1757687405000LL;

        // 1. Default (includeMetadata=true, includeLocation=true): preserves EXIF + GPS, resets Orientation to 1.
        for (Format fmt : {Format::Jpeg, Format::Png, Format::Tiff}) {
            Options opt;
            opt.format = fmt;
            opt.includeMetadata = true;
            opt.includeLocation = true;
            const QString out = dir.filePath("keep." + formatExtension(fmt));
            VERIFY_EXPORTED(exportSingleImage(srcJpg, out, opt, meta));
            QCOMPARE(QImage(out).size(), QSize(60, 100)); // rotated upright

            if (fmt == Format::Jpeg) {
                const QByteArray tiff = extractExifTiffBlock(out);
                QVERIFY(!tiff.isEmpty());
                QCOMPARE(tiffOrientation(tiff), quint16(1));
                QVERIFY(tiffHasTag(tiff, 0x8825)); // GPS kept
                const chitra::ExifInfo exif = chitra::ExifReader::readFile(out);
                QCOMPARE(exif.cameraName(), QString("Apple iPhone 16 Pro"));
                QCOMPARE(exif.dateTimeOriginal, QString("2025:09:12 14:30:05"));
            } else if (fmt == Format::Png) {
                const QByteArray tiff = extractExifTiffBlock(out);
                QVERIFY(!tiff.isEmpty());
                QCOMPARE(tiffOrientation(tiff), quint16(1));
                QVERIFY(tiffHasTag(tiff, 0x8825));
                QVERIFY(tiff.contains("iPhone 16 Pro"));
            } else if (fmt == Format::Tiff) {
                const QByteArray tiffBytes = readFile(out);
                QVERIFY(tiffHasTag(tiffBytes, 0x8769)); // ExifIFD merged into TIFF IFD0
                QVERIFY(tiffHasTag(tiffBytes, 0x8825)); // GPSIFD merged into TIFF IFD0
                QVERIFY(tiffBytes.contains("iPhone 16 Pro"));
            }
        }

        // 2. Privacy mode: includeMetadata=true, includeLocation=false -> EXIF stays, GPS completely stripped.
        for (Format fmt : {Format::Jpeg, Format::Png, Format::Tiff}) {
            Options opt;
            opt.format = fmt;
            opt.includeMetadata = true;
            opt.includeLocation = false;
            const QString out = dir.filePath("nogps." + formatExtension(fmt));
            VERIFY_EXPORTED(exportSingleImage(srcJpg, out, opt, meta));
            QCOMPARE(QImage(out).size(), QSize(60, 100));

            if (fmt == Format::Jpeg || fmt == Format::Png) {
                const QByteArray tiff = extractExifTiffBlock(out);
                QVERIFY(!tiff.isEmpty());
                QVERIFY(!tiffHasTag(tiff, 0x8825)); // GPS removed
                QVERIFY(tiff.contains("iPhone 16 Pro"));
            } else {
                const QByteArray tiffBytes = readFile(out);
                QVERIFY(tiffHasTag(tiffBytes, 0x8769));
                QVERIFY(!tiffHasTag(tiffBytes, 0x8825));
                QVERIFY(tiffBytes.contains("iPhone 16 Pro"));
            }
        }

        // 3. Full strip: includeMetadata=false -> no EXIF or GPS anywhere.
        for (Format fmt : {Format::Jpeg, Format::Png, Format::Tiff}) {
            Options opt;
            opt.format = fmt;
            opt.includeMetadata = false;
            opt.includeLocation = true; // ignored when includeMetadata is false
            const QString out = dir.filePath("stripped." + formatExtension(fmt));
            VERIFY_EXPORTED(exportSingleImage(srcJpg, out, opt, meta));
            if (fmt == Format::Jpeg || fmt == Format::Png) {
                QVERIFY(extractExifTiffBlock(out).isEmpty());
            } else {
                const QByteArray tiffBytes = readFile(out);
                QVERIFY(!tiffHasTag(tiffBytes, 0x8769));
                QVERIFY(!tiffHasTag(tiffBytes, 0x8825));
                QVERIFY(!tiffBytes.contains("iPhone 16 Pro"));
            }
        }
    }

    void exportControllerHandlesEditedPhotosVideosAlbumsAndPersistence() {
        using chitra::CacheTier;
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("cache")) && QDir().mkpath(dir.filePath("out")));

        const auto makeImg = [](QColor color, QSize sz) {
            QImage img(sz, QImage::Format_RGB32);
            img.fill(color);
            return img;
        };
        const QByteArray editedJpg = makeJpegWithExif(makeImg(QColor(220, 40, 60), {80, 60}), buildSyntheticExifTiff(1, true));
        const QByteArray origJpg = makeJpegWithExif(makeImg(QColor(40, 60, 220), {100, 70}), buildSyntheticExifTiff(1, true));
        const QByteArray secondJpg = makeJpegWithExif(makeImg(QColor(40, 200, 80), {90, 90}), buildSyntheticExifTiff(1, false));
        const QByteArray videoBytes("fake-mp4-bytes");

        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));

            chitra::LightAsset a1 = lightAsset("p1", 20261209, 1765000000000LL);
            a1.filename = "IMG_001.HEIC";
            a1.originalChecksum = "orig_p1";
            chitra::LightAsset a2 = lightAsset("p2", 20261208, 1764900000000LL);
            a2.filename = "IMG_002.HEIC";
            a2.originalChecksum = "orig_p2";
            chitra::LightAsset v1 = lightAsset("v1", 20261207, 1764800000000LL);
            v1.filename = "CLIP_001.MOV";
            v1.originalChecksum = "orig_v1";
            v1.flags = chitra::FlagVideo;
            QVERIFY(fixtures::seedAssets(db, "icloud", {a1, a2, v1}));
            QVERIFY(execSql(dbPath,
                            "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_p1' WHERE asset_id = 'p1';"
                            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud', 'A1', 'PrimarySync', 'album', 'Vacation');"
                            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud', 'EMPTY', 'PrimarySync', 'album', 'Empty');"
                            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A1', 'p1');"
                            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A1', 'p2');"
                            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A1', 'v1');"));

            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_p1", CacheTier::Edited, "jpg", editedJpg).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p1", CacheTier::Original, "jpg", origJpg).isEmpty());
            QVERIFY(!cache.storeBytes("orig_p2", CacheTier::Original, "jpg", secondJpg).isEmpty());
            QVERIFY(!cache.storeBytes("orig_v1", CacheTier::Original, "mov", videoBytes).isEmpty());
        }

        FakeFilePicker picker;
        {
            chitra::Backend backend(backendOptions(dir), &picker);
            QTRY_COMPARE(backend.rowModel()->loadedCount(), 3);
            auto *exp = backend.exporter();
            QVERIFY(exp != nullptr);
            // Defaults: JPEG, metadata & location preserved, combined PDF Fit to photo.
            QCOMPARE(exp->format(), QString("jpeg"));
            QCOMPARE(exp->includeMetadata(), true);
            QCOMPARE(exp->includeLocation(), true);
            QCOMPARE(exp->combinePdf(), true);
            QCOMPARE(exp->pdfPageSize(), QString("fit"));

            // 1. Edited photo exported as PNG uses the edited file (red 80x60), NOT unedited Original (blue 100x70).
            backend.setFocusedIndex(0);
            exp->openForCurrentOrSelected();
            QVERIFY(exp->asking());
            QCOMPARE(exp->photoCount(), 1);
            QCOMPARE(exp->videoCount(), 0);
            exp->setFormat("png");
            exp->setIncludeLocation(false);
            const QString outPng = dir.filePath("out/IMG_001.png");
            picker.nextSavePath = outPng;
            exp->confirm();
            QVERIFY(!exp->asking());
            QTRY_VERIFY(QFileInfo::exists(outPng));
            QCOMPARE(QImage(outPng).size(), QSize(80, 60));
            QVERIFY(QImage(outPng).pixelColor(40, 30).red() > 190);
            QVERIFY(!tiffHasTag(chitra::exporting::extractExifTiffBlock(outPng), 0x8825)); // GPS stripped

            // 2. Video-only selection auto-selects Original without overwriting saved PNG preference.
            backend.setFocusedIndex(2);
            exp->openForCurrentOrSelected();
            QVERIFY(exp->asking());
            QVERIFY(exp->hasOnlyVideos());
            QCOMPARE(exp->format(), QString("original"));
            const QString outMov = dir.filePath("out/CLIP_001.MOV");
            picker.nextSavePath = outMov;
            exp->confirm();
            QTRY_COMPARE(readFile(outMov), videoBytes);

            // 3. Sidebar album export: mixed 2 photos + 1 video -> combined PDF of 2 pages named Vacation.pdf.
            exp->openForAlbum("icloud", "A1", "Vacation");
            QTRY_VERIFY(exp->asking());
            QCOMPARE(exp->format(), QString("png")); // saved photo format restored!
            QCOMPARE(exp->photoCount(), 2);
            QCOMPARE(exp->videoCount(), 1);
            exp->setFormat("pdf");
            const QString outPdf = dir.filePath("out/Vacation.pdf");
            picker.nextSavePath = outPdf;
            exp->confirm();
            QTRY_VERIFY(QFileInfo::exists(outPdf));
            QCOMPARE(picker.lastSuggestedName, QString("Vacation.pdf"));
            PdfFile vacation; // video skipped; the edited photo's page shows the edit
            QCOMPARE(parsePdf(readFile(outPdf), vacation), QString());
            QCOMPARE(vacation.pages.size(), 2);
            QCOMPARE(checkPage(vacation.pages[0], {792, 594}, {80, 60}, QColor(220, 40, 60), 0), QString());
            QCOMPARE(checkPage(vacation.pages[1], {792, 792}, {90, 90}, QColor(40, 200, 80), 0), QString());

            // 4. Empty album reports notice and doesn't open the dialog.
            backend.clearNotice();
            exp->openForAlbum("icloud", "EMPTY", "Empty");
            QTRY_COMPARE(backend.noticeMessage(), QString("This album has no photos to export."));
            QVERIFY(!exp->asking());
        }

        // 5. Persistence across Backend restart: last chosen format (pdf) and privacy (includeLocation=false) stick.
        {
            chitra::Backend backend(backendOptions(dir), &picker);
            QCOMPARE(backend.exporter()->format(), QString("pdf"));
            QCOMPARE(backend.exporter()->includeLocation(), false);
            QCOMPARE(backend.exporter()->includeMetadata(), true);
        }
    }
    // Location, the camera's embedded thumbnail (the photo before edits) and the MakerNote must
    // be gone from the file's bytes, not just unlinked.
    void exportLeavesNoHiddenMetadataBytes() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        ExifSpec spec = cameraSpec();
        spec.exif << bytesField(0x927C, "CHITRA-MAKERNOTE-SECRET");
        // Free text and tags of an app's own, where some camera apps repeat the coordinates.
        const QByteArray texts[] = {"caption 48.6135,2.3522", "comment 48.6135,2.3522", "app 48.6135,2.3522"};
        spec.ifd0 << asciiField(0x010E, texts[0]);
        spec.exif << bytesField(0x9286, texts[1]) << bytesField(0x9999, texts[2]) << asciiField(0xA434, "main lens");
        spec.thumbnail = "\xFF\xD8" "CHITRA-THUMBNAIL-SECRET" "\xFF\xD9";
        const QByteArray source = makeJpegWithExif(solid(Qt::darkCyan, {60, 40}), buildTiff(spec));
        QVERIFY(source.contains(latitudeBytes(true)) && source.contains("CHITRA-THUMBNAIL-SECRET")
                && source.contains("CHITRA-MAKERNOTE-SECRET"));
        QVERIFY(write(dir.filePath("in.jpg"), source));

        for (Format format : {Format::Jpeg, Format::Png, Format::Tiff, Format::Pdf}) {
            for (const bool location : {true, false}) {
                Options opt;
                opt.format = format;
                opt.includeLocation = location;
                const QString out = dir.filePath("out." + formatExtension(format));
                VERIFY_EXPORTED(exportSingleImage(dir.filePath("in.jpg"), out, opt, {}));
                const QByteArray bytes = readFile(out);
                const QByteArray what = (formatId(format) + (location ? " with location" : " without")).toUtf8();
                QVERIFY2(!bytes.contains("CHITRA-THUMBNAIL-SECRET"), what);
                QVERIFY2(!bytes.contains("CHITRA-MAKERNOTE-SECRET"), what);
                const bool keeps = location && format != Format::Pdf;
                QVERIFY2((bytes.contains(latitudeBytes(true)) || bytes.contains(latitudeBytes(false))) == keeps, what);
                if (!keeps) {
                    for (quint32 part : {kLatitude[0], kLatitude[2], kLatitude[4]})
                        QVERIFY2(!bytes.contains(num32(part, true)) && !bytes.contains(num32(part, false)), what);
                }
                for (const QByteArray &text : texts)
                    QVERIFY2(bytes.contains(text) == keeps, what + ": " + text);
                if (format != Format::Pdf) {
                    const ParsedTiff tiff = parseTiff(exifOf(bytes));
                    QVERIFY2(tiff.exif.value(0xA434).startsWith("main lens"), what);
                    QCOMPARE(tiff.next, 0u); // no IFD1
                    QVERIFY2(tiff.exif.contains(0x9003) && !tiff.exif.contains(0x927C), what);
                    QCOMPARE(tiff.ifd0.contains(0x8825), location);
                }
            }
        }
    }

    // Text a PNG carries (XMP, comments) can name a place: no format or setting passes it on.
    void exportDropsTextCarriedByTheImage() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        const QByteArray secrets[] = {"XML:com.adobe.xmp", "Comment", "ChitraSecretKey",
                                      "gps 48.6135,2.3522 xmp", "gps 48.6135,2.3522 note", "gps 48.6135 own"};
        QImage img = solid(Qt::darkGreen, {60, 40});
        for (int i = 0; i < 3; ++i)
            img.setText(QString::fromLatin1(secrets[i]), QString::fromLatin1(secrets[i + 3]));
        const QString src = dir.filePath("text.png");
        QVERIFY(img.save(src, "PNG"));
        for (const QByteArray &secret : secrets)
            QVERIFY2(readFile(src).contains(secret), secret);

        for (Format format : {Format::Jpeg, Format::Png, Format::Tiff, Format::Pdf}) {
            for (int toggles = 0; toggles < 4; ++toggles) {
                Options opt;
                opt.format = format;
                opt.includeMetadata = toggles & 1;
                opt.includeLocation = toggles & 2;
                const QString out = dir.filePath("out." + formatExtension(format));
                VERIFY_EXPORTED(exportSingleImage(src, out, opt, {}));
                const QByteArray bytes = readFile(out);
                for (const QByteArray &secret : secrets)
                    QVERIFY2(!bytes.contains(secret), formatId(format).toUtf8() + " kept " + secret);
                if (format != Format::Pdf) {
                    const QImage decoded(out);
                    QVERIFY(!decoded.isNull());
                    for (int i = 0; i < 3; ++i)
                        QCOMPARE(decoded.text(QString::fromLatin1(secrets[i])), QString());
                }
            }
        }
    }

    void exportedExifSizesMatchTheExportedPixels() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        ExifSpec spec = cameraSpec();
        spec.ifd0 = {asciiField(0x010F, "Apple"), shortField(0x0112, 6), longField(0x0100, 4000), longField(0x0101, 3000)};
        spec.exif << longField(0xA002, 4000) << longField(0xA003, 3000);
        const QString src = dir.filePath("in.jpg");
        QVERIFY(write(src, makeJpegWithExif(solid(Qt::gray, {120, 80}), buildTiff(spec))));

        for (Format format : {Format::Jpeg, Format::Png, Format::Tiff}) {
            for (const int maxEdge : {0, 60}) {
                Options opt;
                opt.format = format;
                opt.maxEdgePx = maxEdge;
                const QString out = dir.filePath("out." + formatExtension(format));
                VERIFY_EXPORTED(exportSingleImage(src, out, opt, {}));
                const QSize size = maxEdge ? QSize(40, 60) : QSize(80, 120);
                QCOMPARE(QImage(out).size(), size);
                const ParsedTiff tiff = parseTiff(exifOf(readFile(out)));
                QCOMPARE(int(tiff.number(tiff.ifd0.value(0x0100))), size.width());
                QCOMPARE(int(tiff.number(tiff.ifd0.value(0x0101))), size.height());
                QCOMPARE(int(tiff.number(tiff.exif.value(0xA002))), size.width());
                QCOMPARE(int(tiff.number(tiff.exif.value(0xA003))), size.height());
            }
        }
    }

    void exportKeepsBigEndianExifValues() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        const QString src = dir.filePath("in.jpg");
        QVERIFY(write(src, makeJpegWithExif(solid(Qt::gray, {60, 40}), buildTiff(cameraSpec(false)))));
        for (Format format : {Format::Jpeg, Format::Png, Format::Tiff}) {
            Options opt;
            opt.format = format;
            const QString out = dir.filePath("out." + formatExtension(format));
            VERIFY_EXPORTED(exportSingleImage(src, out, opt, {}));
            const ParsedTiff tiff = parseTiff(exifOf(readFile(out)));
            QCOMPARE(tiff.ifd0.value(0x010F), QByteArray("Apple\0", 6));
            QCOMPARE(tiff.ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));
            QCOMPARE(tiff.exif.value(0x9003), QByteArray("2025:09:12 14:30:05\0", 20));
            QCOMPARE(tiff.gps.value(0x0002), latitudeBytes(tiff.le)); // same numbers, the block's order
        }
    }

    void exportFindsExifBeyondEightMebibytesOfPng() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        const QByteArray png = pngWith(solid(Qt::gray, {60, 40}),
                                       pngChunk("fiLl", QByteArray(9 * 1024 * 1024, '\0'))
                                           + pngChunk("eXIf", buildTiff(cameraSpec())));
        QVERIFY(png.indexOf("eXIf") > 8 * 1024 * 1024);
        const QString src = dir.filePath("big.png");
        QVERIFY(write(src, png));
        const QString out = dir.filePath("out.jpg");
        VERIFY_EXPORTED(exportSingleImage(src, out, {}, {}));
        const ParsedTiff tiff = parseTiff(exifOf(readFile(out)));
        QCOMPARE(tiff.ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));
        QCOMPARE(tiff.gps.value(0x0002), latitudeBytes(tiff.le));
    }

    // A TIFF's metadata sits in the same directory as its pixel strips: only the former moves on.
    void exportTakesOnlyMetadataFromATiffSource() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QImage noise(100, 100, QImage::Format_RGB32);
        for (int y = 0; y < noise.height(); ++y)
            for (int x = 0; x < noise.width(); ++x)
                noise.setPixel(x, y, qRgb((x * 97 + y * 57) % 251, (x * 31 + y * y) % 241, (x * y + 13 * x) % 239));
        const QString jpg = dir.filePath("in.jpg"), src = dir.filePath("in.tiff");
        QVERIFY(write(jpg, makeJpegWithExif(noise, buildTiff(cameraSpec()))));
        Options toTiff;
        toTiff.format = Format::Tiff;
        VERIFY_EXPORTED(exportSingleImage(jpg, src, toTiff, {}));
        QVERIFY(readFile(src).size() > 4096);
        QCOMPARE(parseTiff(readFile(src)).ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));

        for (Format format : {Format::Jpeg, Format::Png}) {
            Options opt;
            opt.format = format;
            const QString out = dir.filePath("out." + formatExtension(format));
            VERIFY_EXPORTED(exportSingleImage(src, out, opt, {}));
            const QByteArray exif = exifOf(readFile(out));
            QVERIFY2(!exif.isEmpty() && exif.size() < 2048, qPrintable(QString::number(exif.size())));
            const ParsedTiff tiff = parseTiff(exif);
            QCOMPARE(tiff.ifd0.value(0x010F), QByteArray("Apple\0", 6));
            QCOMPARE(tiff.ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));
            QCOMPARE(tiff.exif.value(0x9003), QByteArray("2025:09:12 14:30:05\0", 20));
            QCOMPARE(tiff.gps.value(0x0002), latitudeBytes(tiff.le));
            QVERIFY(!tiff.ifd0.contains(0x0111) && !tiff.ifd0.contains(0x0117)); // strip offsets and sizes
        }
    }

    // JPEG holds 64 KB of EXIF: the large values go, the ones people look at stay.
    void exportFitsOversizedExifIntoAJpeg() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        ExifSpec spec = cameraSpec();
        spec.exif << bytesField(0x9286, QByteArray(40000, 'a')) << bytesField(0x9999, QByteArray(40000, 'b'))
                  << bytesField(0x999A, QByteArray(40000, 'c'));
        const QString src = dir.filePath("in.png");
        QVERIFY(write(src, pngWith(solid(Qt::gray, {60, 40}), pngChunk("eXIf", buildTiff(spec)))));
        const QString out = dir.filePath("out.jpg");
        VERIFY_EXPORTED(exportSingleImage(src, out, {}, {}));
        QCOMPARE(QImage(out).size(), QSize(60, 40));
        const ParsedTiff tiff = parseTiff(exifOf(readFile(out)));
        QCOMPARE(tiff.ifd0.value(0x010F), QByteArray("Apple\0", 6));
        QCOMPARE(tiff.ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));
        QCOMPARE(tiff.exif.value(0x9003), QByteArray("2025:09:12 14:30:05\0", 20));
    }

    void exportSurvivesMalformedExif_data() {
        QTest::addColumn<QByteArray>("exif");
        const QByteArray header("II*\0", 4);
        QTest::newRow("first directory past the end") << header + num32(0xFFFFFF00u, true);
        QTest::newRow("huge entry count") << header + num32(8, true) + num16(0xFFFF, true);
        QTest::newRow("huge value count")
            << header + num32(8, true) + num16(1, true) + num16(0x010F, true) + num16(5, true)
                   + num32(0xFFFFFFFFu, true) + num32(8, true) + num32(0, true);
        QTest::newRow("sub-directory past the end")
            << header + num32(8, true) + num16(2, true) + num16(0x8769, true) + num16(4, true) + num32(1, true)
                   + num32(0xFFFFFFF0u, true) + num16(0x8825, true) + num16(4, true) + num32(1, true)
                   + num32(100000, true) + num32(0, true);
        QTest::newRow("truncated table") << header + num32(8, true) + num16(5, true) + num16(0x010F, true);
        QTest::newRow("truncated value") << buildTiff(cameraSpec()).chopped(9);
    }

    void exportSurvivesMalformedExif() {
        using namespace chitra::exporting;
        QFETCH(QByteArray, exif);
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("in.jpg"), makeJpegWithExif(solid(Qt::gray, {60, 40}), exif)));
        QVERIFY(write(dir.filePath("in.png"), pngWith(solid(Qt::gray, {60, 40}), pngChunk("eXIf", exif))));
        for (const char *name : {"in.jpg", "in.png"}) {
            for (Format format : {Format::Jpeg, Format::Png, Format::Tiff}) {
                Options opt;
                opt.format = format;
                const QString out = dir.filePath("out." + formatExtension(format));
                VERIFY_EXPORTED(exportSingleImage(dir.filePath(name), out, opt, {}));
                QCOMPARE(QImage(out).size(), QSize(60, 40));
            }
        }
    }

    void exportTakesExifFromTheFirstFallbackThatHasIt() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        const QString src = dir.filePath("edit.png"), bare = dir.filePath("bare.jpg"), full = dir.filePath("full.jpg");
        ExifSpec rendered; // all that is left in a file iCloud rendered
        rendered.ifd0 = {shortField(0x0112, 1)};
        rendered.exif = {longField(0xA002, 60), longField(0xA003, 40)};
        QVERIFY(write(src, pngWith(solid(Qt::red, {60, 40}), pngChunk("eXIf", buildTiff(rendered)))));
        QVERIFY(solid(Qt::green, {30, 30}).save(bare, "JPEG"));
        QVERIFY(write(full, makeJpegWithExif(solid(Qt::blue, {90, 70}), buildTiff(cameraSpec()))));
        PhotoMeta meta;
        meta.exifFallbackPaths = {bare, full};
        const QString out = dir.filePath("out.jpg");
        VERIFY_EXPORTED(exportSingleImage(src, out, {}, meta));
        QCOMPARE(parseTiff(exifOf(readFile(out))).ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));
        const QImage result(out);
        QCOMPARE(result.size(), QSize(60, 40));
        QVERIFY(nearColor(result.pixelColor(30, 20), Qt::red));
    }

    void combinedPdfNamesKeepTheWholeAlbumTitle() {
        using chitra::exporting::suggestedCombinedPdfFilename;
        QCOMPARE(suggestedCombinedPdfFilename("Christmas 12/25"), QString("Christmas 12-25.pdf"));
        QCOMPARE(suggestedCombinedPdfFilename("Paris / London"), QString("Paris - London.pdf"));
        QCOMPARE(suggestedCombinedPdfFilename(""), QString("Photos.pdf"));
        QCOMPARE(suggestedCombinedPdfFilename("a\\b"), QString("a-b.pdf"));
    }

    void batchExportNumbersEqualNamesWithoutOverwriting_data() {
        QTest::addColumn<QString>("format");
        QTest::addColumn<QString>("ending");
        QTest::newRow("converted") << "png" << ".png";
        QTest::newRow("original") << "original" << ".HEIC";
    }

    void batchExportNumbersEqualNamesWithoutOverwriting() {
        QFETCH(QString, format);
        QFETCH(QString, ending);
        ConvertHarness h;
        QVERIFY(seedPhotos(h.dir, {"r", "g", "b"}, {{"r", Qt::red}, {"g", Qt::green}, {"b", Qt::blue}}, "IMG_1.HEIC"));
        QVERIFY(h.start(3));
        const QString out = h.dir.filePath("out");
        QVERIFY(QDir().mkpath(out) && write(out + "/IMG_1" + ending, "keep me"));
        h.exportSelection({0, 1, 2}, format, out);
        QTRY_COMPARE(h.backend->noticeMessage(), QString("Exported 3 photos"));
        QCOMPARE(QDir(out).entryList(QDir::Files),
                 QStringList({"IMG_1" + ending, "IMG_1_1" + ending, "IMG_1_2" + ending, "IMG_1_3" + ending}));
        QCOMPARE(readFile(out + "/IMG_1" + ending), QByteArray("keep me"));
        const QColor colors[] = {Qt::red, Qt::green, Qt::blue};
        for (int i = 0; i < 3; ++i) {
            QImage img;
            QVERIFY(img.loadFromData(readFile(out + QStringLiteral("/IMG_1_%1").arg(i + 1) + ending)));
            QVERIFY(nearColor(img.pixelColor(32, 24), colors[i]));
        }
    }

    // The edit lives in the Display copy: a cached Original must not stand in for it.
    void exportKeepsBigEndianDoubles() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        const auto bytesOf = [](double v, bool le) {
            quint64 bits;
            memcpy(&bits, &v, 8);
            QByteArray b(8, '\0');
            le ? qToLittleEndian(bits, b.data()) : qToBigEndian(bits, b.data());
            return b;
        };
        ExifSpec spec = cameraSpec(false);
        spec.exif << Field{0x9999, 12, 2, bytesOf(1.0, false) + bytesOf(-273.15, false)};
        const QString src = dir.filePath("in.jpg"), out = dir.filePath("out.jpg");
        QVERIFY(write(src, makeJpegWithExif(solid(Qt::gray, {60, 40}), buildTiff(spec))));
        VERIFY_EXPORTED(exportSingleImage(src, out, {}, {}));
        const ParsedTiff tiff = parseTiff(exifOf(readFile(out)));
        QCOMPARE(tiff.exif.value(0x9999), bytesOf(1.0, tiff.le) + bytesOf(-273.15, tiff.le));
    }

    void exportFindsExifBehindALargeColourProfile() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QByteArray jpeg = makeJpegWithExif(solid(Qt::gray, {60, 40}), buildTiff(cameraSpec()));
        const QByteArray segment = QByteArray("\xFF\xED\xFF\xFF", 4) + QByteArray(0xFFFF - 2, 'x');
        jpeg.insert(2, segment.repeated(9)); // 590 KB
        const QString src = dir.filePath("in.jpg"), out = dir.filePath("out.jpg");
        QVERIFY(write(src, jpeg));
        VERIFY_EXPORTED(exportSingleImage(src, out, {}, {}));
        QCOMPARE(parseTiff(exifOf(readFile(out))).ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));
    }

    // The full size of the photo is never in memory, and the smaller one is as smooth as from it.
    void exportShrinksWhileDecoding() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QImage lines(4000, 3000, QImage::Format_RGB32);
        for (int y = 0; y < lines.height(); ++y) {
            auto *row = reinterpret_cast<QRgb *>(lines.scanLine(y));
            for (int x = 0; x < lines.width(); ++x)
                row[x] = x % 6 < 3 ? 0xff000000 : 0xffffffff;
        }
        const QString src = dir.filePath("in.jpg"), out = dir.filePath("out.png");
        QVERIFY(lines.save(src, "JPG", 95));
        Options opt;
        opt.format = Format::Png;
        opt.maxEdgePx = 460;
        const int limit = QImageReader::allocationLimit();
        QImageReader::setAllocationLimit(8); // MB; in full it takes 48
        const Result res = exportSingleImage(src, out, opt, {});
        QImageReader::setAllocationLimit(limit);
        QVERIFY2(res.ok, qPrintable(res.detail));
        const QImage result(out);
        QCOMPARE(result.size(), QSize(460, 345));
        for (int x = 20; x < 440; ++x) {
            const int gray = qGray(result.pixel(x, 170));
            QVERIFY2(gray > 90 && gray < 165, qPrintable(QStringLiteral("%1 at %2").arg(gray).arg(x)));
        }
    }

    // #892: 70 MP, over the 256 MB that Qt reads by default. The app's other readers keep that limit.
    void exportConvertsVeryLargePhotos() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        const QString src = dir.filePath("in.jpg"), out = dir.filePath("out.jpg"), pdf = dir.filePath("out.pdf");
        QVERIFY(solid(Qt::red, {20000, 3500}).save(src, "JPG", 60));
        const int limit = QImageReader::allocationLimit();
        const auto restore = qScopeGuard([&] { QImageReader::setAllocationLimit(limit); });
        allowLargePhotos();
        VERIFY_EXPORTED(exportSingleImage(src, out, {}, {}));
        QImageReader reader(out);
        QCOMPARE(reader.size(), QSize(20000, 3500));
        reader.setScaledSize({200, 35});
        QVERIFY(nearColor(reader.read().pixelColor(150, 20), Qt::red));
        Options opt;
        opt.format = Format::Pdf;
        VERIFY_EXPORTED(exportSingleImage(src, pdf, opt, {}));
        QVERIFY(readFile(pdf).contains("/Width 20000"));
        QVERIFY(chitra::CacheManager::decodeImage(src).isNull());
        QVERIFY(!chitra::CacheManager::decodeImage(src, {200, 35}).isNull());
        // Qt reads a JPEG at so many eighths of its size: 6/8 fits, but the smaller 18000 x 3150 needs it whole.
        QVERIFY(!chitra::CacheManager::decodeImage(src, {15000, 2625}).isNull());
        QVERIFY(chitra::CacheManager::decodeImage(src, {18000, 3150}).isNull());
        // It counts gray pixels as 32 bits.
        QVERIFY(solid(Qt::gray, {20000, 3500}).convertToFormat(QImage::Format_Grayscale8).save(src, "JPG", 60));
        QVERIFY(chitra::CacheManager::decodeImage(src).isNull());
    }

    void exportedPngIsCompressed() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        const QString src = dir.filePath("in.jpg"), out = dir.filePath("out.png");
        QVERIFY(solid(Qt::gray, {400, 300}).save(src, "JPG"));
        Options opt;
        opt.format = Format::Png;
        VERIFY_EXPORTED(exportSingleImage(src, out, opt, {}));
        QVERIFY2(QFileInfo(out).size() < 400 * 300 * 3 / 20, qPrintable(QString::number(QFileInfo(out).size())));
    }

    // A photo that this computer has no reader for (RAW or HEIC without their plugin).
    void convertedExportOfAnUnreadablePhotoUsesItsDisplayFile() {
        ConvertHarness h;
        QVERIFY(seedPhotos(h.dir, {"r"}, {{"r", Qt::blue}}, "SHOT.UNREADABLE"));
        QVERIFY(h.start(1));
        QVERIFY(solid(Qt::red, {50, 30}).save(h.dir.filePath("remote/display-r.png")));
        const QString out = h.dir.filePath("r.png");
        h.exportSelection({0}, "png", out);
        QVERIFY(h.fetched("display r"));
        QVERIFY(h.sidecar("ready r display"));
        QTRY_COMPARE(h.backend->noticeMessage(), QString("Exported r.png"));
        QVERIFY(nearColor(QImage(out).pixelColor(25, 15), Qt::red));
    }

    void exportMarksItsFilesAsUsed_data() {
        QTest::addColumn<QString>("format");
        QTest::newRow("converted") << "png";
        QTest::newRow("combined pdf") << "pdf";
        QTest::newRow("original") << "original";
    }

    // Else making room for the export's downloads evicts the files that still wait their turn.
    void exportMarksItsFilesAsUsed() {
        QFETCH(QString, format);
        ConvertHarness h;
        QVERIFY(seedPhotos(h.dir, {"a", "b", "c"}, {{"a", Qt::red}, {"b", Qt::green}, {"c", Qt::blue}}, "P.JPG"));
        const QString dbPath = h.dir.filePath("data/catalog.db");
        QVERIFY(execSql(dbPath, "UPDATE cache_entries SET last_access_epoch_ms = CASE cache_key WHEN 'orig_c' THEN 2 ELSE 1 END"));
        QVERIFY(h.start(3));
        const QString out = h.dir.filePath("out");
        QVERIFY(QDir().mkpath(out));
        h.exportSelection({0, 1}, format, format == "pdf" ? out + "/all.pdf" : out);
        QTRY_VERIFY(h.backend->noticeMessage().startsWith("Exported"));
        QTRY_COMPARE(scalarInt(dbPath, "SELECT COUNT(*) FROM cache_entries WHERE last_access_epoch_ms > 2"), 2);
        QCOMPARE(scalarInt(dbPath, "SELECT last_access_epoch_ms FROM cache_entries WHERE cache_key = 'orig_c'"), 2);
    }

    // A RAW photo is a TIFF inside, whose first image is a small preview.
    void exportRefusesTheTiffPreviewOfARawPhoto() {
        using namespace chitra::exporting;
        QTemporaryDir dir;
        QVERIFY(solid(Qt::red, {16, 12}).save(dir.filePath("a.tiff"), "TIFF"));
        QVERIFY(QFile::copy(dir.filePath("a.tiff"), dir.filePath("a.dng")));
        VERIFY_EXPORTED(exportSingleImage(dir.filePath("a.tiff"), dir.filePath("tiff.jpg"), {}, {}));
        const Result res = exportSingleImage(dir.filePath("a.dng"), dir.filePath("dng.jpg"), {}, {});
        QVERIFY(!res.ok && res.code == ErrorCode::DecodeFailed);
        QVERIFY(!QFileInfo::exists(dir.filePath("dng.jpg")));
    }

    // The desktop's file dialog may leave Chitra's window usable: what it was opened for stays.
    void aSecondExportWaitsForTheOpenFileDialog() {
        struct OpenPicker : FakeFilePicker {
            void saveFile(const QString &, const QString &) override { ++saveRequests; } // no answer yet
        } picker;
        QTemporaryDir dir;
        QVERIFY(seedPhotos(dir, {"a", "b"}, {{"a", Qt::red}, {"b", Qt::blue}}));
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 2);
        backend.setFocusedIndex(0);
        backend.exporter()->openForCurrentOrSelected();
        backend.exporter()->confirm();
        QCOMPARE(picker.saveRequests, 1);
        backend.setFocusedIndex(1);
        backend.exporter()->openForCurrentOrSelected();
        backend.exporter()->confirm();
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.saveRequests, 1);
        emit picker.savePathPicked(dir.filePath("a.jpg"));
        QTRY_COMPARE(backend.noticeMessage(), QString("Exported a.jpg"));
        QVERIFY(nearColor(QImage(dir.filePath("a.jpg")).pixelColor(5, 5), Qt::red));
    }

    // Neither the original nor the viewer's smaller copy stands in for the edit in full size (#678).
    void convertedExportOfAnEditWaitsForItsFullSize_data() {
        QTest::addColumn<QString>("format");
        QTest::newRow("png") << "png";
        QTest::newRow("jpg") << "jpg";
        QTest::newRow("combined pdf") << "pdf";
    }

    void convertedExportOfAnEditWaitsForItsFullSize() {
        QFETCH(QString, format);
        ConvertHarness h;
        if (format == "pdf") {
            QVERIFY(seedPhotos(h.dir, {"p", "q"}, {{"p", Qt::blue}, {"q", Qt::green}}));
            QVERIFY(execSql(h.dir.filePath("data/catalog.db"),
                            "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_p' WHERE asset_id = 'p'"));
            QVERIFY(h.start(2));
            QVERIFY(solid(Qt::red, {64, 48}).save(h.dir.filePath("remote/edited-p.png")));
            const QString out = h.dir.filePath("all.pdf");
            h.exportSelection({0, 1}, "pdf", out);
            QVERIFY(h.fetched("edited p"));
            QVERIFY(h.sidecar("ready p edited"));
            QTRY_VERIFY(QFileInfo::exists(out));
            PdfFile pdf;
            QCOMPARE(parsePdf(readFile(out), pdf), QString());
            QCOMPARE(pdf.pages.size(), 2);
            QCOMPARE(checkPage(pdf.pages[0], {792, 594}, {64, 48}, Qt::red, 0), QString());
            return;
        }
        QVERIFY(seedPhotos(h.dir, {"p"}, {{"p", Qt::blue}}));
        QVERIFY(execSql(h.dir.filePath("data/catalog.db"),
                        "UPDATE assets SET has_adjustments = 1, edited_checksum = 'edit_p'"));
        {
            const QString shown = h.dir.filePath("shown.jpg");
            QVERIFY(write(shown, makeJpegWithExif(solid(Qt::green, {20, 12}), buildTiff(cameraSpec()))));
            chitra::CatalogDb db(h.dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, h.dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("edit_p", chitra::CacheTier::Display, "jpg", readFile(shown)).isEmpty());
        }
        QVERIFY(h.start(1));
        QVERIFY(solid(Qt::red, {50, 30}).save(h.dir.filePath("remote/edited-p.png")));
        const QString out = h.dir.filePath("p." + format);
        h.exportSelection({0}, format, out);
        QVERIFY(h.fetched("edited p"));
        QVERIFY(!QFileInfo::exists(out));
        QVERIFY(h.sidecar("ready p edited"));
        QTRY_COMPARE(h.backend->noticeMessage(), QString("Exported p." + format));
        const QImage result(out);
        QCOMPARE(result.size(), QSize(50, 30));
        QVERIFY(nearColor(result.pixelColor(25, 15), Qt::red));
        if (format == "jpg") // the file has no camera, but the viewer's does
            QCOMPARE(parseTiff(exifOf(readFile(out))).ifd0.value(0x0110), QByteArray("iPhone 16 Pro\0", 14));
    }

    // Pages keep the selection's order whenever they arrive, and a page already on hand survives
    // the cache dropping its file while the others download.
    void combinedPdfKeepsItsPagesThroughDownloadsFailuresAndEviction() {
        ConvertHarness h;
        QVERIFY(seedPhotos(h.dir, {"late", "bad", "cached"}, {{"cached", Qt::red}}));
        QVERIFY(h.start(3));
        QVERIFY(solid(Qt::green, {64, 48}).save(h.dir.filePath("remote/original-late.png")));
        chitra::Backend &backend = *h.backend;
        QString cachedFile;
        {
            chitra::CatalogDb db(h.dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, h.dir.filePath("cache"));
            cachedFile = cache.lookupPath("orig_cached", chitra::CacheTier::Original, false);
        }
        QStringList errors; // each result message as it appears
        connect(&backend, &chitra::Backend::noticeChanged, this, [&] {
            const QString message = backend.errorMessage();
            if (!message.isEmpty() && (errors.isEmpty() || errors.last() != message))
                errors << message;
        });
        const QString out = h.dir.filePath("all.pdf");
        h.exportSelection({0, 1, 2}, "pdf", out);
        QVERIFY(h.fetched("original late") && h.fetched("original bad"));
        QCOMPARE(h.stagedPdfs().size(), 1);
        QVERIFY(QFile::remove(cachedFile));
        QVERIFY(h.sidecar("fail bad"));
        QVERIFY(h.sidecar("ready late"));
        QTRY_COMPARE(backend.errorMessage(), QString("Exported 2 of 3 photos. CDN said no"));
        QCOMPARE(errors, QStringList{"Exported 2 of 3 photos. CDN said no"});
        PdfFile pdf;
        QCOMPARE(parsePdf(readFile(out), pdf), QString());
        QCOMPARE(pdf.pages.size(), 2);
        QCOMPARE(checkPage(pdf.pages[0], {792, 594}, {64, 48}, Qt::green, 0), QString());
        QCOMPARE(checkPage(pdf.pages[1], {792, 594}, {64, 48}, Qt::red, 0), QString());
        QTRY_COMPARE(h.stagedPdfs(), QStringList());
    }

    void combinedPdfEndsWhenTheSessionDoes_data() {
        QTest::addColumn<QByteArray>("end");
        QTest::addColumn<bool>("hasPage");
        QTest::addColumn<QString>("message");
        const QString signIn = "Sign in to iCloud to download this.";
        QTest::newRow("expired, one page") << QByteArray("auth session_expired") << true
                                           << "Exported 1 of 2 photos. " + signIn;
        QTest::newRow("expired, no page") << QByteArray("auth session_expired") << false
                                          << "Couldn’t export all.pdf. " + signIn;
        QTest::newRow("sidecar gone") << QByteArray("crash now") << true
                                      << QString("Exported 1 of 2 photos. Can’t reach iCloud right now.");
    }

    void combinedPdfEndsWhenTheSessionDoes() {
        QFETCH(QByteArray, end);
        QFETCH(bool, hasPage);
        QFETCH(QString, message);
        ConvertHarness h;
        QMap<QString, QColor> cached;
        if (hasPage)
            cached.insert("a", Qt::red);
        QVERIFY(seedPhotos(h.dir, {"a", "b"}, cached));
        QVERIFY(h.start(2));
        const QString out = h.dir.filePath("all.pdf");
        h.exportSelection({0, 1}, "pdf", out);
        QVERIFY(h.fetched("original b"));
        QVERIFY(h.sidecar(end));
        QTRY_VERIFY2(h.backend->errorMessage().contains(message), qPrintable(h.backend->errorMessage()));
        QCOMPARE(h.backend->errorMessage().count("xport"), 1);
        QCOMPARE(QFileInfo::exists(out), hasPage);
        if (hasPage) {
            PdfFile pdf;
            QCOMPARE(parsePdf(readFile(out), pdf), QString());
            QCOMPARE(pdf.pages.size(), 1);
        }
        QTRY_COMPARE(h.stagedPdfs(), QStringList());
    }

    void exportControllerDropsAPendingAlbumWhenNothingElseIsTargeted() {
        QTemporaryDir dir;
        QVERIFY(seedPhotos(dir, {"a"}, {}));
        QVERIFY(execSql(dir.filePath("data/catalog.db"),
                        "INSERT INTO albums (source_id, album_id, zone_name, kind, title) "
                        "VALUES ('icloud', 'A1', 'PrimarySync', 'album', 'Trip'), ('icloud', 'E', 'PrimarySync', 'album', 'Empty');"
                        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A1', 'a')"));
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 1);
        backend.openAlbum("icloud", "E"); // nothing on screen to export
        QTRY_COMPARE(backend.rowModel()->totalAssets(), 0);
        auto *exporter = backend.exporter();
        exporter->openForAlbum("icloud", "A1", "Trip");
        QVERIFY(exporter->loading()); // the answer is queued to this thread
        QSignalSpy changed(exporter, &chitra::ExportController::changed);
        exporter->openForCurrentOrSelected();
        QVERIFY(!exporter->loading());
        QVERIFY(!exporter->asking());
        QCOMPARE(changed.size(), 1);
    }

    void albumExportLeavesOutFilesStillUploading() {
        QTemporaryDir dir;
        QVERIFY(seedPhotos(dir, {"a", "b"}, {}));
        const QString dbPath = dir.filePath("data/catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"upload", "upload", "Uploads", "{}", 0, 0}));
            chitra::LightAsset queued = lightAsset("u1", 20251009, 1760000000000LL);
            queued.sourceId = "upload";
            QVERIFY(fixtures::seedAssets(db, "upload", {queued}));
        }
        QVERIFY(execSql(dbPath,
                        "INSERT INTO albums (source_id, album_id, zone_name, kind, title) "
                        "VALUES ('icloud', 'A1', 'PrimarySync', 'album', 'Trip');"
                        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES "
                        "('icloud', 'A1', 'a'), ('icloud', 'A1', 'b'), ('upload', 'A1', 'u1')"));
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        backend.openAlbum("icloud", "A1");
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 3); // the placeholder is in the album
        auto *exporter = backend.exporter();
        exporter->openForAlbum("icloud", "A1", "Trip");
        QTRY_VERIFY(exporter->asking());
        QCOMPARE(exporter->photoCount(), 2);
        QCOMPARE(backend.noticeMessage(), QString("Skipped 1 files still uploading to iCloud."));
    }
};

CHITRA_TEST_CLASS(ExportTests)

#include "chitra_tests_export.moc"
