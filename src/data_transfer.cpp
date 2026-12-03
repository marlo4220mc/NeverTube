#include "data_transfer.h"

#include <QByteArray>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QHash>
#include <QTemporaryDir>
#include <QString>
#include <QStringList>
#include <QVector>

#include "db/app_database.h"
#include "zip_reader.h"
#include "db/repositories.h"

#include <cstdio>
#include <utility>

// Data transfer (export / import): pure parsing and formatting. No repos, no
// DB, no network. See the header for the format contract (NewPipe JSON +
// Google Takeout CSV/ZIP).

namespace data_transfer
{

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Extracts the channel id from a NewPipe-style URL
// ("https://www.youtube.com/channel/<id>"). Returns empty when not found.
static QString channelIdFromUrl(const QString &url)
{
    const QString marker = QLatin1String("/channel/");
    const int i = url.indexOf(marker);
    if (i < 0)
        return QString();
    const QString tail = url.mid(i + marker.size());
    const int slash = tail.indexOf(QLatin1Char('/'));
    const QString id = slash < 0 ? tail : tail.left(slash);
    // A channel id is 24 characters (e.g. "UCsXVk37bltHxD1rDPwtNM8Q").
    if (id.size() != 24)
        return QString();
    return id;
}

// Splits a CSV line into fields, respecting simple double-quoted fields.
static QVector<QStringList> csvRows(const QByteArray &bytes)
{
    QString text = QString::fromUtf8(bytes);
    if (!text.isEmpty() && text.front() == QChar(0xfeff))
        text.remove(0, 1);
    QVector<QStringList> rows;
    QStringList record;
    QString cell;
    bool quoted = false;
    for (int i = 0; i < text.size(); ++i) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('"')) {
            if (quoted && i + 1 < text.size()
                && text.at(i + 1) == QLatin1Char('"')) {
                cell += c;
                ++i;
            } else {
                quoted = !quoted;
            }
        } else if (c == QLatin1Char(',') && !quoted) {
            record.append(cell);
            cell.clear();
        } else if ((c == QLatin1Char('\n') || c == QLatin1Char('\r'))
                   && !quoted) {
            if (c == QLatin1Char('\r') && i + 1 < text.size()
                && text.at(i + 1) == QLatin1Char('\n'))
                ++i;
            record.append(cell);
            cell.clear();
            if (!(record.size() == 1 && record.first().isEmpty()))
                rows.append(record);
            record.clear();
        } else {
            cell += c;
        }
    }
    if (!record.isEmpty() || !cell.isEmpty()) {
        record.append(cell);
        if (!(record.size() == 1 && record.first().isEmpty()))
            rows.append(record);
    }
    return rows;
}

// The base name (without the directory) of a path inside a zip.
static QString baseName(const QString &path)
{
    return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}

// ---------------------------------------------------------------------------
// EXPORT
// ---------------------------------------------------------------------------

QByteArray exportJson(const QVector<Subscription> &subscriptions,
                      const NevertubeData &nevertube,
                      const QString &appVersion, int appVersionInt)
{
    QJsonArray subs;
    for (const Subscription &s : subscriptions) {
        QJsonObject o;
        o.insert(QStringLiteral("service_id"), s.serviceId);
        o.insert(QStringLiteral("url"), s.url);
        o.insert(QStringLiteral("name"), s.name);
        subs.append(o);
    }

    QJsonObject root;
    root.insert(QStringLiteral("app_version"), appVersion);
    root.insert(QStringLiteral("app_version_int"), appVersionInt);
    root.insert(QStringLiteral("subscriptions"), subs);

    // The "nevertube" block: NewPipe's ImportExportJsonHelper ignores it (it
    // only reads "subscriptions"), so the file stays a valid NewPipe backup
    // while carrying NeverTube's own data for a full reinstall.
    QJsonObject nt;
    if (!nevertube.playlists.isEmpty()) {
        QJsonArray pls;
        for (const Playlist &p : nevertube.playlists) {
            QJsonObject po;
            po.insert(QStringLiteral("title"), p.title);
            QJsonArray videos;
            for (const QString &id : p.videoIds)
                videos.append(id);
            po.insert(QStringLiteral("videos"), videos);
            pls.append(po);
        }
        nt.insert(QStringLiteral("playlists"), pls);
    }
    if (!nevertube.watchLater.isEmpty()) {
        QJsonArray wl;
        for (const QString &id : nevertube.watchLater)
            wl.append(id);
        nt.insert(QStringLiteral("watch_later"), wl);
    }
    if (!nevertube.historyBreaks.isEmpty()) {
        QJsonArray h;
        for (const HistoryEntry &e : nevertube.historyBreaks) {
            QJsonObject ho;
            ho.insert(QStringLiteral("video_id"), e.videoId);
            ho.insert(QStringLiteral("position_ms"), e.positionMs);
            h.append(ho);
        }
        nt.insert(QStringLiteral("history"), h);
    }
    if (!nevertube.favorites.isEmpty()) {
        QJsonArray f;
        for (const QString &id : nevertube.favorites)
            f.append(id);
        nt.insert(QStringLiteral("favorites"), f);
    }
    if (!nevertube.starred.isEmpty()) {
        QJsonArray s;
        for (const QString &id : nevertube.starred)
            s.append(id);
        nt.insert(QStringLiteral("starred"), s);
    }
    root.insert(QStringLiteral("nevertube"), nt);

    return QJsonDocument(root).toJson(QJsonDocument::Indented);
}

// ---------------------------------------------------------------------------
// IMPORT — NewPipe / NeverTube JSON
// ---------------------------------------------------------------------------

ImportResult importNewpipeJson(const QByteArray &json)
{
    ImportResult res;
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if (doc.isNull() || !doc.isObject()) {
        res.error = err.errorString().isEmpty()
                        ? QStringLiteral("invalid json")
                        : err.errorString();
        return res;
    }
    const QJsonObject root = doc.object();

    // Subscriptions: the only thing NewPipe reads.
    const QJsonArray subs = root.value(QStringLiteral("subscriptions")).toArray();
    for (const QJsonValue &v : subs) {
        const QJsonObject o = v.toObject();
        if (o.isEmpty())
            continue;
        Subscription s;
        s.serviceId = o.value(QStringLiteral("service_id")).toInt();
        s.url = o.value(QStringLiteral("url")).toString();
        s.name = o.value(QStringLiteral("name")).toString();
        if (s.serviceId != 0 || channelIdFromUrl(s.url).isEmpty())
            continue;
        res.subscriptions.append(s);
    }

    // The NeverTube block (ignored by NewPipe).
    const QJsonObject nt = root.value(QStringLiteral("nevertube")).toObject();
    if (root.value(QStringLiteral("nevertube")).isObject()) {
        res.hasNevertube = true;
        const QJsonArray pls = nt.value(QStringLiteral("playlists")).toArray();
        for (const QJsonValue &pv : pls) {
            const QJsonObject po = pv.toObject();
            Playlist p;
            p.title = po.value(QStringLiteral("title")).toString();
            const QJsonArray videos = po.value(QStringLiteral("videos")).toArray();
            for (const QJsonValue &vid : videos) {
                const QString id = vid.toString();
                if (!id.isEmpty())
                    p.videoIds << id;
            }
            if (!p.title.isEmpty() || !p.videoIds.isEmpty())
                res.nevertube.playlists.append(p);
        }
        const QJsonArray wl = nt.value(QStringLiteral("watch_later")).toArray();
        for (const QJsonValue &v : wl) {
            const QString id = v.toString();
            if (!id.isEmpty())
                res.nevertube.watchLater << id;
        }
        const QJsonArray h = nt.value(QStringLiteral("history")).toArray();
        for (const QJsonValue &hv : h) {
            const QJsonObject ho = hv.toObject();
            HistoryEntry e;
            e.videoId = ho.value(QStringLiteral("video_id")).toString();
            e.positionMs = qMax<qlonglong>(
                0, ho.value(QStringLiteral("position_ms")).toVariant().toLongLong());
            if (!e.videoId.isEmpty())
                res.nevertube.historyBreaks.append(e);
        }
        const QJsonArray f = nt.value(QStringLiteral("favorites")).toArray();
        for (const QJsonValue &v : f) {
            const QString id = v.toString();
            if (!id.isEmpty())
                res.nevertube.favorites << id;
        }
        const QJsonArray s = nt.value(QStringLiteral("starred")).toArray();
        for (const QJsonValue &v : s) {
            const QString id = v.toString();
            if (!id.isEmpty())
                res.nevertube.starred << id;
        }
    }

    return res;
}

// ---------------------------------------------------------------------------
// IMPORT — Google Takeout subscriptions CSV (loose file)
// ---------------------------------------------------------------------------

// The header of the CSV varies by locale, but the columns are ALWAYS in the
// order Channel Id, Channel Url, Channel Title (the same trick
// YoutubeSubscriptionExtractor uses). So we skip the header and read columns
// 0, 1, 2 of every row.
ImportResult importSubscriptionsCsv(const QByteArray &csv)
{
    ImportResult res;
    const QVector<QStringList> rows = csvRows(csv);
    if (rows.isEmpty()) {
        res.error = QStringLiteral("empty file");
        return res;
    }
    // Skip the header line (line 0).
    for (int i = 1; i < rows.size(); ++i) {
        const QStringList &fields = rows.at(i);
        if (fields.size() < 3)
            continue;
        const QString id = fields.at(0).trimmed();
        QString url = fields.at(1).trimmed();
        // Normalize http:// to https://, like NewPipe does.
        if (url.startsWith(QLatin1String("http://")))
            url = QLatin1String("https://") + url.mid(7);
        if (!url.startsWith(QLatin1String("https://www.youtube.com/channel/"))) {
            if (id.size() != 24 || !id.startsWith(QLatin1String("UC")))
                continue;
            url = QStringLiteral("https://www.youtube.com/channel/") + id;
        }
        if (channelIdFromUrl(url).size() != 24)
            continue;
        Subscription s;
        s.serviceId = 0;  // YouTube
        s.url = url;
        s.name = fields.at(2).trimmed();
        res.subscriptions.append(s);
    }
    if (res.subscriptions.isEmpty() && res.error.isEmpty())
        res.warning = QStringLiteral("no subscriptions found");
    return res;
}

// ---------------------------------------------------------------------------
// IMPORT — Google Takeout playlist / watch later CSV
// ---------------------------------------------------------------------------

ImportResult importPlaylistCsv(const QByteArray &csv, const QString &fileName)
{
    ImportResult res;
    const QVector<QStringList> rows = csvRows(csv);
    if (rows.size() < 2)
        return res;

    // Exclude Takeout metadata index files (playlists.csv, Listas de reproducción.csv)
    const QString header = rows.at(0).join(QLatin1Char(',')).toLower();
    if ((header.contains(QLatin1String("playlist id"))
         || header.contains(QString::fromUtf8("id de lista")))
        || (!header.contains(QLatin1String("video id"))
            && !header.contains(QString::fromUtf8("id de vídeo"))
            && !header.contains(QString::fromUtf8("id de video"))))
        return res;

    // Clean title from fileName by stripping ".csv" and "-videos" / "-vídeos"
    QString title = baseName(fileName);
    if (title.endsWith(QLatin1String(".csv"), Qt::CaseInsensitive))
        title.chop(4);
    if (title.endsWith(QString::fromUtf8("-vídeos"), Qt::CaseInsensitive))
        title.chop(7);
    else if (title.endsWith(QLatin1String("-videos"), Qt::CaseInsensitive))
        title.chop(7);

    QStringList ids;
    for (int i = 1; i < rows.size(); ++i) {
        const QStringList &f = rows.at(i);
        if (!f.isEmpty()) {
            const QString id = f.at(0).trimmed();
            if (id.size() == 11)
                ids << id;
        }
    }
    if (ids.isEmpty())
        return res;

    const QString lowerTitle = title.toLower();
    if (lowerTitle == QLatin1String("watch later")
        || lowerTitle.startsWith(QLatin1String("watch later"))
        || lowerTitle.contains(QLatin1String("ver m"))
        || lowerTitle.contains(QString::fromUtf8("ver más"))
        || lowerTitle.contains(QLatin1String("watch later"))) {
        res.nevertube.watchLater = ids;
        res.hasNevertube = true;
    } else if (lowerTitle == QLatin1String("liked videos")
               || lowerTitle.startsWith(QLatin1String("liked videos"))
               || lowerTitle.contains(QLatin1String("me gusta"))
               || lowerTitle.contains(QLatin1String("favorit"))) {
        res.nevertube.favorites = ids;
        res.hasNevertube = true;
    } else {
        Playlist p;
        p.title = title.trimmed();
        p.videoIds = ids;
        res.nevertube.playlists.append(p);
        res.hasNevertube = true;
    }
    return res;
}

// ---------------------------------------------------------------------------
// IMPORT — Google Takeout .zip
// ---------------------------------------------------------------------------

ImportResult importTakeoutZip(const QByteArray &zipData)
{
    ImportResult res;
    QVector<zip_reader::Entry> entries;
    QString zipError;
    if (!zip_reader::listEntries(zipData, &entries, &zipError)) {
        res.error = zipError;
        return res;
    }

    QHash<QString, QByteArray> contents;
    for (const zip_reader::Entry &entry : entries) {
        QByteArray data;
        if (!zip_reader::readEntry(zipData, entry, &data, &zipError)) {
            res.error = QStringLiteral("cannot read %1: %2")
                            .arg(entry.name, zipError);
            return res;
        }
        contents.insert(entry.name, std::move(data));
    }

    // 1. Subscriptions: content-based detection across all CSV files in the zip.
    // Handles English (subscriptions.csv), Spanish (suscripciones.csv), French
    // (abonnements.csv), etc., picking the file with the most subscriptions.
    for (const zip_reader::Entry &entry : entries) {
        if (!entry.name.endsWith(QLatin1String(".csv"), Qt::CaseInsensitive))
            continue;
        const QString lower = entry.name.toLower();
        if (lower.contains(QLatin1String("playlist")) || lower.contains(QLatin1String("lista"))
            || lower.contains(QLatin1String("metadatos")) || lower.contains(QLatin1String("comentario"))
            || lower.contains(QLatin1String("historial")) || lower.contains(QLatin1String("canal")))
            continue;

        const ImportResult subs = importSubscriptionsCsv(contents.value(entry.name));
        if (subs.subscriptions.size() > res.subscriptions.size())
            res.subscriptions = subs.subscriptions;
    }
    // Fallback: search any CSV whose filename contains subscription hints
    if (res.subscriptions.isEmpty()) {
        for (const zip_reader::Entry &entry : entries) {
            if (!entry.name.endsWith(QLatin1String(".csv"), Qt::CaseInsensitive))
                continue;
            const QString b = baseName(entry.name).toLower();
            if (b.contains(QLatin1String("subscri")) || b.contains(QLatin1String("suscrip"))
                || b.contains(QLatin1String("abonn"))) {
                const ImportResult subs = importSubscriptionsCsv(contents.value(entry.name));
                if (subs.subscriptions.size() > res.subscriptions.size())
                    res.subscriptions = subs.subscriptions;
            }
        }
    }

    // 2. Playlists & Watch later: every CSV under any directory containing
    // "playlist" or "lista" (e.g. "playlists/" or "listas de reproducción/").
    for (const zip_reader::Entry &entry : entries) {
        if (!entry.name.endsWith(QLatin1String(".csv"), Qt::CaseInsensitive))
            continue;
        const QString lower = entry.name.toLower();
        if (!lower.contains(QLatin1String("playlist")) && !lower.contains(QLatin1String("lista")))
            continue;

        const ImportResult plRes =
            importPlaylistCsv(contents.value(entry.name), baseName(entry.name));
        if (plRes.hasNevertube) {
            res.nevertube.playlists.append(plRes.nevertube.playlists);
            res.nevertube.watchLater.append(plRes.nevertube.watchLater);
            res.nevertube.favorites.append(plRes.nevertube.favorites);
            res.hasNevertube = true;
        }
    }

    const bool hasSubs = !res.subscriptions.isEmpty();
    const bool hasPlaylists = res.hasNevertube;
    if (!hasSubs && !hasPlaylists)
        res.warning = QStringLiteral("no subscriptions or playlists found in the zip");
    else if (!hasSubs)
        res.warning = QStringLiteral("no subscriptions found in the zip; imported playlists");

    return res;
}

// ---------------------------------------------------------------------------
// IMPORT — dispatcher
// ---------------------------------------------------------------------------

ImportResult importFile(const QByteArray &data, const QString &fileName)
{
    const QString lowerName = fileName.toLower();
    if (lowerName.endsWith(QLatin1String(".zip")))
        return importTakeoutZip(data);
    if (lowerName.endsWith(QLatin1String(".json")))
        return importNewpipeJson(data);

    // Loose CSV (or other text):
    // 1. Try subscriptions CSV
    const ImportResult csvSubs = importSubscriptionsCsv(data);
    if (!csvSubs.subscriptions.isEmpty())
        return csvSubs;

    // 2. Try playlist / watch later CSV
    const ImportResult csvPl = importPlaylistCsv(data, fileName);
    if (csvPl.hasNevertube)
        return csvPl;

    // 3. Fall back to JSON
    const ImportResult json = importNewpipeJson(data);
    if (!json.error.isEmpty())
        return csvSubs;
    return json;
}

// ---------------------------------------------------------------------------
// Channel Verification Parser
// ---------------------------------------------------------------------------

ChannelCheckResult parseChannelCheckResponse(const QByteArray &json,
                                             const QString &fallbackName)
{
    ChannelCheckResult res;
    res.title = fallbackName;

    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if (doc.isNull() || !doc.isObject())
        return res;

    const QJsonObject root = doc.object();

    // YouTube returns an "alerts" array when a channel has been terminated,
    // deleted, banned, or does not exist.
    if (root.contains(QStringLiteral("alerts"))) {
        const QJsonArray alerts = root.value(QStringLiteral("alerts")).toArray();
        if (!alerts.isEmpty())
            return res; // isAlive remains false
    }

    // A live channel has either c4TabbedHeaderRenderer or channelMetadataRenderer
    const QJsonObject header = root.value(QStringLiteral("header")).toObject();
    const QJsonObject tabbed = header.value(QStringLiteral("c4TabbedHeaderRenderer")).toObject();
    if (!tabbed.isEmpty()) {
        res.isAlive = true;
        const QString t = tabbed.value(QStringLiteral("title")).toString();
        if (!t.isEmpty())
            res.title = t;
        const QJsonArray thumbs = tabbed.value(QStringLiteral("avatar")).toObject()
                                      .value(QStringLiteral("thumbnails")).toArray();
        if (!thumbs.isEmpty())
            res.avatarUrl = thumbs.last().toObject().value(QStringLiteral("url")).toString();
        return res;
    }

    const QJsonObject metadata = root.value(QStringLiteral("metadata")).toObject();
    const QJsonObject chMeta = metadata.value(QStringLiteral("channelMetadataRenderer")).toObject();
    if (!chMeta.isEmpty()) {
        res.isAlive = true;
        const QString t = chMeta.value(QStringLiteral("title")).toString();
        if (!t.isEmpty())
            res.title = t;
        const QJsonArray thumbs = chMeta.value(QStringLiteral("avatar")).toObject()
                                      .value(QStringLiteral("thumbnails")).toArray();
        if (!thumbs.isEmpty())
            res.avatarUrl = thumbs.last().toObject().value(QStringLiteral("url")).toString();
        return res;
    }

    return res;
}

// ---------------------------------------------------------------------------
// Selftest
// ---------------------------------------------------------------------------

namespace
{
static void append16(QByteArray *out, quint16 value)
{
    out->append(char(value & 0xff));
    out->append(char((value >> 8) & 0xff));
}

static void append32(QByteArray *out, quint32 value)
{
    append16(out, quint16(value & 0xffff));
    append16(out, quint16((value >> 16) & 0xffff));
}

// One file of the synthetic test archive. `payload` is what the archive
// stores (the plain bytes for STORE, the DEFLATE stream for 8) and `plain` is
// what the importer must get back.
struct TestZipFile
{
    QString name;
    QByteArray plain;
    QByteArray payload;
    quint16 method = 0;
};

static TestZipFile storedFile(const QString &name, const QByteArray &data)
{
    TestZipFile file;
    file.name = name;
    file.plain = data;
    file.payload = data;
    return file;
}

static TestZipFile deflatedFile(const QString &name, const QByteArray &plain,
                                const QByteArray &deflated)
{
    TestZipFile file;
    file.name = name;
    file.plain = plain;
    file.payload = deflated;
    file.method = 8;
    return file;
}

QByteArray buildTestZip(const QList<TestZipFile> &entries)
{
    struct CentralEntry {
        QByteArray name;
        quint32 crc = 0;
        quint32 compressed = 0;
        quint32 size = 0;
        quint16 method = 0;
        quint32 offset = 0;
    };
    QByteArray out;
    QVector<CentralEntry> central;
    for (const TestZipFile &e : entries) {
        const QByteArray name = e.name.toUtf8();
        CentralEntry info{name, zip_reader::crc32(e.plain),
                          static_cast<quint32>(e.payload.size()),
                          static_cast<quint32>(e.plain.size()), e.method,
                          static_cast<quint32>(out.size())};
        append32(&out, 0x04034b50);
        append16(&out, 20); append16(&out, 0x0800); append16(&out, info.method);
        append16(&out, 0); append16(&out, 0);
        append32(&out, info.crc); append32(&out, info.compressed);
        append32(&out, info.size);
        append16(&out, static_cast<quint16>(name.size())); append16(&out, 0);
        out.append(name); out.append(e.payload);
        central.append(info);
    }
    const quint32 centralOffset = static_cast<quint32>(out.size());
    for (const CentralEntry &info : central) {
        append32(&out, 0x02014b50);
        append16(&out, 20); append16(&out, 20);
        append16(&out, 0x0800); append16(&out, info.method);
        append16(&out, 0); append16(&out, 0);
        append32(&out, info.crc); append32(&out, info.compressed);
        append32(&out, info.size);
        append16(&out, static_cast<quint16>(info.name.size()));
        append16(&out, 0); append16(&out, 0); append16(&out, 0);
        append16(&out, 0); append32(&out, 0); append32(&out, info.offset);
        out.append(info.name);
    }
    const quint32 centralSize = static_cast<quint32>(out.size()) - centralOffset;
    append32(&out, 0x06054b50);
    append16(&out, 0); append16(&out, 0);
    append16(&out, static_cast<quint16>(central.size()));
    append16(&out, static_cast<quint16>(central.size()));
    append32(&out, centralSize); append32(&out, centralOffset); append16(&out, 0);
    return out;
}
}  // namespace

bool dataTransferSelfTest()
{
    int failures = 0;
    const auto expect = [&failures](bool cond, const char *what) {
        if (!cond) {
            ++failures;
            std::fprintf(stderr, "  data-transfer FAIL: %s\n", what);
        }
    };

    // 1. Export round-trip: build a payload, export it, re-import it.
    {
        QVector<Subscription> subs;
        Subscription s;
        s.serviceId = 0;
        s.url = QStringLiteral("https://www.youtube.com/channel/UCsXVk37bltHxD1rDPwtNM8Q");
        s.name = QStringLiteral("Kurzgesagt \u2013 In a Nutshell");
        subs.append(s);
        s.url = QStringLiteral("https://www.youtube.com/channel/UCEOXxzW2vU0P-0THehuIIeg");
        s.name = QStringLiteral("CaptainDisillusion");
        subs.append(s);

        NevertubeData nt;
        Playlist p;
        p.title = QStringLiteral("Mi lista");
        p.videoIds << QStringLiteral("dQw4w9WgXcQ") << QStringLiteral("abcdefghijk");
        nt.playlists.append(p);
        nt.watchLater << QStringLiteral("later1");
        HistoryEntry h;
        h.videoId = QStringLiteral("hist1");
        h.positionMs = 12345;
        nt.historyBreaks.append(h);
        nt.favorites << QStringLiteral("fav1");
        nt.starred << QStringLiteral("star1");

        const QByteArray json = exportJson(subs, nt, QStringLiteral("0.2.0"), 3);
        expect(!json.isEmpty(), "exportJson produces bytes");

        const QJsonDocument doc = QJsonDocument::fromJson(json);
        expect(doc.isObject(), "exportJson is a JSON object");
        expect(doc.object().contains(QStringLiteral("subscriptions")),
               "exportJson has subscriptions[]");
        expect(doc.object().contains(QStringLiteral("nevertube")),
               "exportJson has nevertube");

        const ImportResult back = importNewpipeJson(json);
        expect(back.error.isEmpty(), "re-import of export has no error");
        expect(back.subscriptions.size() == 2, "re-import reads 2 subscriptions");
        expect(back.subscriptions.at(0).url == subs.at(0).url,
               "re-import keeps the channel url");
        expect(back.subscriptions.at(0).name == subs.at(0).name,
               "re-import keeps the channel name");
        expect(back.hasNevertube, "re-import detects the nevertube block");
        expect(back.nevertube.playlists.size() == 1, "re-import reads the playlist");
        expect(back.nevertube.playlists.at(0).title == QStringLiteral("Mi lista"),
               "re-import keeps the playlist title");
        expect(back.nevertube.playlists.at(0).videoIds.size() == 2,
               "re-import keeps the playlist videos");
        expect(back.nevertube.watchLater.size() == 1, "re-import keeps watch later");
        expect(back.nevertube.historyBreaks.size() == 1, "re-import keeps history");
        expect(back.nevertube.historyBreaks.at(0).positionMs == 12345,
               "re-import keeps the history position");
        expect(back.nevertube.favorites.size() == 1, "re-import keeps favorites");
        expect(back.nevertube.starred.size() == 1, "re-import keeps starred");
    }

    // 2. Google Takeout subscriptions CSV (en and es headers).
    {
        const char *csvEn =
            "Channel Id,Channel Url,Channel Title\n"
            "UC1JTQBa5QxZCpXrFSkMxmPw,http://www.youtube.com/channel/UC1JTQBa5QxZCpXrFSkMxmPw,\"Raycevick, Channel\"\n"
            "UCFl7yKfcRcFmIUbKeCA-SJQ,http://www.youtube.com/channel/UCFl7yKfcRcFmIUbKeCA-SJQ,Joji\r\n";
        const ImportResult r = importSubscriptionsCsv(QByteArray(csvEn));
        expect(r.error.isEmpty(), "takeout csv en parses");
        expect(r.subscriptions.size() == 2, "takeout csv en reads 2");
        expect(r.subscriptions.at(0).url.startsWith(QLatin1String("https://")),
               "takeout csv normalizes http to https");
        expect(r.subscriptions.at(0).name == QStringLiteral("Raycevick, Channel"),
               "takeout csv parses quoted comma");

        const char *csvEs =
            "Id del canal,URL del canal,Título del canal\n"
            "UC1JTQBa5QxZCpXrFSkMxmPw,https://www.youtube.com/channel/UC1JTQBa5QxZCpXrFSkMxmPw,Canal Uno\n";
        const ImportResult r2 = importSubscriptionsCsv(QByteArray(csvEs));
        expect(r2.subscriptions.size() == 1, "takeout csv es reads 1");
        expect(r2.subscriptions.at(0).name == QStringLiteral("Canal Uno"),
               "takeout csv es keeps the title");
    }

    {
        const QByteArray csv = QByteArray::fromHex("efbbbf")
            + QByteArrayLiteral("Channel Id,Channel Url,Channel Title\r\n"
                "UC1JTQBa5QxZCpXrFSkMxmPw,https://www.youtube.com/channel/UC1JTQBa5QxZCpXrFSkMxmPw,\"Line one\r\nLine two\"\r\n");
        const ImportResult result = importSubscriptionsCsv(csv);
        expect(result.subscriptions.size() == 1
                   && result.subscriptions.first().name
                          == QStringLiteral("Line one\r\nLine two"),
               "takeout CSV handles BOM, CRLF and embedded newline");
    }

    // 2b. The raw DEFLATE decoder (RFC 1951) that the ZIP reader uses, with
    // no zlib at all. The vectors were produced with zlib (-15 window) and are
    // decoded verbatim: stored, fixed-Huffman and dynamic-Huffman blocks.
    {
        struct Vector {
            const char *what;
            const char *compressed;
            const char *plain;
        };
        const Vector vectors[] = {
            {"stored deflate block decodes",
             "012a00d5ff73746f72656420626c6f636b207061796c6f61643a206e657665"
             "7274756265207a697020726561646572",
             "73746f72656420626c6f636b207061796c6f61643a206e6576657274756265"
             "207a697020726561646572"},
            {"fixed deflate block decodes", "4b4c4a0600", "616263"},
            {"dynamic deflate block decodes",
             "6d535b1283200cbc0a5743a403537c0ca2ad3d7d0b9bd0c4f107ca26bb9b47"
             "5d933d53dc8af9c4d5bc6c71c1f8f7bae462667ff86cca3e7833ed5b74c605"
             "3bcf3e015a991727911d7ec892cf9e3afa47b2c54b2d78e06c00e7b4071311"
             "070deee4a32854295daa127ad025e5744d6c08933a84c1bae7ceb3a880ea9b"
             "042949b3a98eca91b9745194edfb0055df5be84ddeb5c3e47a6456d4333be2"
             "e897bf3a3289ceeb01d873a819168742ed02d5e0add6743f05c8b24997870a"
             "82c490cbbcd97bf5bef451215dbedc294da24981c882e4049005b0aeae7da9"
             "f4fad75623841020f16db49fd41c82d09285a154e03841f802",
             "706c61796c697374207a6970207761746368206578706f7274206e6576657220"
             "74756265206d75736963206368616e6e656c207475626520706c61796c6973"
             "7420696d706f7274206e6576657220686973746f7279206368616e6e656c20"
             "6465666c617465206e65766572207475626520776174636820776174636820"
             "74756265206465666c6174652074756265206368616e6e656c207761746368"
             "206e65766572206d7573696320696d706f72742074756265206465666c6174"
             "65206578706f7274206578706f727420696d706f7274206e6576657220696d"
             "706f727420696d706f7274207761746368206e65766572206465666c617465"
             "206e65766572206368616e6e656c206d75736963207a6970206261636b7570"
             "207761746368207a6970206368616e6e656c207475626520696d706f727420"
             "6261636b7570206368616e6e656c206d75736963206578706f7274207a6970"
             "207475626520696d706f727420696d706f7274206578706f7274206465666c"
             "61746520706c61796c6973742074756265206368616e6e656c2073686f7274"
             "207475626520696d706f7274206e6576657220696d706f7274206465666c61"
             "7465206c61746572206578706f7274206368616e6e656c2077617463682076"
             "6964656f20706c61796c697374206c6174657220696d706f72742068697374"
             "6f7279206c6174657220706c61796c697374206261636b7570206465666c61"
             "746520766964656f207a69702073686f727420766964656f206465666c6174"
             "65207475626520696d706f7274206261636b7570206368616e6e656c206c61"
             "74657220686973746f727920706c61796c6973742073686f7274206c617465"
             "72206261636b757020696d706f727420747562652074756265206368616e6e"
             "656c207761746368207a697020766964656f20706c61796c697374207a6970"
             "20686973746f7279206c61746572207761746368206e65766572206578706f"
             "7274207475626520766964656f206368616e6e656c20696d706f7274207669"
             "64656f20686973746f7279206d7573696320706c61796c69737420706c6179"
             "6c6973742073686f727420706c61796c69737420696d706f7274206c617465"
             "7220696d706f727420766964656f206c617465722074756265206d75736963"
             "2074756265206261636b7570206c617465722073686f7274206578706f7274"
             "2074756265206e657665722073686f72742073686f7274206261636b7570"},
        };
        for (const Vector &vector : vectors) {
            QByteArray decoded;
            QString error;
            const bool ok = zip_reader::inflateRaw(
                QByteArray::fromHex(vector.compressed), &decoded, 1 << 20,
                &error);
            expect(ok, vector.what);
            if (ok) {
                const QByteArray expected = QByteArray::fromHex(vector.plain);
                if (decoded != expected) {
                    ++failures;
                    std::fprintf(stderr,
                                 "  data-transfer FAIL: %s (got %d bytes, "
                                 "expected %d)\n",
                                 vector.what, int(decoded.size()),
                                 int(expected.size()));
                }
            }
        }

        // A truncated stream and a zip bomb must be rejected, not crash.
        const QByteArray dynamic = QByteArray::fromHex(vectors[2].compressed);
        QByteArray decoded;
        QString error;
        expect(!zip_reader::inflateRaw(dynamic.left(dynamic.size() / 2),
                                       &decoded, 1 << 20, &error),
               "truncated deflate stream is rejected");
        expect(!zip_reader::inflateRaw(dynamic, &decoded, 100, &error),
               "deflate output cap is enforced");
    }

    // 2c. Hostile archives: garbage, traversal paths and a corrupted CRC are
    // refused before anything is applied.
    {
        QVector<zip_reader::Entry> entries;
        QString error;
        expect(!zip_reader::listEntries(QByteArrayLiteral("not a zip"), &entries,
                                        &error),
               "garbage is not a zip");
        const QByteArray traversal = buildTestZip(
            {storedFile(QStringLiteral("../evil.csv"),
                        QByteArrayLiteral("Channel Id\n"))});
        expect(!zip_reader::listEntries(traversal, &entries, &error),
               "zip path traversal is rejected");

        const QByteArray plain = QByteArrayLiteral("ABCDEFGH");
        QByteArray corrupted = buildTestZip(
            {storedFile(QStringLiteral("Takeout/a.csv"), plain)});
        const int at = corrupted.indexOf(plain);
        expect(at > 0, "test payload is findable");
        if (at > 0) {
            corrupted[at] = 'X';
            expect(zip_reader::listEntries(corrupted, &entries, &error),
                   "corrupted zip still lists");
            QByteArray data;
            expect(!entries.isEmpty()
                       && !zip_reader::readEntry(corrupted, entries.first(),
                                                 &data, &error),
                   "zip CRC mismatch is rejected");
        }
    }

    // 3. A Google Takeout .zip, built on the fly (subscriptions.csv +
    //    playlists/<name>.csv + playlists/Watch later.csv).
    {
        const QByteArray subsCsv =
            "Channel Id,Channel Url,Channel Title\n"
            "UCsXVk37bltHxD1rDPwtNM8Q,https://www.youtube.com/channel/UCsXVk37bltHxD1rDPwtNM8Q,Kurzgesagt\n";
        const QByteArray plCsv =
            "Video ID,Time Added\n"
            "dQw4w9WgXcQ,2020-01-01 00:00:00 UTC\n"
            "abcdefghijk,2020-01-01 00:00:00 UTC\n";
        const QByteArray wlCsv =
            "Video ID,Time Added\n"
            "watchlater1,2020-01-01 00:00:00 UTC\n";
        const QByteArray metaCsv =
            "Playlist ID,Channel ID,Time Created,Time Updated,Title,Description,Visibility\n"
            "PLtnP62,UCUnD-6,1984-01-01 13:37:00 UTC,1984-01-01 13:37:00 UTC,3kl,,Unlisted\n";
        // The same CSV, DEFLATEd with zlib (-15 window, level 9) and embedded
        // here: the reader must decode it without linking zlib.
        const QByteArray deflatedCsv = QByteArray::fromHex(
            "73ce48cccb4bcd51f04cd1718632438b72e0ec90cc929c545eae506743af9040"
            "a744d3c08a28e7828822b7e06cdf8adc80729d8c929282622b7dfdf2f272bdca"
            "fcd292d2a454bde4fc5cfd64887e7d9c1a5d52d372124b525378b900");
        const QByteArray deflatedPlain = QByteArrayLiteral(
            "Channel Id,Channel Url,Channel Title\r\n"
            "UC1JTQBa5QxZCpXrFSkMxmPw,https://www.youtube.com/channel/UC1JTQBa5QxZCpXrFSkMxmPw,Deflated\r\n");

        QList<TestZipFile> files;
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube and YouTube Music/subscriptions/subscriptions.csv"),
            subsCsv));
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube and YouTube Music/playlists/playlists.csv"),
            metaCsv));
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube and YouTube Music/playlists/Mi lista.csv"),
            plCsv));
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube and YouTube Music/playlists/Watch later.csv"),
            wlCsv));
        const QByteArray zip = buildTestZip(files);
        expect(!zip.isEmpty(), "test zip builds");

        const ImportResult r = importTakeoutZip(zip);
        expect(r.error.isEmpty(), "takeout zip parses");
        expect(r.subscriptions.size() == 1, "takeout zip reads the subscription");
        expect(r.nevertube.playlists.size() == 1, "takeout zip reads the playlist");
        expect(r.nevertube.playlists.at(0).title == QStringLiteral("Mi lista"),
               "takeout zip playlist title = file name");
        expect(r.nevertube.playlists.at(0).videoIds.size() == 2,
               "takeout zip playlist ids");
        expect(r.nevertube.watchLater.size() == 1, "takeout zip reads watch later");
        expect(r.nevertube.favorites.isEmpty(), "takeout zip has no favorites here");

        const QByteArray deflatedZip = buildTestZip(
            {deflatedFile(QStringLiteral("Takeout/suscripciones.csv"),
                          deflatedPlain, deflatedCsv)});
        const ImportResult deflated = importTakeoutZip(deflatedZip);
        expect(deflated.subscriptions.size() == 1
                   && deflated.subscriptions.first().name
                          == QLatin1String("Deflated"),
               "takeout zip imports DEFLATE entries");
    }

    // 3b. Spanish Google Takeout .zip (suscripciones/suscripciones.csv +
    //     listas de reproducción/*-vídeos.csv + Watch later-vídeos.csv).
    {
        const QByteArray subsCsv =
            "ID del canal,URL del canal,Título del canal\n"
            "UC-3i0A0VCrSFZvEjuM7SYDg,http://www.youtube.com/channel/UC-3i0A0VCrSFZvEjuM7SYDg,Canal Español\n";
        const QByteArray mixCsv =
            "ID de vídeo,Marca de tiempo de creación de la lista de reproducción de vídeos\n"
            "47dtFZ8CFo8,2022-12-28T00:00:46+00:00\n"
            "CfihYWRWRTQ,2022-12-28T00:00:46+00:00\n";
        const QByteArray wlCsv =
            "ID de vídeo,Marca de tiempo de creación de la lista de reproducción de vídeos\n"
            "orDZOE8ARLs,2020-08-10T21:25:35+00:00\n";
        const QByteArray metaCsv =
            "ID de lista de reproducción,Añadir vídeos nuevos al principio\n"
            "PLKxL5pZo,Falso\n";

        QList<TestZipFile> files;
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube y YouTube Music/suscripciones/suscripciones.csv"),
            subsCsv));
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube y YouTube Music/listas de reproducción/Listas de reproducción.csv"),
            metaCsv));
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube y YouTube Music/listas de reproducción/Mix Música en inglés-vídeos.csv"),
            mixCsv));
        files.append(storedFile(
            QStringLiteral("Takeout/YouTube y YouTube Music/listas de reproducción/Watch later-vídeos.csv"),
            wlCsv));

        const QByteArray zip = buildTestZip(files);
        expect(!zip.isEmpty(), "spanish test zip builds");

        const ImportResult r = importTakeoutZip(zip);
        expect(r.error.isEmpty(), "spanish takeout zip parses");
        expect(r.subscriptions.size() == 1, "spanish takeout zip reads subscriptions");
        expect(r.subscriptions.at(0).name == QStringLiteral("Canal Español"),
               "spanish takeout zip channel name");
        expect(r.nevertube.playlists.size() == 1, "spanish takeout zip reads playlist");
        expect(r.nevertube.playlists.at(0).title == QStringLiteral("Mix Música en inglés"),
               "spanish takeout zip strips -vídeos suffix");
        expect(r.nevertube.playlists.at(0).videoIds.size() == 2,
               "spanish takeout zip playlist videos");
        expect(r.nevertube.watchLater.size() == 1, "spanish takeout zip reads watch later");
    }

    // 3c. Loose playlist CSV (unzipped file, e.g. "Mix Música en inglés-vídeos.csv")
    {
        const QByteArray mixCsv =
            "ID de vídeo,Marca de tiempo de creación de la lista de reproducción de vídeos\n"
            "47dtFZ8CFo8,2022-12-28T00:00:46+00:00\n"
            "CfihYWRWRTQ,2022-12-28T00:00:46+00:00\n";
        const ImportResult r = importFile(mixCsv, QStringLiteral("Mix Música en inglés-vídeos.csv"));
        expect(r.error.isEmpty(), "loose playlist csv parses");
        expect(r.hasNevertube, "loose playlist csv marked as nevertube data");
        expect(r.nevertube.playlists.size() == 1, "loose playlist csv reads playlist");
        expect(r.nevertube.playlists.at(0).title == QStringLiteral("Mix Música en inglés"),
               "loose playlist csv strips suffix");
        expect(r.nevertube.playlists.at(0).videoIds.size() == 2,
               "loose playlist csv has 2 videos");
    }

    // 4. A file that is neither a zip nor a valid JSON/CSV must not crash.
    {
        const ImportResult r = importFile(QByteArrayLiteral("hello world\n"),
                                          QStringLiteral("file.txt"));
        (void)r;
    }

    // 5. Database round-trip (offline): fills real repositories, exports them,
    //    imports the payload into a fresh database, and asserts that the repos
    //    carry the exact data.
    {
        QTemporaryDir tmp1;
        QTemporaryDir tmp2;
        expect(tmp1.isValid() && tmp2.isValid(), "temp dirs valid");

        const QString dbPath1 = tmp1.path() + QStringLiteral("/db1.sqlite");
        const QString dbPath2 = tmp2.path() + QStringLiteral("/db2.sqlite");

        // DB 1: seed data
        AppDatabase db1(dbPath1);
        expect(db1.open(), "db1 opens");
        SubscriptionsRepo subs1(db1);
        PlaylistsRepo pls1(db1);
        WatchLaterRepo wl1(db1);
        HistoryRepo hist1(db1);
        FavoritesRepo fav1(db1);
        StarredRepo star1(db1);

        subs1.add(QStringLiteral("UCsXVk37bltHxD1rDPwtNM8Q"),
                  QStringLiteral("Kurzgesagt"));
        subs1.add(QStringLiteral("UCEOXxzW2vU0P-0THehuIIeg"),
                  QStringLiteral("CaptainDisillusion"));

        const QString plId = pls1.create(QStringLiteral("Favoritas"));
        expect(!plId.isEmpty(), "playlist created");
        pls1.addVideo(plId, QStringLiteral("videoA"));
        pls1.addVideo(plId, QStringLiteral("videoB"));

        wl1.toggle(QStringLiteral("later1"));
        fav1.toggle(QStringLiteral("fav1"));
        star1.toggle(QStringLiteral("star1"));
        hist1.add(QStringLiteral("hist1"), 45000);

        // Export from DB 1
        QVector<Subscription> exportSubs;
        for (const SubscriptionInfo &s : subs1.all()) {
            Subscription sub;
            sub.serviceId = 0;
            sub.url = QStringLiteral("https://www.youtube.com/channel/") + s.id;
            sub.name = s.title;
            exportSubs.append(sub);
        }
        NevertubeData ntData;
        for (const PlaylistItem &p : pls1.all()) {
            Playlist pl;
            pl.title = p.title;
            pl.videoIds = pls1.videoIds(p.id);
            ntData.playlists.append(pl);
        }
        ntData.watchLater = wl1.ids();
        for (const QString &vid : hist1.recentIds(10)) {
            HistoryEntry h;
            h.videoId = vid;
            h.positionMs = hist1.positionOf(vid);
            ntData.historyBreaks.append(h);
        }
        ntData.favorites = fav1.ids();
        ntData.starred = star1.ids();

        const QByteArray exportedJson =
            exportJson(exportSubs, ntData, QStringLiteral("0.2.0"), 1);
        expect(!exportedJson.isEmpty(), "db export produces bytes");

        // DB 2: fresh, import the payload
        AppDatabase db2(dbPath2);
        expect(db2.open(), "db2 opens");
        SubscriptionsRepo subs2(db2);
        PlaylistsRepo pls2(db2);
        WatchLaterRepo wl2(db2);
        HistoryRepo hist2(db2);
        FavoritesRepo fav2(db2);
        StarredRepo star2(db2);

        const ImportResult res = importNewpipeJson(exportedJson);
        expect(res.error.isEmpty(), "db import has no error");
        expect(res.subscriptions.size() == 2, "db import reads 2 subs");

        for (const Subscription &s : res.subscriptions) {
            const int slash = s.url.lastIndexOf(QLatin1Char('/'));
            const QString channelId = slash >= 0 ? s.url.mid(slash + 1) : s.url;
            subs2.add(channelId, s.name);
        }
        if (res.hasNevertube) {
            for (const Playlist &pl : res.nevertube.playlists) {
                const QString id = pls2.create(pl.title);
                for (const QString &vid : pl.videoIds)
                    pls2.addVideo(id, vid);
            }
            for (const QString &vid : res.nevertube.watchLater)
                wl2.toggle(vid);
            for (const QString &vid : res.nevertube.favorites)
                fav2.toggle(vid);
            for (const QString &vid : res.nevertube.starred)
                star2.toggle(vid);
            for (const HistoryEntry &h : res.nevertube.historyBreaks)
                hist2.add(h.videoId, h.positionMs);
        }

        // Verify DB 2 state
        expect(subs2.all().size() == 2, "db2 has 2 subscriptions");
        expect(subs2.isSubscribed(QStringLiteral("UCsXVk37bltHxD1rDPwtNM8Q")),
               "db2 has Kurzgesagt");
        expect(pls2.all().size() == 1, "db2 has 1 playlist");
        expect(pls2.all().at(0).title == QStringLiteral("Favoritas"),
               "db2 playlist title is Favoritas");
        const QStringList plVideos = pls2.videoIds(pls2.all().at(0).id);
        expect(plVideos.size() == 2, "db2 playlist has 2 videos");
        expect(plVideos.at(0) == QStringLiteral("videoA")
                   && plVideos.at(1) == QStringLiteral("videoB"),
               "db2 playlist keeps video order");
        expect(wl2.isWatchLater(QStringLiteral("later1")), "db2 has watch later");
        expect(fav2.isFavorite(QStringLiteral("fav1")), "db2 has favorite");
        expect(star2.isStarred(QStringLiteral("star1")), "db2 has starred");
        expect(hist2.positionOf(QStringLiteral("hist1")) == 45000,
               "db2 has history with position");
    }

    // 6. Channel verification response parser: recognizes alive vs terminated channels
    {
        const QByteArray aliveJson = QByteArrayLiteral(
            "{\"header\":{\"c4TabbedHeaderRenderer\":{\"title\":\"Canal Vivo\","
            "\"avatar\":{\"thumbnails\":[{\"url\":\"https://example.com/avatar.jpg\"}]}}}}");
        const ChannelCheckResult r1 = parseChannelCheckResponse(aliveJson, QStringLiteral("Fallback"));
        expect(r1.isAlive, "alive channel recognized");
        expect(r1.title == QStringLiteral("Canal Vivo"), "alive channel gets real title");
        expect(r1.avatarUrl == QStringLiteral("https://example.com/avatar.jpg"), "alive channel gets avatar");

        const QByteArray deadJson = QByteArrayLiteral(
            "{\"alerts\":[{\"alertRenderer\":{\"text\":{\"simpleText\":\"Este canal se ha retirado.\"}}}]}");
        const ChannelCheckResult r2 = parseChannelCheckResponse(deadJson, QStringLiteral("Fallback"));
        expect(!r2.isAlive, "terminated channel recognized as not alive");

        const ChannelCheckResult r3 = parseChannelCheckResponse(QByteArrayLiteral("{bad json"), QStringLiteral("Fallback"));
        expect(!r3.isAlive, "bad json treated as not alive");
    }

    if (failures == 0)
        std::fprintf(stderr, "SELFTEST data-transfer: OK\n");
    else
        std::fprintf(stderr, "SELFTEST data-transfer: %d failure(s)\n", failures);
    return failures == 0;
}

}  // namespace data_transfer
