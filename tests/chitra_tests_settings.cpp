// Core tests: settings. Run with `chitra_tests SettingsTests [testFunction...]`.
#include "chitra_test_support.h"
#include "catchup.h"
#include "cli.h"
#include "infopanel.h"
#include "syncbridge.h"
#include "thumbimageprovider.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

class SettingsTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void appIconDrawsTheLotusWithQtSvg() {
        // main.cpp's fallback window icon, drawn by qt6-svg's icon engine: the renderer
        // Omarchy's shell draws app icons with too. Points from share/chitra.svg's geometry.
        const QIcon icon(":/chitra.svg");
        QVERIFY(!icon.isNull());
        const QImage image = icon.pixmap(QSize(512, 512)).toImage().convertToFormat(QImage::Format_ARGB32);
        QCOMPARE(image.size(), QSize(512, 512));
        const auto near = [&](QPoint at, QColor want) {
            const QColor got = image.pixelColor(at);
            return got.alpha() == 255 && std::abs(got.red() - want.red()) <= 12
                && std::abs(got.green() - want.green()) <= 12 && std::abs(got.blue() - want.blue()) <= 12;
        };
        QVERIFY(near({256, 100}, QColor(241, 150, 125)));  // a front petal
        QVERIFY(near({153, 153}, QColor(236, 183, 172)));  // a paler petal behind
        QVERIFY(near({122, 122}, QColor(242, 147, 120)));  // its rim, at the tip
        QVERIFY(near({256, 170}, QColor(24, 20, 20)));     // the iris's dark rim
        QVERIFY(near({296, 226}, QColor(241, 210, 158)));  // its pale blades
        QVERIFY(near({216, 286}, QColor(241, 210, 158)));
        QVERIFY(near({256, 256}, QColor(24, 20, 20)));     // and its opening
        for (const QPoint outside : {QPoint(10, 10), QPoint(420, 92), QPoint(256, 500)})
            QCOMPARE(image.pixelColor(outside).alpha(), 0);
        // Still a flower with a center at taskbar size, not an empty or blurred square.
        const QImage small = icon.pixmap(QSize(16, 16)).toImage().convertToFormat(QImage::Format_ARGB32);
        QCOMPARE(small.size(), QSize(16, 16));
        QCOMPARE(small.pixelColor(0, 0).alpha(), 0);
        QVERIFY(small.pixelColor(8, 8).lightness() < 100);  // dark heart
        for (const QPoint petal : {QPoint(8, 3), QPoint(3, 8)})
            QVERIFY(small.pixelColor(petal).alpha() == 255 && small.pixelColor(petal).red() > 200);
    }

    // #514: a choice in the UI shows at once and is saved on the I/O pool, never on the GUI
    // thread; one made just before quitting is saved too. Keys other code keeps stay.
    void appStateIsSavedOffTheGuiThread() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString path = QDir(opts.dataDir).filePath("settings.ini");
        // A file an earlier version left.
        QVERIFY(write(path, "[albums]\nsort_order=name_asc\n\n[index]\nsettled=abc\n\n[ui]\nheatmap_pinned=false\n"
                            "timeline_style=heatmap\ndays_tile_zoom=1.25\n"));
        QThreadPool *pool = nullptr;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        {
            chitra::Backend backend(opts, new FakeFilePicker);
            QCOMPARE(backend.albumSortOrder(), QString("name_asc"));
            QCOMPARE(backend.timelineStyle(), QString("heatmap"));
            QCOMPARE(backend.heatmapPinned(), false);
            QCOMPARE(backend.daysTileZoom(), 1.25);

            QVERIFY(pool->waitForDone(10000));
            QSemaphore started, release;
            const auto unpark = qScopeGuard([&] {
                release.release(64);
                pool->waitForDone(10000); // they use the semaphores
            });
            const int workers = pool->maxThreadCount();
            for (int i = 0; i < workers; ++i)
                pool->start([&] { started.release(); release.tryAcquire(1, 20000); });
            QVERIFY(started.tryAcquire(workers, 10000));

            const QByteArray before = readFile(path);
            backend.setAlbumSortOrder("recent");
            backend.setTimelineStyle("fisheye");
            backend.setHeatmapPinned(true);
            backend.setSyncPaused(true);
            backend.setDaysTileZoom(1.5);
            backend.info()->toggle();
            QCOMPARE(backend.albumSortOrder(), QString("recent"));
            QCOMPARE(backend.timelineStyle(), QString("fisheye"));
            QTest::qWait(500); // past the save delay: with the pool busy, only this thread could write
            QCOMPARE(readFile(path), before);

            release.release(workers);
            const auto saved = [&path](const char *key) {
                return QSettings(path, QSettings::IniFormat).value(QLatin1String(key)).toString();
            };
            QTRY_COMPARE(saved("ui/timeline_style"), QString("fisheye"));
            QCOMPARE(saved("albums/sort_order"), QString("recent"));
            QCOMPARE(saved("ui/heatmap_pinned"), QString("true"));
            QCOMPARE(saved("icloud/sync_paused"), QString("true"));
            QCOMPARE(saved("ui/days_tile_zoom"), QString("1.5"));
            QCOMPARE(saved("ui/info_panel_open"), QString("true"));
            QCOMPARE(saved("index/settled"), QString("abc"));

            backend.setTimelineStyle("heatmap"); // and quit
        }
        chitra::Backend again(opts, new FakeFilePicker);
        QCOMPARE(again.timelineStyle(), QString("heatmap"));
        QCOMPARE(again.albumSortOrder(), QString("recent"));
        QVERIFY(again.syncPaused());
        QVERIFY(again.info()->isOpen());
        QCOMPARE(again.daysTileZoom(), 1.5);
    }

    // F0.4: config.toml, read with the environment over the file over the defaults.
    void configPrecedenceIsEnvironmentThenFileThenDefault() {
        namespace config = chitra::config;
        const QByteArray saved = qgetenv("CHITRA_ICLOUD_WRITES");
        qunsetenv("CHITRA_ICLOUD_WRITES");

        // F0.6: icloud.writes is on unless something turns it off.
        config::Values v = config::resolve(QString());
        QVERIFY(v.warnings.isEmpty());
        QCOMPARE(v.value("icloud.writes"), QVariant(true));
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(true));
        QCOMPARE(v.value("viewer.videos_start_muted"), QVariant(false));
        QVERIFY(v.value("cache.limit_gb").isNull()); // Auto

        const QString text = "# mine\n[icloud]\nwrites = false\n";
        v = config::resolve(text);
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        QCOMPARE(v.value("icloud.writes"), QVariant(false));

        qputenv("CHITRA_ICLOUD_WRITES", "on");
        QCOMPARE(config::resolve(text).value("icloud.writes"), QVariant(true));
        qputenv("CHITRA_ICLOUD_WRITES", "0");
        QCOMPARE(config::resolve(QString()).value("icloud.writes"), QVariant(false));
        qputenv("CHITRA_ICLOUD_WRITES", "");
        QCOMPARE(config::resolve(text).value("icloud.writes"), QVariant(false)); // empty doesn't count

        if (saved.isNull())
            qunsetenv("CHITRA_ICLOUD_WRITES");
        else
            qputenv("CHITRA_ICLOUD_WRITES", saved);
    }

    // #282: grid.default_view is the view a new Backend starts in (before any catalog load),
    // today's "days" when unset or invalid; the environment wins; changing it in the app
    // leaves the open view alone; reset goes back to "days" for the next start.
    void gridDefaultViewDecidesTheStartingView() {
        namespace config = chitra::config;
        const QByteArray savedEnv = qgetenv("CHITRA_GRID_VIEW");
        qunsetenv("CHITRA_GRID_VIEW");
        const auto restoreEnv = qScopeGuard([&] {
            if (!savedEnv.isNull())
                qputenv("CHITRA_GRID_VIEW", savedEnv);
        });
        const config::Setting *setting = config::find("grid.default_view");
        QVERIFY(setting && setting->type == config::Type::Choice);
        QCOMPARE(setting->choices, QStringList({"years", "months", "days", "all"}));
        QCOMPARE(setting->defaultValue, QVariant("days"));
        QVERIFY(config::defaultsText().contains("CHITRA_GRID_VIEW"));

        const auto startsIn = [&](const char *toml) {
            QTemporaryDir dir;
            auto opts = backendOptions(dir);
            if (!QDir().mkpath(opts.dataDir) || (toml && !writeConfig(opts, toml)))
                return QString("setup failed");
            chitra::Backend backend(opts, new FakeFilePicker);
            const QString view = backend.gridGranularity();
            if (backend.rowModel()->denseMode() != (view == "all"))
                return QString("dense mode out of step with ") + view;
            return view;
        };
        QCOMPARE(startsIn(nullptr), QString("days"));
        for (const char *view : {"years", "months", "days", "all"})
            QCOMPARE(startsIn(qPrintable(QString("[grid]\ndefault_view = \"%1\"\n").arg(view))), QString(view));
        QCOMPARE(startsIn("[grid]\ndefault_view = \"weeks\"\n"), QString("days"));
        QCOMPARE(startsIn("[grid]\ndefault_view = 3\n"), QString("days"));

        qputenv("CHITRA_GRID_VIEW", "Months ");
        QCOMPARE(startsIn("[grid]\ndefault_view = \"all\"\n"), QString("months"));
        qunsetenv("CHITRA_GRID_VIEW");

        // Settings changes never move the open view; reset restores the default for next time.
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(writeConfig(opts, "[grid]\ndefault_view = \"all\"\n"));
        {
            chitra::Backend backend(opts, new FakeFilePicker);
            QCOMPARE(backend.gridGranularity(), QString("all"));
            backend.setSetting("grid.default_view", QVariant());
            QTRY_VERIFY(!readFile(dir.filePath("config/chitra/config.toml")).contains("default_view"));
            QCOMPARE(backend.gridGranularity(), QString("all"));
            backend.setGridGranularity("years"); // a key press: never written back
            QTest::qWait(300);
            QVERIFY(!readFile(dir.filePath("config/chitra/config.toml")).contains("years"));
        }
        QCOMPARE(chitra::Backend(opts, new FakeFilePicker).gridGranularity(), QString("days"));
    }

    // #283: a choice setting accepts only its listed words, from config.toml and the
    // environment, and a wrong one warns and keeps the default.
    void configChoiceSettingsValidateTheirWords() {
        namespace config = chitra::config;
        const QByteArray saved = qgetenv("CHITRA_DRAG_FORMAT");
        qunsetenv("CHITRA_DRAG_FORMAT");

        const config::Setting *drag = config::find("drag.format");
        QVERIFY(drag && drag->type == config::Type::Choice);
        QCOMPARE(drag->choices, QStringList({"auto", "jpeg", "original"}));
        QCOMPARE(config::resolve(QString()).value("drag.format"), QVariant("auto"));
        QCOMPARE(config::resolve("[drag]\nformat = \"original\"\n").value("drag.format"), QVariant("original"));

        for (const char *bad : {"[drag]\nformat = \"png\"\n", "[drag]\nformat = \"JPEG\"\n", "[drag]\nformat = 1\n",
                                "[drag]\nformat = true\n"}) {
            const config::Values v = config::resolve(bad);
            QCOMPARE(v.value("drag.format"), QVariant("auto"));
            QCOMPARE(v.warnings.size(), 1);
            QVERIFY2(v.warnings.first().contains("drag.format must be one of auto, jpeg, original; using the default"),
                     qPrintable(v.warnings.first()));
            QVERIFY(v.warnings.first().contains("line 2"));
        }

        // The environment wins over the file, and a bad word is ignored with a warning.
        qputenv("CHITRA_DRAG_FORMAT", "jpeg");
        QCOMPARE(config::resolve("[drag]\nformat = \"original\"\n").value("drag.format"), QVariant("jpeg"));
        qputenv("CHITRA_DRAG_FORMAT", "gif");
        config::Values v = config::resolve("[drag]\nformat = \"original\"\n");
        QCOMPARE(v.value("drag.format"), QVariant("original"));
        QVERIFY(v.warnings.join('\n').contains("CHITRA_DRAG_FORMAT must be one of"));
        QVERIFY(!config::setByEnvironment(*drag)); // nothing usable in it, so nothing is locked
        {
            QTemporaryDir dir;
            chitra::Backend backend(backendOptions(dir), new FakeFilePicker);
            const auto lockedBy = [&] {
                for (const QVariant &entry : backend.settings())
                    if (entry.toMap().value("id") == "drag.format")
                        return entry.toMap().value("lockedBy").toString();
                return QStringLiteral("missing");
            };
            QCOMPARE(lockedBy(), QString());
            backend.setSetting("drag.format", "jpeg"); // not refused as locked
            QTRY_VERIFY(readFile(dir.filePath("config/chitra/config.toml")).contains("format = \"jpeg\""));
            qputenv("CHITRA_DRAG_FORMAT", "ORIGINAL ");
            QVERIFY(config::setByEnvironment(*drag));
            QCOMPARE(lockedBy(), QString("CHITRA_DRAG_FORMAT"));
            QCOMPARE(config::resolve(QString()).value("drag.format"), QVariant("original"));
        }
        if (saved.isNull())
            qunsetenv("CHITRA_DRAG_FORMAT");
        else
            qputenv("CHITRA_DRAG_FORMAT", saved);

        // Saving writes a quoted word; the default removes the line again.
        QString text = config::withValue(QString(), "drag.format", QVariant("jpeg"));
        QCOMPARE(text, QString("[drag]\nformat = \"jpeg\"\n"));
        QCOMPARE(config::resolve(text).value("drag.format"), QVariant("jpeg"));
        text = config::withValue(text, "drag.format", QVariant("original"));
        QCOMPARE(text, QString("[drag]\nformat = \"original\"\n"));
        QVERIFY(!config::withValue(text, "drag.format", QVariant("auto")).contains("format"));
        QVERIFY(config::defaultsText().contains("\n#format = \"auto\"\n"));
    }

    // #270: `chitra config --print-defaults`. The text may be left in place as config.toml
    // (#279), so as printed it sets nothing, and with its setting lines uncommented it
    // sets every setting to its default.
    void configDefaultsTextListsEverySettingCommentedOut() {
        namespace config = chitra::config;
        const QByteArray saved = qgetenv("CHITRA_ICLOUD_WRITES");
        qunsetenv("CHITRA_ICLOUD_WRITES");

        const QString text = config::defaultsText();
        for (const config::Setting &setting : config::schema()) {
            const QString key = setting.id.mid(setting.id.indexOf('.') + 1);
            QVERIFY2(text.contains(QStringLiteral("\n#%1 = ").arg(key)), qPrintable(setting.id));
            QVERIFY2(text.contains(QStringLiteral("[%1]\n").arg(setting.id.left(setting.id.indexOf('.')))),
                     qPrintable(setting.id));
            if (setting.env)
                QVERIFY2(text.contains(QString::fromLatin1(setting.env)), qPrintable(setting.id));
            QVERIFY2(setting.help, qPrintable(setting.id + " has no help text"));
            QVERIFY2(text.contains(QString::fromUtf8(setting.help)), qPrintable(setting.id));
        }

        // As printed: no setting, no warning.
        config::Values v = config::resolve(text);
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        QVERIFY(!v.readFailed);
        QCOMPARE(v.values, config::resolve(QString()).values);

        // Setting lines uncommented: every setting is in the file, at its default.
        QStringList lines;
        int uncommented = 0;
        static const QRegularExpression settingLine(QStringLiteral("^#(\\w+ = .*)$"));
        for (const QString &line : text.split('\n')) {
            const auto m = settingLine.match(line);
            lines << (m.hasMatch() ? m.captured(1) : line);
            uncommented += m.hasMatch();
        }
        QCOMPARE(uncommented, int(config::schema().size()));
        v = config::resolve(lines.join('\n'));
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        for (const config::Setting &setting : config::schema()) {
            if (setting.defaultValue.isNull()) // Auto: the line says 0, which means Auto
                QVERIFY2(!chitra::cachelimit::fixedBytes(v.value(setting.id)).has_value(), qPrintable(setting.id));
            else
                QCOMPARE(v.value(setting.id), setting.defaultValue);
        }

        // Preferences can still change a setting in the file as printed.
        const QString saved1 = config::withValue(text, "icloud.writes", false);
        QCOMPARE(config::resolve(saved1).value("icloud.writes"), QVariant(false));
        QVERIFY(config::resolve(saved1).warnings.isEmpty());

        if (saved.isNull())
            qunsetenv("CHITRA_ICLOUD_WRITES");
        else
            qputenv("CHITRA_ICLOUD_WRITES", saved);
    }

    // toml++ owns TOML syntax (Q31); these pin what Chitra does with what it reads. A
    // value of the wrong type or a setting Chitra doesn't have is a warning naming the
    // line, and that setting keeps its default while the rest still apply. A syntax error
    // means nothing in the file is used, and the read says so.
    void configReadsTomlAndWarnsAboutWhatItCantUse() {
        namespace config = chitra::config;
        // Any way TOML spells the same settings reads the same; CRLF line ends too.
        const QString good =
            "# Chitra settings\n"
            "cache.prepare_previews = false # dotted keys\n"
            "cache.limit_gb = 1_000\n"
            "icloud = { \"writes\" = false } # an inline table, a quoted key\n";
        for (const QString &text : {good, QString(good).replace("\n", "\r\n")}) {
            const config::Values v = config::resolve(text);
            QVERIFY2(v.warnings.isEmpty() && !v.readFailed, qPrintable(v.warnings.join('\n')));
            QCOMPARE(v.value("cache.prepare_previews"), QVariant(false));
            QCOMPARE(v.value("cache.limit_gb").toDouble(), 1000.0);
            QCOMPARE(v.value("icloud.writes"), QVariant(false));
        }
        QCOMPARE(chitra::cachelimit::fixedBytes(2.5), std::optional<qint64>(qint64(2.5 * chitra::cachelimit::kGiB)));

        const QString mistakes =
            "[icloud]\n"
            "writes = \"true\"\n" // 2: a string, not true or false
            "write = true\n" // 3: a typo
            "[cache]\n"
            "prepare_previews = false\n" // 5: still applies
            "limit_gb = -1\n" // 6: below the minimum
            "[[presets]]\n" // 7: not something Chitra reads
            "name = \"x\"\n"
            "[map]\n"
            "tiles_enabled = false\n"; // 10: not a setting (any more)
        config::Values v = config::resolve(mistakes);
        QVERIFY(!v.readFailed);
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(false));
        QVERIFY(v.value("cache.limit_gb").isNull());
        QCOMPARE(v.value("icloud.writes"), QVariant(false)); // fails closed, not the default
        QStringList lines;
        for (const QString &w : v.warnings)
            lines << w.section(':', 0, 0);
        QCOMPARE(lines, QStringList({"config.toml line 2", "config.toml line 3", "config.toml line 6",
                                     "config.toml line 7", "config.toml line 10"}));
        QVERIFY2(v.warnings.at(0).contains("icloud.writes must be true or false; read as false"), qPrintable(v.warnings.at(0)));
        QVERIFY2(v.warnings.at(1).contains("unknown setting icloud.write"), qPrintable(v.warnings.at(1)));
        QVERIFY2(v.warnings.at(2).contains("must be at least 0"), qPrintable(v.warnings.at(2)));
        QVERIFY2(v.warnings.at(4).contains("unknown setting map.tiles_enabled"), qPrintable(v.warnings.at(4)));
        QCOMPARE(config::resolve("[cache]\nlimit_gb = \"20\"\n").value("cache.limit_gb"), QVariant());
        QCOMPARE(config::resolve("[cache]\nlimit_gb = nan\n").value("cache.limit_gb"), QVariant());
        // The slideshow interval has a ceiling too, the one Preferences offers.
        v = config::resolve("[slideshow]\ninterval_s = 601\n");
        QCOMPARE(v.value("slideshow.interval_s"), QVariant(5.0));
        QVERIFY(v.warnings.size() == 1 && v.warnings.first().contains("slideshow.interval_s must be at most 600"));
        QCOMPARE(config::resolve("[slideshow]\ninterval_s = 600\n").value("slideshow.interval_s"), QVariant(600.0));

        // A syntax error: nothing in the file is used, and the read failed.
        // An [icloud] Chitra can't read as a table may hold writes = false too.
        v = config::resolve("[[icloud]]\nwrites = false\n");
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(v.warnings.size(), 1);

        // iCloud writes fail closed: the file may have turned them off.
        v = config::resolve("[icloud]\nwrites = true\n[cache]\nlimit_gb = 2 GB\n");
        QVERIFY(v.readFailed);
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(true)); // the rest: defaults
        QCOMPARE(v.warnings.size(), 1);
        QVERIFY2(v.warnings.first().startsWith("config.toml line 4:"), qPrintable(v.warnings.first()));
    }

    // Saving from the app changes one line and keeps everything else the user wrote.
    void configSavesOnlyTheChangedLine() {
        namespace config = chitra::config;
        const QString text =
            "# My Chitra\n"
            "[cache]   # the cache\n"
            "prepare_previews=false   # off on the train\n"
            "\n"
            "# writes\n"
            "[icloud]\n"
            "writes = true\n";
        QString out = config::withValue(text, "cache.prepare_previews", false);
        QCOMPARE(out, text); // no change, not even formatting
        out = config::withValue(text, "cache.limit_gb", 20.0);
        QCOMPARE(out, QString(text).replace("# off on the train\n", "# off on the train\nlimit_gb = 20\n"));
        out = config::withValue(out, "cache.limit_gb", 0.5);
        QVERIFY(out.contains("limit_gb = 0.5\n"));
        out = config::withValue(out, "cache.limit_gb", QVariant()); // Auto: back to the default
        QCOMPARE(out, text);
        out = config::withValue(text, "cache.prepare_previews", true); // the default removes the line
        QCOMPARE(out, QString(text).remove("prepare_previews=false   # off on the train\n"));
        // Dotted keys made the table: another dotted key joins them, not a [cache] header.
        out = config::withValue("cache.prepare_previews = false\n\n[icloud]\nwrites = true\n", "cache.limit_gb", 2.0);
        QCOMPARE(out, QString("cache.prepare_previews = false\ncache.limit_gb = 2\n\n[icloud]\nwrites = true\n"));
        out = config::withValue("# just a comment", "icloud.writes", false);
        QCOMPARE(out, QString("# just a comment\n\n[icloud]\nwrites = false\n"));
        // A value of the wrong type is replaced in place, keeping the comment after it.
        out = config::withValue("[cache]\nlimit_gb = \"lots\" # hmm\n", "cache.limit_gb", 5.0);
        QCOMPARE(out, QString("[cache]\nlimit_gb = 5 # hmm\n"));
        // A value spanning lines is replaced whole, and a new line never lands inside one.
        out = config::withValue("[cache]\nprepare_previews = \"\"\"\nno\n\"\"\" # hmm\n", "cache.prepare_previews", false);
        QCOMPARE(out, QString("[cache]\nprepare_previews = false # hmm\n"));
        out = config::withValue("[cache]\nnotes = \"\"\"\nhi\n\"\"\"\n", "cache.prepare_previews", false);
        QCOMPARE(out, QString("[cache]\nnotes = \"\"\"\nhi\n\"\"\"\nprepare_previews = false\n"));
        // Non-ASCII text before a value keeps its place (toml++ counts code points).
        out = config::withValue("[cache] # caché 😀\nlimit_gb = 3 # 😀😀\n", "cache.limit_gb", 4.0);
        QCOMPARE(out, QString("[cache] # caché 😀\nlimit_gb = 4 # 😀😀\n"));
        // What Chitra can't safely edit comes back unchanged, so the writer refuses it: a
        // file with a syntax error, or a value already named like the table.
        for (const char *refused : {"[cache]\nlimit_gb = 2 GB\n", "cache = { prepare_previews = false }\n",
                                    "cache = 1\n"}) {
            QCOMPARE(config::withValue(refused, "cache.limit_gb", 5.0), QString(refused));
            QCOMPARE(config::withValue(refused, "cache.prepare_previews", true), QString(refused));
        }
    }

    // #311: Preferences asks the writer whether a setting is still unsaved, from the GUI thread
    // while saves run on others. A save in progress holds the values it took: they count as
    // unsaved until it has finished, or a failure reported meanwhile would be dropped.
    void configWriterCountsASaveInProgressAsPending() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        // A named pipe as the file: the save's read waits until this thread opens the other
        // end, which tells the test, without a clock, that the save holds the values.
        const QByteArray path = QFile::encodeName(dir.filePath("config.toml"));
        QCOMPARE(::mkfifo(path.constData(), 0600), 0);
        config::Writer writer(QString::fromLocal8Bit(path), QString());
        QVERIFY(!writer.hasPending());
        writer.set("cache.limit_gb", 7.0);
        QVERIFY(writer.hasPending());

        bool saved = true;
        std::thread save([&] { saved = writer.flush(); });
        const int fd = ::open(path.constData(), O_WRONLY); // returns once the save is reading
        const bool pendingWhileSaving = writer.hasPending();
        // A file Chitra won't edit: the save fails, and the value waits again.
        const QByteArray text = "cache = { prepare_previews = false }\n";
        const bool wrote = fd >= 0 && ::write(fd, text.constData(), text.size()) == text.size();
        if (fd >= 0)
            ::close(fd);
        save.join();
        QVERIFY(wrote);
        QVERIFY(pendingWhileSaving);
        QVERIFY(!saved);
        QVERIFY(writer.hasPending());

        // Saved to a file that can be edited: nothing waits.
        QVERIFY(QFile::remove(QString::fromLocal8Bit(path)));
        QVERIFY(writer.flush());
        QVERIFY(!writer.hasPending());
        QVERIFY(config::readText(QString::fromLocal8Bit(path)).contains("limit_gb = 7"));
    }

    // The writer saves through a temporary file and rename: a save that fails leaves the
    // previous file whole, and a symlinked config.toml (dotfiles) keeps its link.
    void configWriterKeepsTheFileWholeAndFollowsSymlinks() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        const QString dotfiles = dir.filePath("dotfiles/chitra.toml");
        QVERIFY(QDir().mkpath(dir.filePath("dotfiles")) && QDir().mkpath(dir.filePath("config/chitra")));
        const QByteArray original = "# synced between machines\n";
        { QFile f(dotfiles); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(original); }
        const QString path = dir.filePath("config/chitra/config.toml");
        QVERIFY(QFile::link(dotfiles, path));

        config::Writer writer(path, QString());
        writer.set("cache.limit_gb", 3.0);
        writer.set("cache.limit_gb", 4.0); // the newest value wins
        QVERIFY(writer.flush());
        QVERIFY(QFileInfo(path).isSymLink());
        QCOMPARE(config::readText(dotfiles), QString(original) + "\n[cache]\nlimit_gb = 4\n");

        // The target's directory turns read-only: the save fails and says so, nothing changes.
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        writer.set("icloud.writes", false);
        QString error;
        QVERIFY(!writer.flush(&error));
        QVERIFY2(error.contains("Couldn't save"), qPrintable(error));
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(config::readText(dotfiles), QString(original) + "\n[cache]\nlimit_gb = 4\n");
        // The failed choice isn't dropped: the next save carries it.
        QVERIFY(writer.flush());
        QCOMPARE(config::readText(dotfiles), QString(original) + "\n[cache]\nlimit_gb = 4\n\n[icloud]\nwrites = false\n");

        // A writes value the writer can't replace (inline tables are left alone) reads as
        // false: turning writes on can't be saved there, so the save says so.
        {
            const QString inlineTable = dir.filePath("inline.toml");
            QVERIFY(write(inlineTable, "icloud = { writes = \"false\" }\n"));
            config::Writer inlineWriter(inlineTable, QString());
            inlineWriter.set("icloud.writes", true);
            QVERIFY(!inlineWriter.flush());
            QCOMPARE(config::readText(inlineTable), QString("icloud = { writes = \"false\" }\n"));
        }

        // A file with a syntax error is never edited: the save is refused and waits.
        const QByteArray unfinished = "[map]\nnotes = \"\"\"\nnot closed\n";
        { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate)); f.write(unfinished); }
        writer.set("cache.limit_gb", 8.0);
        QVERIFY(!writer.flush(&error));
        QVERIFY2(error.contains("can't safely edit"), qPrintable(error));
        QCOMPARE(config::readText(path), QString(unfinished));

        // A choice that couldn't be saved yet still counts when the file is read again.
        { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate)); f.write("[cache]\nlimit_gb = 4\n"); }
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        writer.set("cache.limit_gb", 9.0);
        QCOMPARE(writer.reload().value("cache.limit_gb").toDouble(), 9.0);
        QVERIFY(QFile::setPermissions(dir.filePath("dotfiles"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(writer.reload().value("cache.limit_gb").toDouble(), 9.0); // and now it's saved
        QCOMPARE(config::readText(path), QString("[cache]\nlimit_gb = 9\n"));
    }

    // Only a file that is really missing reads as "no settings": one that can't be reached
    // or decoded is a read failure, which is never saved over.
    void configReadFailuresAreNeverEmptyFiles() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        QString error;
        QCOMPARE(config::readText(dir.filePath("none.toml"), &error), QString());
        QVERIFY(error.isEmpty());
        QVERIFY(QFile::link(dir.filePath("gone.toml"), dir.filePath("link.toml")));
        config::readText(dir.filePath("link.toml"), &error); // a link to nothing
        QVERIFY(!error.isEmpty());
        error.clear();
        QVERIFY(QDir().mkpath(dir.filePath("closed")));
        QVERIFY(write(dir.filePath("closed/config.toml"), "[cache]\nlimit_gb = 9\n"));
        QVERIFY(QFile::setPermissions(dir.filePath("closed"), QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        config::readText(dir.filePath("closed/config.toml"), &error);
        QVERIFY(QFile::setPermissions(dir.filePath("closed"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY2(error.contains("can't be opened"), qPrintable(error));
        error.clear();
        // The same for a folder further up ($XDG_CONFIG_HOME itself): both levels look missing.
        QVERIFY(QDir().mkpath(dir.filePath("home/chitra")));
        QVERIFY(write(dir.filePath("home/chitra/config.toml"), "[cache]\nlimit_gb = 9\n"));
        QVERIFY(QFile::setPermissions(dir.filePath("home"), QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        config::readText(dir.filePath("home/chitra/config.toml"), &error);
        QVERIFY(QFile::setPermissions(dir.filePath("home"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY2(error.contains("can't be opened"), qPrintable(error));
        error.clear();
        config::readText(dir.filePath("none/deeper/config.toml"), &error); // missing all the way up
        QVERIFY2(error.isEmpty(), qPrintable(error));
        QVERIFY(write(dir.filePath("latin1.toml"), "# caf\xe9\n[cache]\nlimit_gb = 9\n"));
        config::readText(dir.filePath("latin1.toml"), &error);
        QVERIFY2(error.contains("UTF-8"), qPrintable(error));
        const config::Values v = config::load(dir.filePath("latin1.toml"), QString());
        QVERIFY(v.readFailed);
        // A character cut off at the very end is not UTF-8 either, not a shorter file.
        error.clear();
        QVERIFY(write(dir.filePath("cut.toml"), "[cache]\nlimit_gb = 9\n# caf\xc3"));
        QVERIFY(config::readText(dir.filePath("cut.toml"), &error).isEmpty());
        QVERIFY2(error.contains("UTF-8"), qPrintable(error));
        QVERIFY(config::load(dir.filePath("cut.toml"), QString()).readFailed);
    }

    // An upgrade moves the user's settings from settings.ini into config.toml once, never
    // losing one; the app's own state stays behind.
    void configMovesSettingsFromAnOldSettingsIni() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        const QString ini = dir.filePath("data/settings.ini"), path = dir.filePath("config/chitra/config.toml");
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        // Written the way the last release wrote it.
        {
            QFile f(ini);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write("[albums]\nsort_order=title\n\n"
                    "[cache]\nlimit_gb=20\nprepare_previews=false\nthumbnails_kept_since_day=20000\n\n"
                    "[icloud]\nsync_paused=true\nwrites=false\n\n"
                    "[map]\ntiles_enabled=false\n\n" // no longer a setting: left alone
                    "[ui]\ninfo_panel_open=true\n");
        }
        config::Values v = config::load(path, ini);
        QVERIFY2(v.warnings.isEmpty(), qPrintable(v.warnings.join('\n')));
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(false));
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(v.log.size(), 1);
        const QString moved = config::readText(path);
        QCOMPARE(moved, QString("[cache]\nlimit_gb = 20\nprepare_previews = false\n\n[icloud]\nwrites = false\n"));
        {
            QSettings s(ini, QSettings::IniFormat);
            for (const char *gone : {"cache/limit_gb", "cache/prepare_previews", "icloud/writes"})
                QVERIFY2(!s.contains(gone), gone);
            QCOMPARE(s.value("albums/sort_order").toString(), QString("title"));
            QCOMPARE(s.value("cache/thumbnails_kept_since_day").toInt(), 20000);
            QCOMPARE(s.value("icloud/sync_paused").toBool(), true);
            QCOMPARE(s.value("ui/info_panel_open").toBool(), true);
        }
        // Once only: the next start reads config.toml and changes nothing.
        v = config::load(path, ini);
        QVERIFY(v.log.isEmpty() && v.warnings.isEmpty());
        QCOMPARE(config::readText(path), moved);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
    }

    // A config.toml the user already wrote wins and keeps its text; a setting it gets wrong
    // keeps the old value in settings.ini until fixed; a save that fails removes nothing.
    void configMoveNeverLosesASetting() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        const QString ini = dir.filePath("data/settings.ini"), path = dir.filePath("config/chitra/config.toml");
        QVERIFY(QDir().mkpath(dir.filePath("data")) && QDir().mkpath(dir.filePath("config/chitra")));
        {
            QSettings s(ini, QSettings::IniFormat);
            s.setValue("cache/limit_gb", 20);
            s.setValue("icloud/writes", true);
            s.setValue("cache/prepare_previews", false);
        }
        const QString mine = "# mine\n[cache]\nlimit_gb = 50\n[icloud]\nwrites = \"yes\"\n";
        { QFile f(path); QVERIFY(f.open(QIODevice::WriteOnly)); f.write(mine.toUtf8()); }
        config::Values v = config::load(path, ini);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 50.0); // the file wins
        QCOMPARE(v.value("icloud.writes"), QVariant(false)); // the user's line decides: off, with a warning
        QCOMPARE(v.warnings.size(), 1);
        QCOMPARE(v.value("cache.prepare_previews"), QVariant(false)); // moved
        QCOMPARE(config::readText(path), QString(mine).replace("limit_gb = 50\n", "limit_gb = 50\nprepare_previews = false\n"));
        {
            QSettings s(ini, QSettings::IniFormat);
            QVERIFY(!s.contains("cache/limit_gb"));
            QVERIFY(!s.contains("cache/prepare_previews"));
            QVERIFY(!s.contains("icloud/writes")); // superseded by the line the user wrote
        }

        // A file with a syntax error takes no move: it stays as it is and settings.ini keeps
        // the key, but neither decides until the file can be read (see cacheLimitWaits...).
        QTemporaryDir open;
        const QString ini4 = open.filePath("settings.ini"), path4 = open.filePath("config.toml");
        { QSettings s(ini4, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); }
        { QFile f(path4); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("[map]\nnotes = \"\"\"\nunfinished\n"); }
        v = config::load(path4, ini4);
        QVERIFY(v.value("cache.limit_gb").isNull());
        QVERIFY(v.readFailed);
        QCOMPARE(v.warnings.size(), 1);
        QVERIFY2(v.warnings.first().contains("can't read the file"), qPrintable(v.warnings.join('\n')));
        QCOMPARE(config::readText(path4), QString("[map]\nnotes = \"\"\"\nunfinished\n"));
        QCOMPARE(QSettings(ini4, QSettings::IniFormat).value("cache/limit_gb").toInt(), 20);

        // A value already named like the table (an inline table) can't take a [cache] after
        // it: the move isn't made and settings.ini keeps the key.
        QTemporaryDir inlineDir;
        const QString ini5 = inlineDir.filePath("settings.ini"), path5 = inlineDir.filePath("config.toml");
        { QSettings s(ini5, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); }
        QVERIFY(write(path5, "cache = { prepare_previews = false }\n"));
        QCOMPARE(config::withValue("cache = { prepare_previews = false }\n", "cache.limit_gb", 2.0),
                 QString("cache = { prepare_previews = false }\n"));
        v = config::load(path5, ini5);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
        QCOMPARE(config::readText(path5), QString("cache = { prepare_previews = false }\n"));
        QCOMPARE(QSettings(ini5, QSettings::IniFormat).value("cache/limit_gb").toInt(), 20);

        // A save from the app supersedes the old key a move couldn't finish with, even a
        // reset to the default that leaves config.toml as it was.
        QTemporaryDir resetDir;
        const QString ini6 = resetDir.filePath("settings.ini"), path6 = resetDir.filePath("config.toml");
        { QSettings s(ini6, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); s.setValue("ui/heatmap_pinned", true); }
        QVERIFY(write(path6, "# mine\n"));
        config::Writer writer(path6, ini6);
        writer.set("cache.limit_gb", QVariant()); // Auto
        QVERIFY(writer.flush());
        QVERIFY(!QSettings(ini6, QSettings::IniFormat).contains("cache/limit_gb"));
        QVERIFY(QSettings(ini6, QSettings::IniFormat).contains("ui/heatmap_pinned"));
        QVERIFY(writer.reload().value("cache.limit_gb").isNull());
        QCOMPARE(config::readText(path6), QString("# mine\n"));

        // When settings.ini can't be changed, the old key would bring its value back at the
        // next start: the move says so, and a save from the app fails and is kept to retry.
        QTemporaryDir lockedDir;
        const QString data7 = lockedDir.filePath("data"), ini7 = data7 + "/settings.ini";
        const QString path7 = lockedDir.filePath("config.toml");
        QVERIFY(QDir().mkpath(data7));
        { QSettings s(ini7, QSettings::IniFormat); s.setValue("cache/limit_gb", 20); }
        QVERIFY(QFile::setPermissions(data7, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(data7, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        v = config::load(path7, ini7);
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 20.0);
        QVERIFY2(v.warnings.join('\n').contains("Couldn't remove the settings moved"), qPrintable(v.warnings.join('\n')));
        QVERIFY(v.log.isEmpty());
        QCOMPARE(config::readText(path7), QString("[cache]\nlimit_gb = 20\n"));
        config::Writer lockedWriter(path7, ini7);
        lockedWriter.set("cache.limit_gb", QVariant()); // Auto
        QString iniError;
        QVERIFY(!lockedWriter.flush(&iniError));
        QVERIFY2(iniError.contains("settings.ini"), qPrintable(iniError));
        QVERIFY(readFile(ini7).contains("limit_gb=20")); // on disk: QSettings caches its own removal
        QVERIFY(QFile::setPermissions(data7, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(lockedWriter.flush()); // the kept change goes through now
        QVERIFY(!readFile(ini7).contains("limit_gb"));
        QVERIFY(lockedWriter.reload().value("cache.limit_gb").isNull());

        // The user's choice written with a quoted key is still the user's choice.
        QTemporaryDir quoted;
        const QString ini3 = quoted.filePath("settings.ini"), path3 = quoted.filePath("config.toml");
        { QSettings s(ini3, QSettings::IniFormat); s.setValue("icloud/writes", true); }
        { QFile f(path3); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("[icloud]\n\"\\u0077rites\" = false\n"); }
        v = config::load(path3, ini3);
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QCOMPARE(config::readText(path3), QString("[icloud]\n\"\\u0077rites\" = false\n"));
        QVERIFY(!QSettings(ini3, QSettings::IniFormat).contains("icloud/writes"));

        // config.toml can't be saved (its directory is read-only): settings.ini keeps the
        // value, and it still applies for this run.
        QTemporaryDir second;
        const QString ini2 = second.filePath("settings.ini"), locked = second.filePath("locked");
        QVERIFY(QDir().mkpath(locked));
        { QSettings s(ini2, QSettings::IniFormat); s.setValue("cache/limit_gb", 7); }
        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        v = config::load(locked + "/config.toml", ini2);
        QVERIFY(QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QCOMPARE(v.value("cache.limit_gb").toDouble(), 7.0);
        QCOMPARE(v.warnings.size(), 1);
        QVERIFY2(v.warnings.first().contains("settings.ini keeps"), qPrintable(v.warnings.first()));
        QVERIFY(!QFileInfo::exists(locked + "/config.toml"));
        QCOMPARE(QSettings(ini2, QSettings::IniFormat).value("cache/limit_gb").toInt(), 7);

        // config.toml exists but can't be read: it's left alone and settings.ini keeps its
        // keys, but they don't apply meanwhile: the file may have changed them since, and an
        // old writes = true must not switch iCloud writes back on. Writes fail closed. (The
        // backend then evicts only for low disk: cacheLimitWaitsForAnUnreadableConfig.)
        { QSettings s(ini2, QSettings::IniFormat); s.setValue("icloud/writes", true); }
        const QString unreadable = second.filePath("unreadable.toml");
        { QFile f(unreadable); QVERIFY(f.open(QIODevice::WriteOnly)); f.write("[cache]\nlimit_gb = 9\n"); }
        QVERIFY(QFile::setPermissions(unreadable, QFileDevice::WriteOwner));
        v = config::load(unreadable, ini2);
        QVERIFY(QFile::setPermissions(unreadable, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QVERIFY(v.readFailed);
        QVERIFY(v.value("cache.limit_gb").isNull());
        QCOMPARE(v.value("icloud.writes"), QVariant(false));
        QVERIFY(QSettings(ini2, QSettings::IniFormat).value("icloud/writes").toBool());
        QVERIFY2(v.warnings.first().contains("Couldn't read"), qPrintable(v.warnings.join('\n')));
        QCOMPARE(config::readText(unreadable), QString("[cache]\nlimit_gb = 9\n"));
        QCOMPARE(QSettings(ini2, QSettings::IniFormat).value("cache/limit_gb").toInt(), 7);
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    // Secondary text is drawn in muted, so it has to read on the background
    // whatever the theme meant by it. The palettes are Omarchy's own.
    void themeMutedReadsOnTheBackground_data() {
        QTest::addColumn<QByteArray>("toml");
        QTest::addColumn<bool>("kept");
        QTest::newRow("rose-pine: light, pale muted")
            << QByteArray("mode = \"light\"\nbackground = \"#faf4ed\"\nforeground = \"#575279\"\nmuted = \"#cecacd\"\n") << false;
        QTest::newRow("catppuccin-latte: light, pale muted")
            << QByteArray("mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\nmuted = \"#acb0be\"\n") << false;
        QTest::newRow("flexoki-light: light, pale muted")
            << QByteArray("mode = \"light\"\nbackground = \"#FFFCF0\"\nforeground = \"#100F0F\"\nmuted = \"#B7B5AC\"\n") << false;
        QTest::newRow("light, soft foreground, no muted")
            << QByteArray("mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\n") << false;
        QTest::newRow("tokyo-night: dark, dim muted")
            << QByteArray("mode = \"dark\"\nbackground = \"#1a1b26\"\nforeground = \"#a9b1d6\"\nmuted = \"#414868\"\n") << false;
        QTest::newRow("starship: dark, readable muted is kept")
            << QByteArray("mode = \"dark\"\nbackground = \"#1c1c1e\"\nforeground = \"#f5f5f7\"\nmuted = \"#8e8e93\"\n") << true;
        QTest::newRow("light, readable muted is kept")
            << QByteArray("mode = \"light\"\nbackground = \"#f6f6f8\"\nforeground = \"#18181b\"\nmuted = \"#585862\"\n") << true;
    }

    void themeMutedReadsOnTheBackground() {
        QFETCH(QByteArray, toml);
        QFETCH(bool, kept);
        QTemporaryDir dir;
        QVERIFY(write(dir.filePath("colors.toml"), toml));
        const auto colors = Theme::readThemeColors(dir.filePath("colors.toml")).colors;
        const QColor bg = colors.value("background"), fg = colors.value("foreground"), muted = colors.value("muted");
        auto luminance = [](const QColor &c) {
            auto linear = [](double v) { return v <= .04045 ? v / 12.92 : std::pow((v + .055) / 1.055, 2.4); };
            return .2126 * linear(c.redF()) + .7152 * linear(c.greenF()) + .0722 * linear(c.blueF());
        };
        auto contrast = [&](const QColor &a, const QColor &b) {
            const double la = luminance(a), lb = luminance(b);
            return (std::max(la, lb) + .05) / (std::min(la, lb) + .05);
        };
        QVERIFY2(contrast(muted, bg) >= 4.5, qPrintable(QString("muted %1 on %2 is %3:1")
                                                            .arg(muted.name(), bg.name()).arg(contrast(muted, bg))));
        // Still quieter than primary text.
        QVERIFY2(contrast(muted, bg) < contrast(fg, bg), qPrintable(muted.name()));
        const QRegularExpression given("muted = \"(#[0-9a-fA-F]{6})\"");
        if (kept)
            QCOMPARE(muted, QColor(given.match(QString::fromUtf8(toml)).captured(1)));
    }

    // F0.8c: QML reads theme.colors in many bindings, so the map is built once per
    // palette and shared, and a theme switch still replaces it.
    void themeColorMapIsCachedUntilTheThemeChanges() {
        // Theme also watches its directory's parent. Directly in the temp directory that is
        // /tmp, where every file another build or test makes restarts the reload's wait: on a
        // busy machine the change below was never read (#515). One level down, nothing else writes.
        QTemporaryDir tmp;
        const QDir dir(tmp.filePath("current"));
        QVERIFY(dir.mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "accent = \"#112233\"\nbackground = \"#101010\"\n"));
        Theme theme(dir.path());
        const QVariantMap first = theme.colors();
        QCOMPARE(first.value("accent").value<QColor>(), QColor("#112233"));
        QCOMPARE(first.value("cyan").value<QColor>(), QColor("#7dcfff")); // fallback keys still present
        QVERIFY2(first.isSharedWith(theme.colors()), "colors() rebuilt the map on a plain read");

        QSignalSpy changed(&theme, &Theme::changed);
        QVERIFY(write(dir.path() + "/theme/colors.toml", "accent = \"#445566\"\nbackground = \"#fafafa\"\n"));
        QTRY_VERIFY(changed.count() >= 1);
        const QVariantMap second = theme.colors();
        QCOMPARE(second.value("accent").value<QColor>(), QColor("#445566"));
        QCOMPARE(second.value("background").value<QColor>(), QColor("#fafafa"));
        QVERIFY(!second.isSharedWith(first));
        QVERIFY(second.isSharedWith(theme.colors()));
        QCOMPARE(first.value("accent").value<QColor>(), QColor("#112233")); // old copies are untouched
    }

    // #515: Theme must not watch shared temp roots (/tmp) or starve its debounce
    // when unrelated files churn continuously in a watched parent directory.
    void themeReloadsDespiteTempAndParentChurn() {
        // 1. Churn in QDir::tempPath() while Theme watches a direct child temp dir.
        {
            QTemporaryDir dir;
            QVERIFY(QDir(dir.path()).mkpath("theme"));
            QVERIFY(write(dir.path() + "/theme/colors.toml", "accent = \"#112233\"\nbackground = \"#101010\"\n"));
            Theme theme(dir.path());
            QSignalSpy changed(&theme, &Theme::changed);

            const QString noise = QDir(QDir::tempPath()).filePath(
                QStringLiteral("chitra-theme-churn-%1").arg(QCoreApplication::applicationPid()));
            const auto cleanup = qScopeGuard([&] { QFile::remove(noise); });
            QTimer churn;
            churn.setInterval(15);
            connect(&churn, &QTimer::timeout, this, [&] {
                write(noise, "x");
                QFile::remove(noise);
            });
            churn.start();

            QVERIFY(write(dir.path() + "/theme/colors.toml", "accent = \"#445566\"\nbackground = \"#fafafa\"\n"));
            QTRY_VERIFY(changed.count() >= 1);
            QCOMPARE(theme.accent(), QColor("#445566"));
        }

        // 2. Churn in a legitimately watched parent (like ~/.local/state/omarchy).
        {
            QTemporaryDir dir;
            QVERIFY(QDir(dir.path()).mkpath("omarchy/current/theme"));
            const QString colors = dir.filePath("omarchy/current/theme/colors.toml");
            QVERIFY(write(colors, "accent = \"#112233\"\nbackground = \"#101010\"\n"));
            Theme theme(dir.filePath("omarchy/current"));
            QSignalSpy changed(&theme, &Theme::changed);

            const QString noise = dir.filePath("omarchy/unrelated");
            QTimer churn;
            churn.setInterval(15);
            connect(&churn, &QTimer::timeout, this, [&] {
                write(noise, "x");
                QFile::remove(noise);
            });
            churn.start();

            QVERIFY(write(colors, "accent = \"#778899\"\nbackground = \"#fafafa\"\n"));
            QTRY_VERIFY(changed.count() >= 1);
            QCOMPARE(theme.accent(), QColor("#778899"));
        }
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    // #450: hyprctl spawning slowly under load (>500 ms) must not be killed by the hang guard
    // and silently drop a configreloaded refresh.
    void themeWaitsForSlowHyprctlReload() {
        QTemporaryDir dir, hypr;
        const QString command = hypr.filePath("slow-hyprctl");
        QVERIFY(write(command, "#!/bin/bash\nsleep 0.7\ncat '" + hypr.path().toUtf8() + "/response.json'\n"));
        QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 12}"));

        Theme theme(dir.path(), nullptr, command);
        QTRY_COMPARE_WITH_TIMEOUT(theme.radius(), 12, 8000);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"option\": \"decoration:rounding\", \"int\": 8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    // #182: WheelScroller undoes Omarchy's touchpad scroll_factor of 0.4, and only a
    // factor Hyprland reports. One hyprctl batch answers both options, one JSON object
    // each, and is asked again when Hyprland reloads its config.
    void themeReadsHyprlandTouchpadScrollFactor() {
        QTemporaryDir dir, hypr;
        Theme plain(dir.path());
        QCOMPARE(plain.touchpadScrollFactor(), 1.0);

        const QString command = fakeHyprctl(hypr.path());
        // The shape Hyprland 0.5x prints for `hyprctl --batch "j/getoption ...;j/getoption ..."`.
        QVERIFY(write(hypr.filePath("response.json"),
                      "{\"option\": \"decoration:rounding\", \"int\": 4, \"set\": true }\n\n\n"
                      "{\"option\": \"input:touchpad:scroll_factor\", \"float\": 0.400000, \"set\": true }\n"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QSignalSpy colors(&theme, &Theme::changed);
        QSignalSpy factor(&theme, &Theme::touchpadScrollFactorChanged);
        QTRY_COMPARE(theme.touchpadScrollFactor(), 0.4);
        QCOMPARE(theme.radius(), 4);
        QCOMPARE(factor.count(), 1);
        QCOMPARE(colors.count(), 1); // the radius: a scroll factor redraws nothing
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);

        // Scroll factors it can't use leave the last good one: an older Hyprland without
        // the option, garbled JSON, nonsense numbers. Each reply also moves the radius,
        // which shows it has been read.
        const QList<QByteArray> unusable{
            "no such option",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": 0, \"set\": true }",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": -2, \"set\": true }",
            "{\"option\": \"input:touchpad:scroll_factor\", \"int\": 2, \"set\": true }",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": \"0.5\"}",
            "{\"option\": \"input:touchpad:scroll_factor\", \"float\": 0.5",
            "",
        };
        int radius = 4;
        for (const QByteArray &reply : unusable) {
            ++radius;
            QVERIFY(write(hypr.filePath("response.json"),
                          "{\"option\": \"decoration:rounding\", \"int\": " + QByteArray::number(radius) + "}\n\n\n"
                              + reply + "\n"));
            hyprland->write("configreloaded>>\n");
            hyprland->flush();
            QTRY_COMPARE(theme.radius(), radius);
            QVERIFY2(theme.touchpadScrollFactor() == 0.4, reply.constData());
        }
        QCOMPARE(factor.count(), 1);

        // Multi-line objects (older hyprctl) in any order, after a reload to stock 1.0.
        QVERIFY(write(hypr.filePath("response.json"),
                      "{\n    \"option\": \"input:touchpad:scroll_factor\",\n    \"float\": 1.000000,\n"
                      "    \"set\": false\n}\n\n{\n    \"option\": \"decoration:rounding\",\n    \"int\": 4\n}\n"));
        hyprland->write("configreloaded>>\n");
        hyprland->flush();
        QTRY_COMPARE(theme.touchpadScrollFactor(), 1.0);
        QCOMPARE(theme.radius(), 4);
        QCOMPARE(factor.count(), 2);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void translatorDetectsSystemLocale() {
        QTemporaryDir dir;
        for (const char *code : {"en", "da", "es", "no", "pt", "pt-BR", "zh-CN", "zh-TW", "ar"})
            QVERIFY(write(dir.path() + "/" + code + ".json", R"({"Save": "X"})"));

        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_CN")), dir.path()), QString("zh-CN"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_SG")), dir.path()), QString("zh-CN"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_TW")), dir.path()), QString("zh-TW"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_HK")), dir.path()), QString("zh-TW"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_Hans_TW")), dir.path()), QString("zh-CN"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("zh_Hant_CN")), dir.path()), QString("zh-TW"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("pt_BR")), dir.path()), QString("pt-BR"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("pt_PT")), dir.path()), QString("pt"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("es_ES")), dir.path()), QString("es"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("es_MX")), dir.path()), QString("es"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("nb_NO")), dir.path()), QString("no"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("ar_AE")), dir.path()), QString("ar"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("da_DK")), dir.path()), QString("da"));
        QCOMPARE(Translator::detectLanguageForLocale(QLocale(QStringLiteral("fi_FI")), dir.path()), QString("en"));
    }

    void translatorSpanishPluralCategory() {
        for (const QString &code : {QStringLiteral("es"), QStringLiteral("es-MX")}) {
            QCOMPARE(Translator::pluralCategory(code, 0), QString("other"));
            QCOMPARE(Translator::pluralCategory(code, 1), QString("one"));
            QCOMPARE(Translator::pluralCategory(code, 2), QString("other"));
            QCOMPARE(Translator::pluralCategory(code, 1000000), QString("many"));
        }
    }

    void monthLabelsFollowLocaleOrder() {
        const QDate date(2026, 12, 1);
        const QDate jan(2026, 1, 1);
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("en_US")), date, true), QString("December 2026"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("en_US")), date, false), QString("Dec 2026"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("ja_JP")), date, true), QString("2026年12月"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("zh_CN")), date, true), QString("2026年12月"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("zh_TW")), date, false), QString("2026年12月"));
        QCOMPARE(Translator::formatYearMonth(QLocale(QStringLiteral("ko_KR")), date, true), QString("2026년 12월"));
        // Non-CJK standalone month avoids genitive inflection in Slavic languages.
        const QString ruFull = Translator::formatYearMonth(QLocale(QStringLiteral("ru_RU")), date, true);
        QVERIFY2(ruFull.contains(QStringLiteral("2026")), qPrintable(ruFull));
        QCOMPARE(ruFull, QLocale(QStringLiteral("ru_RU")).standaloneMonthName(12, QLocale::LongFormat) + " 2026");

        // Same-year ranges put the year on the leading endpoint for all year-first locales (CJK & non-CJK).
        QCOMPARE(Translator::formatYearMonthRange(QLocale(QStringLiteral("en_US")), jan, date, false),
                 QString("Jan–Dec 2026"));
        QCOMPARE(Translator::formatYearMonthRange(QLocale(QStringLiteral("ja_JP")), jan, date, false),
                 QString("2026年1月–12月"));
        const QLocale hu(QStringLiteral("hu_HU"));
        QVERIFY(Translator::yearPrecedesMonth(hu));
        QCOMPARE(Translator::formatYearMonthRange(hu, jan, date, false),
                 QStringLiteral("%1–%2").arg(Translator::formatYearMonth(hu, jan, false),
                                             hu.standaloneMonthName(12, QLocale::ShortFormat)));
    }

    void sidecarAuthReasonsLocalizeAndFallBack() {
        QTemporaryDir dir;
        QVERIFY(QDir().mkpath(dir.filePath("data")));
        QVERIFY(QDir().mkpath(dir.filePath("cache")));
        const QString langFile = dir.filePath("language");
        QVERIFY(write(langFile, "da\n"));
        Translator translator(langFile);
        QCoreApplication::installTranslator(&translator);
        const auto uninstall = qScopeGuard([&] { QCoreApplication::removeTranslator(&translator); });

        QCOMPARE(chitra::ICloudSource::localizedError(
                     QStringLiteral("invalid_credentials"), QStringLiteral("raw fallback")),
                 QString("Forkert Apple-konto-e-mail eller adgangskode."));
        QCOMPARE(chitra::ICloudSource::localizedError(
                     QStringLiteral("unknown_future_reason"), QStringLiteral("raw fallback")),
                 QString("raw fallback"));
        QCOMPARE(chitra::ICloudSource::localizedAuthHint(
                     QStringLiteral("sign_in_first"), QStringLiteral("raw hint")),
                 QString("Log ind først."));
        QCOMPARE(chitra::ICloudSource::localizedAuthHint(
                     QStringLiteral("unknown_hint"), QStringLiteral("raw hint")),
                 QString("raw hint"));

        // End-to-end JSONL dispatch through a fake sidecar into Backend + live retranslation.
        const QString fakeSync = dir.filePath("fake-auth-sync");
        QVERIFY(write(fakeSync, QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def send(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        send({'event': 'hello', 'id': msg.get('id'), 'protocol': 8, 'ok': True})\n"
            "        send({'event': 'auth_state', 'state': 'adp_blocked', 'apple_id': 'a@example.com',\n"
            "              'hint': 'raw adp hint', 'hint_code': 'adp_web_access'})\n"
            "    elif cmd == 'auth_login':\n"
            "        if msg.get('password') == 'crash':\n"
            "            sys.exit(3)\n"
            "        if msg.get('password') == 'bad':\n"
            "            send({'event': 'error', 'code': 'auth', 'reason': 'invalid_credentials',\n"
            "                  'message': 'raw cred error'})\n"
            "        else:\n"
            "            send({'event': 'error', 'code': 'auth', 'reason': 'future_reason',\n"
            "                  'message': 'unmapped sidecar message'})\n"
            "            send({'event': 'auth_state', 'state': 'needs_login', 'hint': 'raw custom hint',\n"
            "                  'hint_code': 'future_hint_code'})\n"
            "    elif cmd == 'shutdown':\n"
            "        send({'event': 'shutdown', 'id': msg.get('id'), 'ok': True})\n"
            "        break\n")));
        QVERIFY(QFile::setPermissions(fakeSync, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QObject::connect(&translator, &Translator::changed, &backend, &chitra::Backend::reformatDates);

        QTRY_COMPARE(backend.authState(), QString("adp_blocked"));
        QCOMPARE(backend.authHint(),
                 QString("Slå Indstillinger → [Dit navn] → iCloud → Få adgang til iCloud-data på nettet til, og prøv igen."));

        // Live language switch updates the active sidecar auth hint without re-emitting auth_state.
        QVERIFY(write(langFile, "en\n"));
        QTRY_COMPARE(translator.language(), QString("en"));
        QTRY_COMPARE(backend.authHint(),
                     QString("Enable Settings → [Your Name] → iCloud → Access iCloud Data on the Web, then retry."));

        // Switch back to Danish and verify structured error translation + live retranslation + fallback.
        QVERIFY(write(langFile, "da\n"));
        QTRY_COMPARE(translator.language(), QString("da"));
        backend.signIn(QStringLiteral("a@example.com"), QStringLiteral("bad"));
        QTRY_COMPARE(backend.errorMessage(), QString("Forkert Apple-konto-e-mail eller adgangskode."));

        // Live language switch retranslates an active sidecar auth error too.
        QVERIFY(write(langFile, "en\n"));
        QTRY_COMPARE(translator.language(), QString("en"));
        QTRY_COMPARE(backend.errorMessage(), QString("Incorrect Apple Account email or password."));

        QVERIFY(write(langFile, "da\n"));
        QTRY_COMPARE(translator.language(), QString("da"));
        QTRY_COMPARE(backend.errorMessage(), QString("Forkert Apple-konto-e-mail eller adgangskode."));

        backend.signIn(QStringLiteral("a@example.com"), QStringLiteral("other"));
        QTRY_COMPARE(backend.errorMessage(), QString("unmapped sidecar message"));
        QTRY_COMPARE(backend.authHint(), QString("raw custom hint"));

        // A sidecar crash has no structured reason: a language change must neither clear its
        // message nor replace it with the earlier auth error.
        backend.signIn(QStringLiteral("a@example.com"), QStringLiteral("crash"));
        QTRY_VERIFY(backend.errorMessage().contains(QLatin1String("(kode 3)")));
        const QString crashMessage = backend.errorMessage();
        QTRY_COMPARE(backend.authState(), QString("offline"));
        QCOMPARE(backend.authHint(), QString());
        QVERIFY(write(langFile, "en\n"));
        QTRY_COMPARE(translator.language(), QString("en"));
        QCOMPARE(backend.errorMessage(), crashMessage);
        QCOMPARE(backend.authHint(), QString()); // the pre-crash hint must not come back
    }

    void catalogsMatchTheEnglishOne() {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QFile desktopFile(QFileInfo(QFINDTESTDATA("../share/chitra.desktop")).absoluteFilePath());
        QVERIFY(desktopFile.open(QIODevice::ReadOnly));
        const QString desktopText = QString::fromUtf8(desktopFile.readAll());
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            if (!QFileInfo::exists(QStringLiteral(":/i18n/%1.json").arg(code)))
                problems << code + ": not embedded in :/i18n/";
            if (code != QLatin1String("en")) {
                const QString desktopCode = QString(code).replace('-', '_');
                if (!desktopText.contains(QStringLiteral("\nComment[%1]=").arg(desktopCode)))
                    problems << code + ": missing Comment[" + desktopCode + "]= in share/chitra.desktop";
            }
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = english.begin(); it != english.end(); ++it) {
                if (!catalog.contains(it.key()))
                    problems << code + ": missing translation for: " + it.key();
            }
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/alpha.png"), Qt::darkGreen, 96, 72));
        QVERIFY(writeTestImage(dir.filePath("photos/beta.png"), Qt::darkBlue, 96, 72));
        QVERIFY(seedPhotoFiles(dir.filePath("data"), {dir.filePath("photos/alpha.png"), dir.filePath("photos/beta.png")}));

        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 2);

        QQmlApplicationEngine engine;
        engine.addImageProvider(QStringLiteral("chitra"), backend.createImageProvider());
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *countLbl = item(window->contentItem(), "photoCountLabel");
        QVERIFY(countLbl);
        QCOMPARE(countLbl->property("text").toString(), QString("2 items"));

        // Enter opens full-window viewer; Right steps; Escape closes viewer.
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerIndex(), 0);

        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(backend.viewerIndex(), 1);

        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(!backend.viewerOpen());

        // X toggles selection, Escape clears it.
        QTest::keyClick(window, 'X');
        QCOMPARE(backend.selectedCount(), 1);
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(backend.selectedCount(), 0);

        // S toggles the sidebar.
        auto *sidebar = item(window->contentItem(), "sidebar");
        QVERIFY(sidebar);
        QVERIFY(sidebar->isVisible());
        QTest::keyClick(window, 'S');
        QVERIFY(!sidebar->isVisible());
        QTest::keyClick(window, 'S');
        QVERIFY(sidebar->isVisible());

        // ? opens shortcut help overlay, Escape closes it.
        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        const QStringList keys = shortcutKeys(qvariant_cast<QQuickItem *>(help->property("contentItem")));
        // F needs iCloud writes, which nothing here offers.
        QVERIFY2(keys.contains("Shift+X") && !keys.contains("F"), qPrintable(keys.join(", ")));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
    // A failed allocation escaping a test is reported by QTest without the stack that threw
    // it (#345). tests/throw_trace.cpp prints that stack; it must see allocation failures
    // thrown inside libstdc++ (operator new) and inside Qt Core (qBadAlloc) alike.
    void badAllocThrowSiteIsTraced() {
#if defined(__SANITIZE_ADDRESS__)
        QSKIP("AddressSanitizer reports an impossible allocation size instead of throwing");
#else
        volatile qsizetype impossible = qsizetype(1) << 61;
        const int before = chitraBadAllocThrows();
        bool threw = false;
        try {
            std::vector<char> bytes;
            bytes.reserve(size_t(impossible));
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        QVERIFY(threw);
        QCOMPARE(chitraBadAllocThrows(), before + 1);
        threw = false;
        try {
            QByteArray bytes;
            bytes.reserve(impossible);
        } catch (const std::bad_alloc &) {
            threw = true;
        }
        QVERIFY(threw);
        QCOMPARE(chitraBadAllocThrows(), before + 2);
#endif
    }

    void guiWatchdogDetectsStallAndCapturesBacktrace() {
        if (!chitra::GuiWatchdog::isCompiledIn()) {
            // Release build: watchdog compiles to a zero-overhead no-op.
            QVERIFY(!chitra::GuiWatchdog::install(16));
            QVERIFY(!chitra::GuiWatchdog::isActive());
            QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);
            return;
        }

        // Debug build: watchdog catches >16 ms blocks with a symbolized backtrace
        // and stays silent while the event loop is idle.
        QVERIFY(chitra::GuiWatchdog::install(16));
        const auto cleanup = qScopeGuard([] { chitra::GuiWatchdog::uninstall(); });
        QVERIFY(chitra::GuiWatchdog::isActive());
        QCOMPARE(chitra::GuiWatchdog::thresholdMs(), 16);
        chitra::GuiWatchdog::setStage(QStringLiteral("unit-test"));
        chitra::GuiWatchdog::resetStalls();

        // Idle nested event loop waiting in poll() must NOT trigger false stalls.
        QTest::qWait(70);
        QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);

        // Deliberately block the GUI thread for 55 ms inside a named non-inlined function.
        QTimer::singleShot(5, this, [] { chitraTestBlockingGuiOperation(55); });
        QTRY_VERIFY_WITH_TIMEOUT(chitra::GuiWatchdog::stallCount() >= 1, 2000);
        QTest::qWait(30); // let the blocking slot return and update final elapsedMs

        const auto stalls = chitra::GuiWatchdog::stalls();
        QVERIFY(!stalls.isEmpty());
        QCOMPARE(stalls.first().stage, QStringLiteral("unit-test"));
        QVERIFY2(stalls.first().elapsedMs >= 16.0,
                 qPrintable(QStringLiteral("Unexpected elapsedMs: %1").arg(stalls.first().elapsedMs)));
        QVERIFY2(!stalls.first().backtrace.isEmpty(), "Expected non-empty backtrace for GUI stall");
        const QString joinedBt = stalls.first().backtrace.join(QLatin1Char('\n'));
        QVERIFY2(joinedBt.contains(QLatin1String("chitraTestBlockingGuiOperation")),
                 qPrintable(QStringLiteral("Backtrace missing blocking function:\n%1").arg(joinedBt)));

        chitra::GuiWatchdog::resetStalls();
        QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);
        chitra::GuiWatchdog::uninstall();
        QVERIFY(!chitra::GuiWatchdog::isActive());
    }

    // F0.4: config.toml is read at startup (after moving an old settings.ini's settings
    // into it), saved when the app changes a setting, and applied live when edited on disk,
    // including by editors that save by renaming a new file over it. A mistake warns and
    // falls back to the default without touching the file.
    // Preferences (Q31) is built from backend.settings, and saves through setSetting.
    void preferencesListTheSchemaAndSaveChanges() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(writeConfig(opts, "# mine\n[cache]\nprepare_previews = false\n"));
        chitra::Backend backend(opts, new FakeFilePicker);
        const auto setting = [&](const QString &id) {
            for (const QVariant &entry : backend.settings())
                if (entry.toMap().value("id") == id)
                    return entry.toMap();
            return QVariantMap();
        };

        QStringList ids;
        for (const QVariant &entry : backend.settings())
            ids << entry.toMap().value("id").toString();
        QStringList schemaIds;
        for (const auto &s : chitra::config::schema())
            schemaIds << s.id;
        QCOMPARE(ids, schemaIds);
        QCOMPARE(setting("cache.prepare_previews").value("value"), QVariant(false));
        QCOMPARE(setting("cache.prepare_previews").value("type"), QVariant("bool"));
        QCOMPARE(setting("cache.prepare_previews").value("live"), QVariant(false)); // read at startup
        QCOMPARE(setting("cache.limit_gb").value("live"), QVariant(true));
        QVERIFY(setting("cache.limit_gb").value("value").isNull()); // Auto

        // Back to the default removes the line; other values are added under their table.
        QSignalSpy changed(&backend, &chitra::Backend::settingsChanged);
        backend.setSetting("cache.prepare_previews", true);
        QCOMPARE(setting("cache.prepare_previews").value("value"), QVariant(true));
        QVERIFY(changed.count() >= 1);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\n"));
        // A null value restores the default, which for previews is on, not false.
        backend.setSetting("cache.prepare_previews", false);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\nprepare_previews = false\n"));
        backend.setSetting("cache.prepare_previews", QVariant());
        QCOMPARE(setting("cache.prepare_previews").value("value"), QVariant(true));
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\n"));
        backend.setSetting("icloud.writes", false);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\n\n[icloud]\nwrites = false\n"));
        // The cache limit goes the way Diagnostics took it, so it applies at once.
        // What the file says, with what the app said about saving it, for a failure message.
        const auto savedState = [&] {
            return chitra::config::readText(opts.configPath) + "\n-- error: " + backend.errorMessage()
                   + "\n-- log:\n" + backend.debugLogs().join('\n');
        };
        const QString withoutLimit = "# mine\n[cache]\n\n[icloud]\nwrites = false\n";
        backend.setSetting("cache.limit_gb", 7);
        QCOMPARE(backend.cacheLimitGb(), 7);
        QCOMPARE(setting("cache.limit_gb").value("value").toDouble(), 7.0);
        // Saved first: the text after the reset is the text from before, so a wait for it
        // alone could pass before the 7 was even written.
        QTRY_VERIFY2(chitra::config::readText(opts.configPath).contains("limit_gb = 7"), qPrintable(savedState()));
        backend.setSetting("cache.limit_gb", QVariant());
        QCOMPARE(backend.cacheLimitGb(), 0);
        QTRY_VERIFY2(chitra::config::readText(opts.configPath) == withoutLimit, qPrintable(savedState()));
        backend.setSetting("cache.no_such_thing", true); // ignored

        // A setting an environment variable overrides says so, and the sheet can't change it.
        qputenv("CHITRA_ICLOUD_WRITES", "1");
        const auto unsetEnv = qScopeGuard([] { qunsetenv("CHITRA_ICLOUD_WRITES"); });
        QCOMPARE(setting("icloud.writes").value("lockedBy"), QVariant("CHITRA_ICLOUD_WRITES"));
        QCOMPARE(setting("cache.prepare_previews").value("lockedBy"), QVariant(QString()));
        backend.setSetting("icloud.writes", true);
        QTest::qWait(200);
        QVERIFY2(chitra::config::readText(opts.configPath) == withoutLimit, qPrintable(savedState()));
    }

    // #279: Preferences' reset sends a null value. It removes the setting's line even when
    // the line spells out the default (no value changes, so nothing else would), and keeps
    // the rest of the file: other settings, comments, blank lines.
    void resetRemovesALineThatHoldsTheDefault() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(writeConfig(opts, "# mine\n[cache]\nlimit_gb = 0 # Auto\nprepare_previews = true\n\n"
                                  "# writes\n[icloud]\nwrites = false\n"));
        chitra::Backend backend(opts, new FakeFilePicker);
        QCOMPARE(backend.cacheLimitGb(), 0);
        const auto state = [&] {
            return chitra::config::readText(opts.configPath) + "\n-- error: " + backend.errorMessage();
        };

        backend.setSetting("cache.prepare_previews", QVariant());
        QTRY_VERIFY2(chitra::config::readText(opts.configPath)
                         == "# mine\n[cache]\nlimit_gb = 0 # Auto\n\n# writes\n[icloud]\nwrites = false\n",
                     qPrintable(state()));
        backend.setSetting("icloud.writes", QVariant());
        QTRY_VERIFY2(chitra::config::readText(opts.configPath) == "# mine\n[cache]\nlimit_gb = 0 # Auto\n\n# writes\n[icloud]\n",
                     qPrintable(state()));
        // limit_gb = 0 is Auto already; the reset goes the cache limit's way and still
        // removes the line.
        backend.setSetting("cache.limit_gb", QVariant());
        QTRY_VERIFY2(chitra::config::readText(opts.configPath) == "# mine\n[cache]\n\n# writes\n[icloud]\n",
                     qPrintable(state()));
        QCOMPARE(backend.cacheLimitGb(), 0);
        QVERIFY2(backend.errorMessage().isEmpty(), qPrintable(backend.errorMessage()));
    }

    // #279, Q34: "Open config file" makes a missing config.toml from defaultsText(), the way a
    // save makes one (permissions, through a dotfiles symlink), and never replaces a file.
    void configCreateFileNeverReplacesOne() {
        namespace config = chitra::config;
        QTemporaryDir dir;
        QString error;
        const QByteArray text = config::defaultsText().toUtf8();
        const auto contents = [](const QString &path) {
            QFile f(path);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<unreadable>");
        };

        // New, in folders that don't exist yet, with what a save gives a new file.
        const QString fresh = dir.filePath("a/chitra/config.toml");
        QCOMPARE(config::createFile(fresh, text, &error), config::Created::New);
        QCOMPARE(contents(fresh), text);
        config::Writer saver(dir.filePath("b/config.toml"), QString());
        saver.set("cache.prepare_previews", false);
        QVERIFY(saver.flush(&error));
        QCOMPARE(QFileInfo(fresh).permissions(), QFileInfo(saver.path()).permissions());
        QVERIFY(QDir(dir.filePath("a/chitra")).entryList(QDir::Files | QDir::Hidden) == QStringList{"config.toml"});

        // Anything already there stays as it is: a file with a mistake, one that can't be read.
        const QByteArray broken = "[cache\nlimit_gb = ";
        QVERIFY(write(fresh, broken));
        QCOMPARE(config::createFile(fresh, text, &error), config::Created::Existed);
        QCOMPARE(contents(fresh), broken);
        QVERIFY(QFile::setPermissions(fresh, QFileDevice::WriteOwner));
        QCOMPARE(config::createFile(fresh, text, &error), config::Created::Existed);
        QVERIFY(QFile::setPermissions(fresh, QFileDevice::ReadOwner | QFileDevice::WriteOwner));
        QCOMPARE(contents(fresh), broken);

        // A dotfiles symlink to nothing yet: its target is made, and the link stays.
        QVERIFY(QDir().mkpath(dir.filePath("dotfiles")));
        QVERIFY(QDir().mkpath(dir.filePath("c")));
        const QString link = dir.filePath("c/config.toml");
        QVERIFY(QFile::link("../dotfiles/chitra.toml", link));
        QCOMPARE(config::createFile(link, text, &error), config::Created::New);
        QVERIFY(QFileInfo(link).isSymLink());
        QCOMPARE(contents(dir.filePath("dotfiles/chitra.toml")), text);
        QCOMPARE(config::createFile(link, "other", &error), config::Created::Existed);
        QCOMPARE(contents(link), text);

        // A folder that takes no new files: an error, and nothing left behind.
        QVERIFY(QDir().mkpath(dir.filePath("locked")));
        QVERIFY(QFile::setPermissions(dir.filePath("locked"), QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto unlock = qScopeGuard([&] {
            QFile::setPermissions(dir.filePath("locked"), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        error.clear();
        QCOMPARE(config::createFile(dir.filePath("locked/config.toml"), text, &error), config::Created::Failed);
        QVERIFY2(error.startsWith("Couldn't create " + dir.filePath("locked/config.toml")), qPrintable(error));
        QVERIFY(QDir(dir.filePath("locked")).isEmpty(QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot));
    }

    // #279: the Preferences button. A missing file is created from defaultsText() off the GUI
    // thread, then handed to the opener; resetting settings in it leaves defaultsText() again.
    // An existing file is opened as it is; failures are reported, never a replaced file.
    void openConfigFileCreatesAMissingOneAndOpensIt() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QList<QUrl> opened;
        bool openerWorks = true;
        opts.openUrl = [&](const QUrl &url) { opened << url; return openerWorks; };
        chitra::Backend backend(opts, new FakeFilePicker);
        // What opening reported. A mistake in the file is reported on the same signal whenever
        // its reload runs, which must not be counted here.
        QStringList failed;
        connect(&backend, &chitra::Backend::configProblem, &backend, [&](const QString &message) {
            if (message.contains(opts.configPath))
                failed << message;
        });
        const QString defaults = chitra::config::defaultsText();

        QVERIFY(!QFile::exists(opts.configPath));
        backend.openConfigFile();
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(opened.first(), QUrl::fromLocalFile(opts.configPath));
        QCOMPARE(chitra::config::readText(opts.configPath), defaults);
        QCOMPARE(failed.size(), 0);
        QVERIFY(backend.debugLogs().join('\n').contains("Created " + opts.configPath));

        // Settings changed and reset in that file: back to it exactly, defaults in force.
        backend.setSetting("cache.prepare_previews", false);
        backend.setSetting("icloud.writes", false);
        backend.setSetting("cache.limit_gb", 7);
        QTRY_VERIFY(chitra::config::readText(opts.configPath).contains("limit_gb = 7"));
        QVERIFY(chitra::config::readText(opts.configPath).contains("prepare_previews = false"));
        QCOMPARE(backend.cacheLimitGb(), 7);
        for (const auto &setting : chitra::config::schema())
            backend.setSetting(setting.id, QVariant());
        QTRY_COMPARE(chitra::config::readText(opts.configPath), defaults);
        QCOMPARE(backend.cacheLimitGb(), 0);
        QVERIFY2(backend.errorMessage().isEmpty(), qPrintable(backend.errorMessage()));

        // A file with a mistake is opened as it is, to be fixed.
        const QByteArray broken = "[cache\n";
        QVERIFY(writeConfig(opts, broken));
        backend.openConfigFile();
        QTRY_COMPARE(opened.size(), 2);
        QCOMPARE(chitra::config::readText(opts.configPath), QString(broken));

        // No app takes it: the sheet is told.
        openerWorks = false;
        backend.openConfigFile();
        QTRY_COMPARE(failed.size(), 1);
        QVERIFY2(failed.last().startsWith("Couldn't open"), qPrintable(failed.last()));

        // It can't be made: the sheet is told, and nothing is opened.
        QVERIFY(QFile::remove(opts.configPath));
        const QString configDir = QFileInfo(opts.configPath).absolutePath();
        QVERIFY(QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto reopen = qScopeGuard([&] {
            QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        openerWorks = true;
        backend.openConfigFile();
        QTRY_COMPARE(failed.size(), 2);
        QVERIFY2(failed.last().startsWith("Couldn't create"), qPrintable(failed.last()));
        QCOMPARE(opened.size(), 3);
        QVERIFY(!QFile::exists(opts.configPath));
    }

    // #311: Preferences covers the toast, so a failed save and a mistake made in the file
    // while the app runs are also sent to it. A failed save is taken back once its value is in
    // the file, which fixing the file is enough for.
    void configProblemsAreReportedToPreferences() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        // Valid, but the writer leaves an inline table alone: saving under it fails.
        QVERIFY(writeConfig(opts, "cache = { prepare_previews = false }\n"));
        opts.openUrl = [](const QUrl &) { return false; }; // no app takes the file
        chitra::Backend backend(opts, new FakeFilePicker);
        QSignalSpy problems(&backend, &chitra::Backend::configProblem);

        backend.setSetting("cache.limit_gb", 7);
        QTRY_COMPARE(problems.count(), 1);
        const QString saveError = QCoreApplication::translate(
            "chitra::Backend", "Couldn't save the setting to config.toml. Diagnostics (D) has details.");
        QCOMPARE(problems.last().first().toString(), saveError);
        QCOMPARE(backend.errorMessage(), saveError);

        // The file is fixed in the editor: the reload saves what was waiting, with no other change.
        QVERIFY(writeConfig(opts, "[cache]\nprepare_previews = false\n"));
        QTRY_COMPARE(problems.count(), 2);
        QCOMPARE(problems.last().first().toString(), QString());
        QVERIFY(chitra::config::readText(opts.configPath).contains("limit_gb = 7"));

        // Another save that works says nothing: it mustn't take back anything else.
        backend.setSetting("cache.limit_gb", 9);
        QTRY_VERIFY(chitra::config::readText(opts.configPath).contains("limit_gb = 9"));

        // A failed save, then "Open config file" that fails: the footer shows the latter, and a
        // save that works afterwards leaves it there.
        QVERIFY(writeConfig(opts, "cache = { prepare_previews = false }\n"));
        backend.setSetting("cache.limit_gb", 10);
        QTRY_COMPARE(problems.count(), 3);
        QCOMPARE(problems.last().first().toString(), saveError);
        backend.openConfigFile();
        QTRY_COMPARE(problems.count(), 4);
        QVERIFY2(problems.last().first().toString().startsWith("Couldn't open"),
                 qPrintable(problems.last().first().toString()));
        QVERIFY(writeConfig(opts, "[cache]\nprepare_previews = false\n"));
        backend.setSetting("cache.limit_gb", 11);
        QTRY_VERIFY(chitra::config::readText(opts.configPath).contains("limit_gb = 11"));
        QCOMPARE(problems.count(), 4);

        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = \"lots\"\n"));
        QTRY_COMPARE(problems.count(), 5);
        QCOMPARE(problems.last().first().toString(),
                 QCoreApplication::translate(
                     "chitra::Backend", "Check config.toml: Chitra can't use all of it. Diagnostics (D) has details."));
    }

    // #279 review: a setting still waiting to be saved goes into the file the editor gets,
    // not after it (the editor's copy would lack it). With a dotfiles symlink to nothing,
    // the new target is watched at once, so edits in the editor apply live.
    void openConfigFileIncludesPendingSavesAndWatchesTheNewFile() {
        namespace config = chitra::config;
        {
            QTemporaryDir dir;
            config::Writer writer(dir.filePath("chitra/config.toml"), QString());
            writer.set("cache.prepare_previews", false);
            QString error;
            QCOMPARE(writer.createDefaults(&error), config::Created::New);
            QCOMPARE(config::readText(writer.path()),
                     config::withValue(config::defaultsText(), "cache.prepare_previews", false));
            QVERIFY(writer.flush(&error)); // nothing left waiting
            QCOMPARE(config::readText(writer.path()),
                     config::withValue(config::defaultsText(), "cache.prepare_previews", false));
            // A file that exists gets what is pending too, and nothing else changes.
            QVERIFY(write(writer.path(), "# mine\n"));
            writer.set("icloud.writes", false);
            QCOMPARE(writer.createDefaults(&error), config::Created::Existed);
            QCOMPARE(config::readText(writer.path()), QString("# mine\n\n[icloud]\nwrites = false\n"));
            // One with a mistake opens as it is; the value waits until it is fixed.
            QVERIFY(write(writer.path(), "[cache\n"));
            writer.set("icloud.writes", true);
            QCOMPARE(writer.createDefaults(&error), config::Created::Existed);
            QCOMPARE(config::readText(writer.path()), QString("[cache\n"));
        }

        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(QDir().mkpath(QFileInfo(opts.configPath).absolutePath()));
        QVERIFY(QDir().mkpath(dir.filePath("dotfiles")));
        QVERIFY(QFile::link(dir.filePath("dotfiles/chitra.toml"), opts.configPath));
        QList<QUrl> opened;
        opts.openUrl = [&](const QUrl &url) { opened << url; return true; };
        chitra::Backend backend(opts, new FakeFilePicker);
        backend.openConfigFile();
        QTRY_COMPARE(opened.size(), 1);
        QCOMPARE(chitra::config::readText(dir.filePath("dotfiles/chitra.toml")), chitra::config::defaultsText());
        {
            QFile f(opts.configPath); // in place, through the link, as some editors save
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(f.write("[cache]\nlimit_gb = 9\n") > 0);
        }
        QTRY_COMPARE(backend.cacheLimitGb(), 9);
        // The read the button started may have seen that one; only the watch sees this.
        {
            QFile f(opts.configPath);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(f.write("[cache]\nlimit_gb = 11\n") > 0);
        }
        QTRY_COMPARE(backend.cacheLimitGb(), 11);

        // The target made by someone else after startup, outside the watch: opening it
        // still has it read and watched.
        QTemporaryDir other;
        auto otherOpts = backendOptions(other);
        QVERIFY(QDir().mkpath(otherOpts.dataDir));
        QVERIFY(QDir().mkpath(QFileInfo(otherOpts.configPath).absolutePath()));
        QVERIFY(QDir().mkpath(other.filePath("dotfiles")));
        QVERIFY(QFile::link(other.filePath("dotfiles/chitra.toml"), otherOpts.configPath));
        otherOpts.openUrl = opts.openUrl;
        chitra::Backend later(otherOpts, new FakeFilePicker);
        QVERIFY(write(other.filePath("dotfiles/chitra.toml"), "[cache]\nlimit_gb = 5\n"));
        later.openConfigFile();
        QTRY_COMPARE(opened.size(), 2);
        QTRY_COMPARE(later.cacheLimitGb(), 5);
        QVERIFY(write(other.filePath("dotfiles/chitra.toml"), "[cache]\nlimit_gb = 6\n"));
        QTRY_COMPARE(later.cacheLimitGb(), 6);
    }

    void configAppliesLiveAndSavesFromTheApp() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString script = dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        opts.autoStartICloud = true; // online, as the app runs
        opts.syncExecutable = script;
        const QByteArray savedOffline = qgetenv("CHITRA_OFFLINE"); // the QA runner sets it
        qunsetenv("CHITRA_OFFLINE");
        const auto restoreOffline = qScopeGuard([&] {
            if (!savedOffline.isNull())
                qputenv("CHITRA_OFFLINE", savedOffline);
        });
        QVERIFY(writeConfig(opts, "# mine\n[cache]\nlimit_gb = 3\n"));
        {
            QSettings ini(QDir(opts.dataDir).filePath("settings.ini"), QSettings::IniFormat);
            ini.setValue("icloud/writes", false); // from before config.toml
            ini.setValue("ui/heatmap_pinned", false);
        }
        const auto replaceConfig = [&](const QByteArray &toml) { // write a new file, rename it over
            QFile tmp(opts.configPath + ".new");
            return tmp.open(QIODevice::WriteOnly) && tmp.write(toml) == toml.size() && (tmp.close(), true)
                && ::rename(QFile::encodeName(tmp.fileName()).constData(), QFile::encodeName(opts.configPath).constData()) == 0;
        };

        chitra::Backend backend(opts, new FakeFilePicker);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        const auto writesInForce = [&] {
            for (const QVariant &entry : backend.settings())
                if (entry.toMap().value("id") == "icloud.writes")
                    return entry.toMap().value("value");
            return QVariant();
        };
        QCOMPARE(writesInForce(), QVariant(false)); // icloud.writes came across from settings.ini
        QCOMPARE(backend.cacheLimitGb(), 3);
        QVERIFY(!backend.heatmapPinned()); // state stays in settings.ini
        QCOMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\nlimit_gb = 3\n\n[icloud]\nwrites = false\n"));

        // A change made in the app is saved in place, keeping what the user wrote.
        backend.setCacheLimitGb(4);
        QTRY_COMPARE(chitra::config::readText(opts.configPath), QString("# mine\n[cache]\nlimit_gb = 4\n\n[icloud]\nwrites = false\n"));

        // An edit on disk applies without a restart and isn't written back.
        const QByteArray edited = "[cache]\nlimit_gb = 5 # bigger\n[icloud]\nwrites = true\n";
        QSignalSpy cacheChanged(&backend, &chitra::Backend::cacheChanged);
        QVERIFY(replaceConfig(edited));
        QTRY_COMPARE(backend.cacheLimitGb(), 5);
        QVERIFY(cacheChanged.count() >= 1);
        QTest::qWait(300);
        QCOMPARE(chitra::config::readText(opts.configPath), QString(edited));
        QVERIFY(backend.noticeMessage().isEmpty());

        // A second edit to the same, re-watched file applies too.
        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = 6\n"));
        QTRY_COMPARE(backend.cacheLimitGb(), 6);

        // A file that turns unreadable keeps the settings in force, with a warning.
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::WriteOwner));
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("Couldn't read"));
        QCOMPARE(backend.cacheLimitGb(), 6);
        QVERIFY(QFile::setPermissions(opts.configPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner));

        // A syntax error keeps the settings in force too, with a warning naming the line.
        QVERIFY(writeConfig(opts, "[cache]\nlimit_gb = six\n"));
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("config.toml line 2: Error"));
        QCOMPARE(backend.cacheLimitGb(), 6);

        // A mistake: a warning naming the line, the default for that setting, the file as is.
        const QByteArray broken = "[cache]\nlimit_gb = \"six\"\n";
        QVERIFY(writeConfig(opts, broken));
        QTRY_COMPARE(backend.cacheLimitGb(), 0); // Auto
        QTRY_VERIFY2(backend.noticeMessage().contains("config.toml"), qPrintable(backend.noticeMessage()));
        QVERIFY(backend.debugLogs().join('\n').contains("config.toml line 2: cache.limit_gb"));
        QCOMPARE(chitra::config::readText(opts.configPath), QString(broken));

        // A warning that arrives while an error is up is logged, and the error stays to be read.
        const QString configDir = QFileInfo(opts.configPath).absolutePath();
        QVERIFY(QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner));
        const auto reopen = qScopeGuard([&] {
            QFile::setPermissions(configDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        });
        backend.setCacheLimitGb(9);
        QTRY_VERIFY2(backend.errorMessage().contains("Couldn't save"), qPrintable(backend.errorMessage()));
        QVERIFY(backend.debugLogs().join('\n').contains("Couldn't save " + opts.configPath)); // the details
        const QString saveError = backend.errorMessage();
        {
            QFile f(opts.configPath); // in place: the folder takes no new files now
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(f.write("[cache]\nprepare_previews = 3\n") > 0);
        }
        QTRY_VERIFY(backend.debugLogs().join('\n').contains("config.toml line 2: cache.prepare_previews"));
        QCOMPARE(backend.errorMessage(), saveError);
    }

    void nonOmarchyFallbackCliFlagsAndSidecarMissing() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // Fallback theme must provide lighter_background for distinct surface contrast.
        Theme fallbackTheme(dir.filePath("no-omarchy-theme"));
        QVERIFY(fallbackTheme.colors().contains("lighter_background"));
        QVERIFY(fallbackTheme.colors().value("lighter_background").value<QColor>() != fallbackTheme.background());

        // CLI rejects unknown flags instead of silently opening the GUI, while allowing Qt flags.
        char prog[] = "chitra";
        char badFlag[] = "--not-a-flag";
        char qtFlag[] = "-platform";
        char *badArgv[] = {prog, badFlag};
        char *qtArgv[] = {prog, qtFlag};
        QVERIFY(cli::isCliInvocation(2, badArgv));
        QVERIFY(!cli::isCliInvocation(2, qtArgv));

        // Missing sidecar with autoStartICloud=true transitions to explicit sidecar_missing state.
        chitra::Backend::Options missingOpts;
        missingOpts.dataDir = dir.filePath("data-missing");
        missingOpts.cacheDir = dir.filePath("cache-missing");
        missingOpts.sessionDir = dir.filePath("session-missing");
        missingOpts.syncExecutable = QString();
        missingOpts.autoStartICloud = true;
        FakeFilePicker picker;
        chitra::Backend missingBackend(missingOpts, &picker);
        QCOMPARE(missingBackend.authState(), QString("sidecar_missing"));
        QVERIFY(missingBackend.appVersion().contains(QStringLiteral(CHITRA_VERSION)));
    }

    // #622: the timer follows the setting, and nothing runs when it does already.
    void catchUpTimerFollowsTheSetting() {
        namespace catchup = chitra::catchup;
        using catchup::Result;
        StandInSystemd systemd;
        QVERIFY(systemd.init());
        const QString program = QCoreApplication::applicationDirPath() + "/chitra";
        QString error;
        const auto apply = [&](const char *wanted) { return catchup::apply(systemd.unitDir, systemd.systemctl, program, wanted, &error); };

        QCOMPARE(chitra::config::resolve(QString()).value("icloud.catch_up"), QVariant("off"));
        QCOMPARE(apply("off"), Result::Unchanged);
        QVERIFY(!systemd.asked());
        QVERIFY(!QFile::exists(systemd.unitDir));

        const QStringList both{"chitra-catch-up.service", "chitra-catch-up.timer"};
        const QStringList enabled{"--user daemon-reload", "--user enable --now chitra-catch-up.timer"};
        for (const char *interval : {"hourly", "daily"}) {
            QCOMPARE(apply(interval), Result::Changed);
            QCOMPARE(systemd.calls(), enabled);
            QCOMPARE(systemd.files(), both);
            QCOMPARE(catchup::scheduled(systemd.unitDir), QString(interval));
            QVERIFY(systemd.unit("timer").contains(QByteArray("\nOnCalendar=") + interval + "\nPersistent=true\n"));
            QCOMPARE(apply(interval), Result::Unchanged);
            QVERIFY(!systemd.asked());
        }

        // It starts a program that is there, and lets what that one leaves behind finish.
        const QByteArray service = systemd.unit("service");
        const QRegularExpressionMatch start = QRegularExpression("^ExecStart=\"(.+)\" sync$", QRegularExpression::MultilineOption)
                                                  .match(QString::fromUtf8(service));
        QVERIFY2(start.hasMatch(), service.constData());
        QCOMPARE(start.captured(1), program);
        QVERIFY(QFileInfo(program).isExecutable());
        QVERIFY(service.contains("\nType=oneshot\n") && service.contains("\nKillMode=process\n"));

        // The program was moved: the next start says so.
        QCOMPARE(catchup::apply(systemd.unitDir, systemd.systemctl, "/opt/50% of it/chitra", "daily", &error), Result::Changed);
        QVERIFY(systemd.unit("service").contains("\nExecStart=\"/opt/50%% of it/chitra\" sync\n"));
        systemd.calls();

        QCOMPARE(apply("off"), Result::Changed);
        QCOMPARE(systemd.calls(), (QStringList{"--user disable --now chitra-catch-up.timer", "--user daemon-reload"}));
        QCOMPARE(systemd.files(), QStringList());
        QCOMPARE(catchup::scheduled(systemd.unitDir), QString());
        QCOMPARE(apply("off"), Result::Unchanged);
        QVERIFY(!systemd.asked());
        QCOMPARE(error, QString());
    }

    void catchUpWithoutSystemdSchedulesNothing() {
        namespace catchup = chitra::catchup;
        using catchup::Result;
        StandInSystemd systemd;
        QVERIFY(systemd.init());
        QString error;
        const auto apply = [&](const char *wanted, const QString &systemctl) {
            return catchup::apply(systemd.unitDir, systemctl, "/usr/bin/chitra", wanted, &error);
        };
        QVERIFY(systemd.fail("every"));
        for (const QString &systemctl : {QString(), systemd.dir.filePath("none"), systemd.systemctl}) {
            QVERIFY(!catchup::isAvailable(systemctl));
            QCOMPARE(apply("hourly", systemctl), Result::NoSystemd);
            QVERIFY(!QFile::exists(systemd.unitDir));
        }
        QVERIFY(systemd.fail("every", false));
        QVERIFY(catchup::isAvailable(systemd.systemctl));

        // One that refuses is asked again at the next start, to switch it on and to switch it off.
        QVERIFY(systemd.fail("enable"));
        QCOMPARE(apply("hourly", systemd.systemctl), Result::Failed);
        QVERIFY2(error.contains("refused"), qPrintable(error));
        QCOMPARE(catchup::scheduled(systemd.unitDir), QString());
        QVERIFY(systemd.fail("enable", false));
        QCOMPARE(apply("hourly", systemd.systemctl), Result::Changed);
        QVERIFY(systemd.fail("disable"));
        QCOMPARE(apply("off", systemd.systemctl), Result::Failed);
        QCOMPARE(catchup::scheduled(systemd.unitDir), QString("hourly"));
        QVERIFY(systemd.fail("disable", false));
        QCOMPARE(apply("off", systemd.systemctl), Result::Changed);
        QCOMPARE(systemd.files(), QStringList());
    }

    // An update replaces what the link on PATH leads to, so that is what is started later.
    void programIsNamedByItsLinkOnPath() {
        QTemporaryDir dir;
        const QByteArray path = qgetenv("PATH");
        const auto restore = qScopeGuard([&] { qputenv("PATH", path); });
        qputenv("PATH", dir.path().toUtf8());
        const QString self = QCoreApplication::applicationFilePath(), link = dir.filePath("chitra");
        QCOMPARE(cli::ownPath(), self);
        QVERIFY(QFile::link(self, link));
        QCOMPARE(cli::ownPath(), link);
        QVERIFY(QFile::remove(link) && QFile::link("/bin/sh", link)); // another program of that name
        QCOMPARE(cli::ownPath(), self);
    }

    void catchUpNeedsASignInAndEndsWithIt_data() {
        QTest::addColumn<bool>("removeLibrary");
        QTest::newRow("keep the library") << false;
        QTest::newRow("remove it") << true;
    }

    void catchUpNeedsASignInAndEndsWithIt() {
        QFETCH(bool, removeLibrary);
        StandInSystemd systemd;
        QVERIFY(systemd.init());
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        opts.unitDir = systemd.unitDir;
        opts.systemctl = systemd.systemctl;
        opts.autoStartICloud = true;
        opts.syncExecutable = dir.filePath("fake-sync");
        // Signed in from the first auth_login to the next sign_out.
        QVERIFY(write(opts.syncExecutable, "#!/usr/bin/env python3\n"
                                           "import json, os, sys\n"
                                           "session = sys.argv[0] + '.session'\n"
                                           "for line in sys.stdin:\n"
                                           "    cmd = json.loads(line)['cmd']\n"
                                           "    if cmd == 'auth_login':\n"
                                           "        open(session, 'w').close()\n"
                                           "    if cmd == 'sign_out' and os.path.exists(session):\n"
                                           "        os.remove(session)\n"
                                           "    if cmd in ('auth_login', 'auth_resume', 'sign_out'):\n"
                                           "        state = 'authenticated' if os.path.exists(session) else 'needs_login'\n"
                                           "        print(json.dumps({'event': 'auth_state', 'state': state, 'apple_id': '', 'hint': ''}), flush=True)\n"
                                           "    if cmd == 'shutdown':\n"
                                           "        break\n"));
        QVERIFY(QFile::setPermissions(opts.syncExecutable, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QThreadPool *pool = nullptr;
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        const auto start = [&] { return std::make_unique<chitra::Backend>(opts, new FakeFilePicker); };
        const auto scheduled = [&] {
            pool->waitForDone();
            return chitra::catchup::scheduled(systemd.unitDir);
        };
        const QStringList disabled{"--user disable --now chitra-catch-up.timer", "--user daemon-reload"};

        QVERIFY(QDir().mkpath(opts.dataDir));
        QVERIFY(writeConfig(opts, "[icloud]\ncatch_up = \"hourly\"\n"));
        auto backend = start();
        QTRY_COMPARE(backend->authState(), QString("needs_login"));
        QCOMPARE(scheduled(), QString());
        QVERIFY(!systemd.asked());
        backend->signIn("test@example.com", "synthetic");
        QTRY_COMPARE(backend->authState(), QString("authenticated"));
        QCOMPARE(scheduled(), QString("hourly"));

        // Changed in Preferences: at once, and the last of several changes counts.
        for (const char *interval : {"daily", "off", "hourly", "daily"})
            backend->setSetting("icloud.catch_up", interval);
        QCOMPARE(scheduled(), QString("daily"));
        backend.reset();
        QVERIFY(readFile(opts.configPath).contains("catch_up = \"daily\""));
        systemd.calls();

        // The usual start runs nothing. A config.toml that can't be read says nothing about the timer.
        for (const QByteArray &toml : {QByteArray("[icloud]\ncatch_up = \"daily\"\n"), QByteArray("[icloud\n")}) {
            QVERIFY(writeConfig(opts, toml));
            backend = start();
            QTRY_COMPARE(backend->authState(), QString("authenticated"));
            QCOMPARE(scheduled(), QString("daily"));
            QVERIFY(!systemd.asked());
            backend.reset();
        }

        QVERIFY(writeConfig(opts, "[icloud]\ncatch_up = \"daily\"\n"));
        backend = start();
        QTRY_COMPARE(backend->authState(), QString("authenticated"));
        backend->signOut(removeLibrary);
        QCOMPARE(scheduled(), QString());
        QCOMPARE(systemd.calls(), disabled);
        QCOMPARE(systemd.files(), QStringList());
        QTRY_COMPARE(backend->authState(), QString("needs_login"));
        backend.reset();
        QVERIFY(readFile(opts.configPath).contains("catch_up = \"daily\"")); // still the user's choice
        backend = start();
        QTRY_COMPARE(backend->authState(), QString("needs_login"));
        QCOMPARE(scheduled(), QString());
        QVERIFY(!systemd.asked());
        backend->signIn("test@example.com", "synthetic");
        QTRY_COMPARE(backend->authState(), QString("authenticated"));
        QCOMPARE(scheduled(), QString("daily"));

        // Switched off by hand while Chitra was closed.
        backend.reset();
        systemd.calls();
        QVERIFY(writeConfig(opts, ""));
        backend = start();
        QTRY_COMPARE(backend->authState(), QString("authenticated"));
        QCOMPARE(scheduled(), QString());
        QCOMPARE(systemd.calls(), disabled);
    }
};

CHITRA_TEST_CLASS(SettingsTests)

#include "chitra_tests_settings.moc"
