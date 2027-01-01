#include "clicatalog.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>

#include "backendoptions.h"
#include "catalogquery.h"
#include "clisync.h"
#include "indexreader.h"
#include "indexworker.h"

namespace cli {

namespace {
Captured *captured = nullptr; // set while capture() runs a command
}

void out(const QString &line) {
    const QByteArray bytes = (line + QLatin1Char('\n')).toUtf8();
    if (captured)
        captured->out += bytes;
    else
        std::fputs(bytes.constData(), stdout);
}

Captured capture(const QStringList &args) {
    Captured result;
    captured = &result;
    result.code = runCatalogCommand(args);
    captured = nullptr;
    return result;
}

// Catalog text is data: keep it from moving the cursor or reordering the line.
QString clean(const QString &text) {
    QString safe;
    safe.reserve(text.size());
    for (const QChar ch : text) {
        const ushort u = ch.unicode();
        const bool bidi = (u >= 0x202A && u <= 0x202E) || (u >= 0x2066 && u <= 0x2069);
        safe += ch.category() == QChar::Other_Control || bidi ? QLatin1Char(' ') : ch;
    }
    return safe;
}

int usageError(const QString &command, const QString &message) {
    if (captured)
        captured->messages << clean(message);
    std::fprintf(stderr, "chitra %s: %s\nSee `chitra %s --help`.\n", qPrintable(command),
                 qPrintable(clean(message)), qPrintable(command));
    return 2;
}

void note(const QString &message) {
    if (captured)
        captured->messages << clean(message);
    std::fprintf(stderr, "chitra: %s\n", qPrintable(clean(message)));
}

int runtimeError(const QString &message) {
    note(message);
    return 1;
}

CommandLine::CommandLine(const QStringList &args, std::initializer_list<const char *> flags,
                         std::initializer_list<const char *> options) : m_args(args) {
    m_parser.addOption(QCommandLineOption(QStringLiteral("help")));
    for (const char *name : flags)
        m_parser.addOption(QCommandLineOption(QLatin1String(name)));
    for (const char *name : options)
        m_parser.addOption(QCommandLineOption(QLatin1String(name), QString(), QStringLiteral("value")));
}

std::optional<int> CommandLine::parse(const QString &help) {
    const QString command = m_args.takeAt(1);
    if (!m_parser.parse(m_args))
        return usageError(command, m_parser.errorText());
    if (!given("help"))
        return std::nullopt;
    out(help);
    return 0;
}

bool CommandLine::number(const char *name, int least, int most, int *into) const {
    if (!given(name))
        return true;
    bool ok = false;
    *into = value(name).toInt(&ok);
    return ok && *into >= least && *into <= most;
}

namespace {

namespace query = chitra::query;

QString kinds(const QJsonObject &asset) {
    QStringList names;
    for (const QJsonValue &kind : asset.value(QStringLiteral("kind")).toArray())
        names << kind.toString();
    return names.join(QLatin1Char(','));
}

QString assetLine(const QJsonObject &a) {
    QStringList cells{
        a.value(QStringLiteral("id")).toString(),
        a.value(QStringLiteral("captured")).toString(QStringLiteral("-")),
        kinds(a),
        a.value(QStringLiteral("favorite")).toBool() ? QStringLiteral("*") : QStringLiteral("-"),
        a.value(QStringLiteral("filename")).toString(),
        a.value(QStringLiteral("place")).toString(),
        a.value(QStringLiteral("region")).toString(),
        a.value(QStringLiteral("country")).toString(),
    };
    for (const char *name : {"person", "score"}) {
        if (a.contains(QLatin1String(name)))
            cells.insert(1, QString::number(a.value(QLatin1String(name)).toDouble(), 'f', 4));
    }
    if (a.value(QStringLiteral("partial")).toBool())
        cells << QStringLiteral("partial");
    if (a.value(QStringLiteral("confirmed")).toBool())
        cells << QStringLiteral("confirmed");
    if (a.contains(QStringLiteral("ocr")))
        cells << QLatin1Char('"') + a.value(QStringLiteral("ocr")).toString() + QLatin1Char('"');
    if (a.contains(QStringLiteral("latitude")))
        cells << QStringLiteral("%1,%2")
                     .arg(a.value(QStringLiteral("latitude")).toDouble(), 0, 'f', 6)
                     .arg(a.value(QStringLiteral("longitude")).toDouble(), 0, 'f', 6);
    return clean(cells.join(QStringLiteral("  ")));
}

void printInfo(const QJsonObject &result) {
    for (const QJsonValue &value : result.value(QStringLiteral("assets")).toArray()) {
        const QJsonObject asset = value.toObject();
        if (!asset.value(QStringLiteral("found")).toBool())
            continue; // reported on stderr
        out(clean(asset.value(QStringLiteral("id")).toString()));
        for (auto it = asset.begin(); it != asset.end(); ++it) {
            if (it.key() == QLatin1String("id") || it.key() == QLatin1String("found"))
                continue;
            QStringList parts;
            const QJsonValue v = it.value();
            if (v.isArray()) {
                for (const QJsonValue &item : v.toArray()) {
                    if (!item.isObject()) {
                        parts << item.toString();
                    } else if (const QJsonObject obj = item.toObject(); obj.contains(QStringLiteral("name"))) {
                        parts << QStringLiteral("%1 (%2)").arg(obj.value(QStringLiteral("name")).toString(),
                                                               QString::number(obj.value(QStringLiteral("score")).toDouble(), 'f', 2));
                    } else {
                        parts << obj.value(QStringLiteral("title")).toString();
                    }
                }
            } else if (v.isObject()) {
                const QJsonObject files = v.toObject();
                for (auto file = files.begin(); file != files.end(); ++file) {
                    if (!file.value().isNull())
                        parts << file.key() + QLatin1Char('=') + file.value().toString();
                }
            } else if (!v.isNull()) {
                parts << v.toVariant().toString();
            }
            if (!parts.isEmpty())
                out(clean(QStringLiteral("  %1: %2").arg(it.key(), parts.join(QStringLiteral(", ")))));
        }
    }
}

// Adds what the image index read in each photo that was found, directly from index.db.
void addText(QJsonObject *result, const QString &dataDir, QString *error) {
    QJsonArray assets = result->value(QStringLiteral("assets")).toArray();
    bool any = false;
    for (const QJsonValue &asset : std::as_const(assets))
        any = any || asset[QStringLiteral("found")].toBool();
    if (!any)
        return;
    chitra::IndexReader index(dataDir);
    if (!index.open(/*needsText=*/true, /*checkEmbeddingModel=*/false)) {
        *error = indexError(index.failure());
        return;
    }
    for (QJsonValueRef value : assets) {
        QJsonObject asset = value.toObject();
        if (!asset.value(QStringLiteral("found")).toBool())
            continue;
        chitra::IndexReader::PhotoText text;
        if (!index.readText(asset.value(QStringLiteral("source")).toString(), asset.value(QStringLiteral("id")).toString(), &text)) {
            *error = indexError(index.failure());
            return;
        }
        asset.insert(QStringLiteral("ocr"), text.hasText ? QJsonValue(text.text) : QJsonValue());
        asset.insert(QStringLiteral("ocr_state"), text.state.isEmpty() ? QJsonValue() : QJsonValue(text.state));
        asset.insert(QStringLiteral("ocr_read_from"), text.rendition.isEmpty() ? QJsonValue() : QJsonValue(text.rendition));
        value = asset;
    }
    result->insert(QStringLiteral("assets"), assets);
}

// Adds how many photos each person is in, where the image index can tell. Without it the list still stands.
void addPhotoCounts(QJsonObject *result, query::Catalog &catalog, const QString &dataDir) {
    chitra::IndexReader index(dataDir);
    chitra::IndexReader::PeopleCounts counts;
    QString error;
    if (index.open(false))
        counts = catalog.countPhotos(chitra::Library::Both, index, &error);
    if (!index.failure().code.isEmpty())
        error = indexError(index.failure());
    if (!error.isEmpty()) {
        note(QStringLiteral("can't count photos: %1").arg(error));
        return;
    }
    QJsonArray people = result->value(QStringLiteral("people")).toArray();
    for (QJsonValueRef value : people) {
        QJsonObject person = value.toObject();
        const auto photos = counts.photos.constFind(person.value(QStringLiteral("id")).toString());
        person.insert(QStringLiteral("photos"), photos == counts.photos.constEnd() ? QJsonValue() : QJsonValue(*photos));
        value = person;
    }
    result->insert(QStringLiteral("people"), people);
}

QString helpFor(const QString &command) {
    if (command == QLatin1String("info"))
        return QStringLiteral("Usage: chitra info <id>... [--with-gps] [--ocr] [--json]\n"
                           "  --ocr  Also the text `chitra index` read in the photo");
    if (command == QLatin1String("albums"))
        return QStringLiteral("Usage: chitra albums [--json]");
    if (command == QLatin1String("people"))
        return QStringLiteral("Usage: chitra people [--all] [--photos] [--json]\n\n"
                           "  --all                               Also the people without a name\n"
                           "  --photos                            Also in how many photos `chitra search --person`\n"
                           "                                      finds each (needs `chitra index`)");
    const QString usage = command == QLatin1String("stats")
            ? QStringLiteral("Usage: chitra stats --by camera|lens|year|month|day|kind|country|state|place|person\n"
                             "                    [--person <name>] [filters] [--json]\n\n"
                             "Groups come with the largest first; months and days in date order, oldest first.\n"
                             "By place is by the nearest named place on the offline map.\n"
                             "\n"
                             "By who is in photos, found as `chitra search --person` does (run `chitra index` once before):\n"
                             "  --by person                         Everyone with a name; a photo counts for each of them in it,\n"
                             "                                      and as (unknown) with none found\n"
                             "  --person <name>                     Only photos with this person. Give it again for photos\n"
                             "                                      with all of them in\n")
            : QStringLiteral("Usage: chitra search [--text <description> [--check] | --like <id>] [--ocr <words>]\n"
                             "                     [--person <name>] [filters] [--oldest] [--limit N] [--offset N] [--with-gps]\n"
                             "                     [--json]\n\n"
                             "Newest first, or with --oldest the other way round (photos without a date then come\n"
                             "first). --oldest can't be used with --text or --like.\n\n"
                             "By content, best match first (run `chitra index` once before; filters apply too):\n"
                             "  --text <description>                What the photo shows, like \"a dog on a beach\".\n"
                             "                                      Several rare words that are in its text count too,\n"
                             "                                      and near-duplicates come a little later\n"
                             "  --check                             With --text: a second model looks at the first 20 photos ranked\n"
                             "                                      by the description (no partial matches) and puts those it\n"
                             "                                      confirms first. Nothing is left out. Takes a few seconds more,\n"
                             "                                      and needs an NVIDIA GPU and that model, which is optional\n"
                             "  --like <id>                         Photos that look like this one\n"
                             "  --min-score <number>                Leave out weaker matches (no default). For --text, below\n"
                             "                                      about 0.09 is mostly noise, and above it is no proof of\n"
                             "                                      a match; --like ones score far higher\n"
                             "\n"
                             "By who is in photos, surest first (or with --text or --like, in their order):\n"
                             "  --person <name>                     Someone `chitra people` lists, by the full name, any case.\n"
                             "                                      Found by their face, so expect a few others among the last.\n"
                             "                                      A face counts only for whom, of all with a name, it is most like.\n"
                             "                                      Without --text and --like, --min-score is about the face:\n"
                             "                                      0.46 unless given, higher for fewer mistakes.\n"
                             "                                      Give it again for photos with all of them in\n"
                             "\n"
                             "By the text in photos, best match first (or with --oldest, oldest first):\n"
                             "  --ocr <words>                       All of them, each at the start of a word, any case.\n"
                             "                                      '\"green market\"' finds those words together\n"
                             "                                      first, then apart. With three words or more, photos\n"
                             "                                      with all but one follow\n");
    return usage + QStringLiteral(
            "\nFilters (all must match):\n"
            "  --from YYYY-MM-DD, --to YYYY-MM-DD  Capture day, local to the photo\n"
            "  --album <title or id>\n"
            "  --kind <%1>\n"
            "  --favorite\n"
            "  --camera <text>, --lens <text>      Part of the name, any case\n"
            "  --filename <name>                   Any case, with or without its ending: IMG_1234\n"
            "  --place <name>                      All of a continent, country, state (\"Punjab, India\"), park,\n"
            "                                      island or lake; the photos named after a town; or near a city.\n"
            "                                      Repeat it for photos in any of several places\n"
            "  --near <lat>,<lon>\n"
            "  --radius <km>                       Around a city or --near (default 25)\n"
            "  --no-location                       Only photos without a location, which --place and --near\n"
            "                                      never find\n"
            "  --around <id>                       Only photos taken within --window-minutes of this photo\n"
            "                                      (excludes it; closest in time first unless ranked or --oldest)\n"
            "  --window-minutes <N>                Minutes before and after --around (1 to 10080, default 30)\n"
            "  --library personal|shared|all       Default: all")
            .arg(query::kindNames().join(QLatin1Char('|')));
}

bool parseDate(const QString &text, QDate *date) {
    *date = QDate::fromString(text, Qt::ISODate);
    return text.size() == 10 && date->isValid();
}

} // namespace

static int readCatalog(const QStringList &args);

struct Command {
    const char *name;
    int (*run)(const QStringList &args);
};
constexpr Command kCommands[] = {
    {"search", readCatalog}, {"info", readCatalog}, {"albums", readCatalog}, {"stats", readCatalog}, {"people", readCatalog},
    {"index", runIndex},     {"export", runExport}, {"show", runShow},       {"propose", runPropose},
    {"import", runImport},
    {"status", runStatus},   {"stop", runStatus},   {"sync", runSync},
};

static const Command *commandNamed(const QString &name) {
    const auto it = std::find_if(std::begin(kCommands), std::end(kCommands),
                                 [&](const Command &command) { return name == QLatin1String(command.name); });
    return it == std::end(kCommands) ? nullptr : it;
}

bool isCatalogCommand(const QString &command) { return commandNamed(command); }

int runCatalogCommand(const QStringList &args) { return commandNamed(args.value(1))->run(args); }

static int readCatalog(const QStringList &args) {
    const QString command = args.value(1);
    const bool isSearch = command == QLatin1String("search");
    const bool isStats = command == QLatin1String("stats");
    const bool isInfo = command == QLatin1String("info");
    const bool isPeople = command == QLatin1String("people");

    using Names = std::initializer_list<const char *>;
    CommandLine line(args,
                     isSearch   ? Names{"json", "favorite", "no-location", "oldest", "with-gps", "check"}
                     : isStats  ? Names{"json", "favorite", "no-location"}
                     : isInfo   ? Names{"json", "ocr", "with-gps"}
                     : isPeople ? Names{"json", "all", "photos"}
                                : Names{"json"},
                     isSearch  ? Names{"from", "to", "album", "kind", "camera", "lens", "filename", "place", "near", "radius", "library", "person",
                                       "text", "like", "min-score", "around", "window-minutes", "limit", "offset", "ocr"}
                     : isStats ? Names{"from", "to", "album", "kind", "camera", "lens", "filename", "place", "near", "radius", "library", "person", "by"}
                               : Names{});
    if (const auto ended = line.parse(helpFor(command)))
        return *ended;
    const auto given = [&line](const char *name) { return line.given(name); };
    const auto value = [&line](const char *name) { return line.value(name); };
    const QStringList ids = line.words();
    if (isInfo && ids.isEmpty())
        return usageError(command, QStringLiteral("give at least one photo id"));
    if (!isInfo && !ids.isEmpty())
        return usageError(command, QStringLiteral("unexpected argument \"%1\"").arg(ids.first()));

    query::Filters filters;
    query::Page page;
    query::StatsBy by = query::StatsBy::Kind;
    const bool byContent = isSearch && (given("text") || given("like"));
    const bool byText = isSearch && given("ocr");
    const bool byPerson = (isSearch || isStats) && given("person");
    std::optional<double> minScore;
    page.withGps = (isSearch || isInfo) && given("with-gps");

    if (isSearch || isStats) {
        QVector<const char *> named{"from", "to", "album", "kind", "camera", "lens", "filename", "place", "person"};
        if (isSearch)
            named << "text" << "like";
        for (const char *name : std::as_const(named)) {
            const QStringList values = line.values(name);
            if (std::any_of(values.cbegin(), values.cend(), [](const QString &each) { return each.trimmed().isEmpty(); }))
                return usageError(command, QStringLiteral("--%1 needs a value").arg(QLatin1String(name)));
        }
        if (given("from") && !parseDate(value("from"), &filters.from))
            return usageError(command, QStringLiteral("--from takes a date as YYYY-MM-DD"));
        if (given("to") && !parseDate(value("to"), &filters.to))
            return usageError(command, QStringLiteral("--to takes a date as YYYY-MM-DD"));
        if (given("from") && given("to") && filters.from > filters.to)
            return usageError(command, QStringLiteral("--from is later than --to"));
        filters.album = value("album");
        filters.kind = value("kind");
        if (given("kind") && !query::isKnownKind(filters.kind))
            return usageError(command, QStringLiteral("--kind is one of %1")
                                           .arg(query::kindNames().join(QStringLiteral(", "))));
        filters.favorite = given("favorite");
        filters.camera = value("camera");
        filters.lens = value("lens");
        if (given("filename"))
            filters.fileNames = {value("filename").trimmed()};
        filters.places = line.values("place");
        if (given("near")) {
            const QStringList parts = value("near").split(QLatin1Char(','));
            bool latOk = false, lonOk = false;
            query::LatLon near;
            if (parts.size() == 2) {
                near.lat = parts[0].trimmed().toDouble(&latOk);
                near.lon = parts[1].trimmed().toDouble(&lonOk);
            }
            // Written so that NaN fails too.
            if (!latOk || !lonOk || !(std::abs(near.lat) <= 90) || !(std::abs(near.lon) <= 180))
                return usageError(command, QStringLiteral("--near takes <lat>,<lon> in degrees"));
            filters.near = near;
        }
        if (given("near") && given("place"))
            return usageError(command, QStringLiteral("use --place or --near, not both"));
        filters.noLocation = given("no-location");
        if (filters.noLocation && (given("place") || given("near")))
            return usageError(command, QStringLiteral("--no-location can't be used with --place or --near"));
        if (given("radius")) {
            bool ok = false;
            filters.radiusKm = value("radius").toDouble(&ok);
            if (!ok || !(filters.radiusKm > 0 && filters.radiusKm <= 20040))
                return usageError(command, QStringLiteral("--radius takes a distance in km above 0"));
            if (!given("near") && !given("place"))
                return usageError(command, QStringLiteral("--radius needs --place or --near"));
        }
        if (given("library")) {
            const QString library = value("library");
            if (library == QLatin1String("personal"))
                filters.library = chitra::Library::Personal;
            else if (library == QLatin1String("shared"))
                filters.library = chitra::Library::Shared;
            else if (library != QLatin1String("all"))
                return usageError(command, QStringLiteral("--library is personal, shared or all"));
        }
        if (isSearch) {
            bool ok = false;
            const QString words = value("ocr");
            const auto inWord = [](QChar c) { return c.isLetterOrNumber() || c.isSurrogate(); };
            if (byText && std::none_of(words.cbegin(), words.cend(), inWord))
                return usageError(command, QStringLiteral("--ocr needs a word to look for"));
            if (given("text") && given("like"))
                return usageError(command, QStringLiteral("use --text or --like, not both"));
            if (given("check") && !given("text"))
                return usageError(command, QStringLiteral("--check needs --text: it is about a description"));
            page.oldestFirst = given("oldest");
            if (page.oldestFirst && byContent)
                return usageError(command, QStringLiteral("--oldest can't be used with --text or --like: "
                                                          "those are ranked by content"));
            if (given("min-score")) {
                if (!byContent && !byPerson)
                    return usageError(command, QStringLiteral("--min-score needs --text, --like or --person"));
                minScore = value("min-score").toDouble(&ok);
                if (!ok || !(std::abs(*minScore) <= 1))
                    return usageError(command, QStringLiteral("--min-score is from -1 to 1"));
            }
            if (!line.number("limit", 1, query::kMaxLimit, &page.limit))
                return usageError(command, QStringLiteral("--limit is from 1 to %1").arg(query::kMaxLimit));
            if (!line.number("offset", 0, INT_MAX, &page.offset))
                return usageError(command, QStringLiteral("--offset is 0 or more"));
            if (given("around") && value("around").trimmed().isEmpty())
                return usageError(command, QStringLiteral("--around needs a photo id"));
            if (given("window-minutes") && !given("around"))
                return usageError(command, QStringLiteral("--window-minutes needs --around"));
            int minutes = 30;
            if (!line.number("window-minutes", 1, 10080, &minutes))
                return usageError(command, QStringLiteral("--window-minutes is from 1 to 10080"));
            if (given("around"))
                filters.windowMs = qint64(minutes) * 60000;
        }
        if (isStats) {
            const auto named = std::find(std::begin(query::kStatsByNames), std::end(query::kStatsByNames), value("by"));
            if (named != std::end(query::kStatsByNames))
                by = query::StatsBy(named - std::begin(query::kStatsByNames));
            else
                return usageError(command, QStringLiteral("--by is camera, lens, year, month, day, kind, country, state, place or person"));
        }
    }

    const chitra::BackendOptions paths = chitra::defaultBackendOptions();
    query::Catalog catalog(paths.dataDir, paths.cacheDir);
    QString error;
    if (!catalog.open(&error, query::Catalog::Upgrade::WhenAlone))
        return runtimeError(error);

    if (isSearch && given("around")) {
        const QString aroundId = value("around");
        const query::CachedFile ref = catalog.find(aroundId, {}, &error);
        if (!error.isEmpty())
            return runtimeError(error);
        if (ref.source.isEmpty())
            return runtimeError(QStringLiteral("no photo with id %1").arg(aroundId));
        if (ref.captureEpochMs == 0)
            return runtimeError(QStringLiteral("photo %1 has no capture time").arg(aroundId));
        filters.aroundMs = ref.captureEpochMs;
        filters.excludeId = ref.id;
    }

    const bool json = given("json");
    QJsonObject fresh = freshness(paths, catalog);
    qint64 notIndexed = -1;
    QJsonObject result;
    QStringList weakPeople;
    QJsonArray list;
    QVector<QStringList> people; // all of them have to be in a photo
    if (byPerson) {
        for (const QString &name : line.values("person"))
            people << QStringList{name};
    }
    if (isSearch && (byContent || byText || byPerson)) {
        const QString text = value("text"), words = value("ocr");
        const bool described = given("text");
        query::CachedFile like;
        if (given("like")) {
            const QString id = value("like");
            // The index may still hold a photo hidden since: that one isn't to be found.
            like = catalog.find(id, {}, &error);
            if (!error.isEmpty())
                return runtimeError(error);
            if (like.source.isEmpty())
                return runtimeError(QStringLiteral("no photo with id %1").arg(id));
        }
        query::IndexSearch wanted{words, {}, byContent ? minScore : std::nullopt, like.source.isEmpty() ? QString() : like.id};
        wanted.people = people;
        if (!byContent)
            wanted.minPerson = minScore;
        wanted.surestFirst = byPerson && !page.oldestFirst;
        wanted.bestTextFirst = byText && !byContent && !byPerson && !page.oldestFirst;
        wanted.description = text;
        QByteArray vector;
        if (described) {
            // Before the model is loaded for nothing.
            chitra::IndexReader index(paths.dataDir);
            if (!index.open(byText) || (byPerson && !catalog.canFind(wanted.people, index, &error)))
                return runtimeError(index.failure().code.isEmpty() ? error : indexError(index.failure()));
            vector = describe(text, &error);
            if (!error.isEmpty())
                return runtimeError(error);
        }
        QHash<QString, chitra::Likely> checked;
        if (given("check")) {
            // The answer takes seconds, so nothing is being read meanwhile. The search goes by what the photos are called.
            QStringList photos;
            {
                chitra::IndexReader index(paths.dataDir);
                if (index.open(byText) && index.describedVector(vector, &wanted.vector)) {
                    for (const query::Matches::Match &photo : catalog.match(filters, index, wanted, chitra::kCheckedPhotos, &error).photos)
                        photos << photo.key();
                }
                if (!index.failure().code.isEmpty() || !error.isEmpty())
                    return runtimeError(index.failure().code.isEmpty() ? error : indexError(index.failure()));
            }
            QList<chitra::Likely> likely;
            if (!photos.isEmpty() && !checkPhotos(text, photos, &likely, &error))
                return runtimeError(error);
            for (qsizetype i = 0; i < likely.size(); ++i)
                checked.insert(photos.at(i), likely.at(i));
        }
        chitra::IndexReader index(paths.dataDir);
        if (index.open(byText) && (!described || index.describedVector(vector, &wanted.vector))
            && (like.source.isEmpty() || index.storedVector(like.source, like.id, &wanted.vector)))
            result = catalog.search(filters, page, index, wanted, &error, given("check") ? &checked : nullptr);
        if (!byText && !byPerson) // text is read and faces are looked for later: this number says nothing of them
            notIndexed = catalog.notIndexed(index);
        if (!index.failure().code.isEmpty())
            return runtimeError(indexError(index.failure()));
    } else if (isSearch)
        result = catalog.search(filters, page, &error);
    else if (isStats && (byPerson || by == query::StatsBy::Person)) {
        chitra::IndexReader index(paths.dataDir);
        if (index.open(false))
            result = catalog.stats(by, filters, &error, &index, people);
        if (!index.failure().code.isEmpty())
            return runtimeError(indexError(index.failure()));
    } else if (isStats)
        result = catalog.stats(by, filters, &error);
    else if (isInfo) {
        result = catalog.info(ids, page.withGps, &error);
        if (error.isEmpty()) {
            chitra::IndexReader index(paths.dataDir);
            QString peopleError;
            if (index.open(/*needsText=*/false, /*checkEmbeddingModel=*/false)
                && !catalog.addInfoPeople(&result, index, &peopleError) && !peopleError.isEmpty())
                note(QStringLiteral("can't read people: %1").arg(peopleError));
        }
        if (error.isEmpty() && given("ocr"))
            addText(&result, paths.dataDir, &error);
    } else if (isPeople) {
        result = catalog.people(given("all"), &error);
        if (error.isEmpty() && given("photos"))
            addPhotoCounts(&result, catalog, paths.dataDir);
    } else
        list = catalog.albums(&error);
    if (!error.isEmpty())
        return runtimeError(error);
    if (result.contains(QStringLiteral("person_weak"))) {
        weakPeople = result.value(QStringLiteral("person_weak")).toVariant().toStringList();
        result.insert(QStringLiteral("person_weak"), true);
    }

    if (notIndexed >= 0)
        addNotIndexed(&fresh, notIndexed);
    if (!json)
        noteAge(fresh);

    // What --place turned out to mean, when that may not be what was asked.
    for (const QJsonValue &each : result.value(QStringLiteral("area")).toArray()) {
        const QJsonObject area = each.toObject();
        const QString areaKind = area.value(QStringLiteral("kind")).toString();
        const QString name = area.value(QStringLiteral("name")).toString();
        if (areaKind == QLatin1String("town") && given("radius"))
            note(QStringLiteral("--radius is ignored for %1: it finds the photos named after that town").arg(name));
        else if (!areaKind.isEmpty() && areaKind != QLatin1String("place") && given("radius"))
            note(QStringLiteral("--radius is ignored for %1: it is matched by its outline").arg(name));
        if (area.contains(QStringLiteral("also"))) {
            QStringList others;
            for (const QJsonValue &other : area.value(QStringLiteral("also")).toArray())
                others << QLatin1Char('"') + other.toString() + QLatin1Char('"');
            note(QStringLiteral("matched the %1 %2; also --place %3").arg(areaKind, name, others.join(QStringLiteral(" or "))));
        }
    }
    // What a place and the dates left out.
    const QJsonObject unlocated = result.value(QStringLiteral("no_location")).toObject();
    if (!unlocated.isEmpty()) {
        const qint64 total = unlocated.value(QStringLiteral("total")).toInteger();
        // --radius goes too: it needs one of the two.
        note(QStringLiteral("%1 without a location %2 the description too (best score %3): --no-location in place of --%4%5 lists %6")
                 .arg(total == 1 ? QStringLiteral("1 photo") : QStringLiteral("%1 photos").arg(total),
                      total == 1 ? QStringLiteral("matches") : QStringLiteral("match"),
                      QString::number(unlocated.value(QStringLiteral("best_score")).toDouble()),
                      filters.near ? QStringLiteral("near") : QStringLiteral("place"),
                      given("radius") ? QStringLiteral(" and --radius") : QString(),
                      total == 1 ? QStringLiteral("it") : QStringLiteral("them")));
    }
    const QJsonObject elsewhere = result.value(QStringLiteral("without_place_and_dates")).toObject();
    if (!elsewhere.isEmpty()) {
        QStringList left;
        for (const char *name : {"place", "near", "radius", "from", "to"}) {
            if (given(name))
                left << QStringLiteral("--") + QLatin1String(name);
        }
        const QString last = left.takeLast();
        const qint64 total = elsewhere.value(QStringLiteral("total")).toInteger();
        note(QStringLiteral("nothing here scores %1 or more; without %2 %3 (best score %4)")
                 .arg(QString::number(std::max(query::kMinDescriptionScore, minScore.value_or(query::kMinDescriptionScore))),
                      left.isEmpty() ? last : left.join(QStringLiteral(", ")) + QStringLiteral(" and ") + last,
                      total == 1 ? QStringLiteral("1 photo does") : QStringLiteral("%1 photos do").arg(total),
                      QString::number(elsewhere.value(QStringLiteral("best_score")).toDouble())));
    }

    const auto printWeak = [&] {
        if (!weakPeople.isEmpty())
            out(clean(QStringLiteral("These matches are unsure: iCloud has few or unclear reference pictures of %1.")
                          .arg(weakPeople.join(QStringLiteral(" and ")))));
    };
    if (json) {
        if (command == QLatin1String("albums"))
            result.insert(command, list);
        result.insert(QStringLiteral("catalog"), fresh);
        const QJsonDocument document(result);
        out(QString::fromUtf8(document.toJson(QJsonDocument::Compact)));
    } else if (isSearch) {
        const QJsonArray assets = result.value(QStringLiteral("assets")).toArray();
        for (const QJsonValue &asset : assets)
            out(assetLine(asset.toObject()));
        const qint64 total = result.value(QStringLiteral("total")).toInteger(), partial = result.value(QStringLiteral("partial_total")).toInteger();
        QStringList parts;
        if (partial != 0)
            parts << QStringLiteral("%1 exact, %2 partial").arg(total - partial).arg(partial);
        if (given("check") && total > partial) // else there was nothing to look at
            parts << QStringLiteral("%1 of %2 checked confirmed")
                         .arg(result.value(QStringLiteral("confirmed_total")).toInteger())
                         .arg(result.value(QStringLiteral("checked_total")).toInteger());
        const QString count = QStringLiteral("%1 of %2").arg(assets.size()).arg(total);
        out(parts.isEmpty() ? count : count + QStringLiteral(": ") + parts.join(QStringLiteral("; ")));
        printWeak();
    } else if (isStats) {
        out(QStringLiteral("count  favorites  %1").arg(result.value(QStringLiteral("by")).toString()));
        for (const QJsonValue &value : result.value(QStringLiteral("groups")).toArray()) {
            const QJsonObject group = value.toObject();
            out(clean(QStringLiteral("%1  %2  %3")
                          .arg(group.value(QStringLiteral("count")).toInteger(), 5)
                          .arg(group.value(QStringLiteral("favorites")).toInteger(), 9)
                          .arg(group.value(QStringLiteral("key")).toString(QStringLiteral("(unknown)")))));
        }
        out(QStringLiteral("%1 matching").arg(result.value(QStringLiteral("total")).toInteger()));
        printWeak();
    } else if (isInfo) {
        printInfo(result);
    } else if (isPeople) {
        const QJsonArray people = result.value(QStringLiteral("people")).toArray();
        const bool counted = !people.isEmpty() && people.first().toObject().contains(QStringLiteral("photos"));
        out((counted ? QStringLiteral("photos  ") : QString()) + QStringLiteral("crops  cached  id  name"));
        for (const QJsonValue &value : people) {
            const QJsonObject person = value.toObject();
            const QJsonValue photos = person.value(QStringLiteral("photos"));
            out(clean((counted ? QStringLiteral("%1  ").arg(photos.isNull() ? QStringLiteral("-") : QString::number(photos.toInteger()), 6)
                               : QString())
                      + QStringLiteral("%1  %2  ")
                          .arg(person.value(QStringLiteral("crops")).toInteger(), 5)
                          .arg(person.value(QStringLiteral("cached_crops")).toInteger(), 6)
                      + person.value(QStringLiteral("id")).toString() + QStringLiteral("  ")
                      + person.value(QStringLiteral("name")).toString(QStringLiteral("(no name)"))
                      + (person.value(QStringLiteral("pet")).toBool() ? QStringLiteral("  (pet)") : QString())));
        }
    } else {
        for (const QJsonValue &value : std::as_const(list)) {
            const QJsonObject album = value.toObject();
            out(clean(QStringList{album.value(QStringLiteral("id")).toString(),
                                  album.value(QStringLiteral("kind")).toString(),
                                  QString::number(album.value(QStringLiteral("count")).toInteger()),
                                  album.value(QStringLiteral("parent")).toString(QStringLiteral("-")),
                                  album.value(QStringLiteral("title")).toString()}
                          .join(QStringLiteral("  "))));
        }
    }

    int code = 0;
    if (isInfo) {
        for (const QJsonValue &value : result.value(QStringLiteral("assets")).toArray()) {
            if (!value.toObject().value(QStringLiteral("found")).toBool())
                code = runtimeError(QStringLiteral("no photo with id %1")
                                        .arg(value.toObject().value(QStringLiteral("id")).toString()));
        }
    }
    return code;
}

} // namespace cli
