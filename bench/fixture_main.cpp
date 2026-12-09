// chitra_bench_fixture: writes the synthetic bench library (see fixture.h).
// Driven by bin/bench; not installed.

#include <QCommandLineParser>
#include <QGuiApplication>
#include <QJsonDocument>

#include <cstdio>

#include "fixture.h"

int main(int argc, char *argv[]) {
    // QGuiApplication (offscreen) because QPainter text/shape rendering into
    // QImage wants a gui app; nothing is shown.
    qputenv("QT_QPA_PLATFORM", "offscreen");
    QGuiApplication app(argc, argv);

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("Generate Chitra's deterministic bench library."));
    parser.addHelpOption();
    const QCommandLineOption versionOpt(QStringLiteral("fixture-version"), QStringLiteral("Print the generator version and exit."));
    const QCommandLineOption countOpt(QStringLiteral("count"), QStringLiteral("Number of assets."), QStringLiteral("n"),
                                      QString::number(chitra::bench::kDefaultAssetCount));
    const QCommandLineOption seedOpt(QStringLiteral("seed"), QStringLiteral("PRNG seed."), QStringLiteral("seed"),
                                     QString::number(chitra::bench::kDefaultSeed));
    const QCommandLineOption dataOpt(QStringLiteral("data-dir"), QStringLiteral("Directory for catalog.db."), QStringLiteral("dir"));
    const QCommandLineOption cacheOpt(QStringLiteral("cache-dir"), QStringLiteral("Directory for the image cache."), QStringLiteral("dir"));
    parser.addOptions({versionOpt, countOpt, seedOpt, dataOpt, cacheOpt});
    parser.process(app);

    if (parser.isSet(versionOpt)) {
        std::printf("%d\n", chitra::bench::kFixtureVersion);
        return 0;
    }

    chitra::bench::FixtureOptions opts;
    bool okCount = false, okSeed = false;
    opts.assetCount = parser.value(countOpt).toInt(&okCount);
    opts.seed = parser.value(seedOpt).toULongLong(&okSeed, 0);
    opts.dataDir = parser.value(dataOpt);
    opts.cacheDir = parser.value(cacheOpt);
    if (!okCount || !okSeed || opts.dataDir.isEmpty() || opts.cacheDir.isEmpty()) {
        std::fprintf(stderr, "chitra_bench_fixture: --count, --seed, --data-dir and --cache-dir must be valid\n");
        return 2;
    }

    chitra::bench::FixtureStats stats;
    QString err;
    if (!chitra::bench::generateFixture(opts, &stats, &err)) {
        std::fprintf(stderr, "chitra_bench_fixture: %s\n", qPrintable(err));
        return 1;
    }
    std::printf("%s\n", QJsonDocument(stats.toJson()).toJson(QJsonDocument::Indented).constData());
    return 0;
}
