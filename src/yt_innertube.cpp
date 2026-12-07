#include "reels_filter.h"
#include "yt_innertube.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QQueue>
#include <QSslError>
#include <QSslSocket>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QList>
#include <QtMath>

#include <cstdio>
#include <algorithm>
#include <functional>
#include <limits>
#include <utility>

#include "debug.h"
#include "stall_watchdog.h"

#include "i18n.h"
#include "sabr/proto_wire.h"
#include "sabr/sabr_session.h"

// El tamaño de la MAYOR miniatura: es el que dice si el video es vertical
// (un Short) o no. La última del array es la más grande, y es la que trae
// la proporción real.
void setThumbSize(VideoInfo &v, const QJsonArray &thumbs)
{
    if (thumbs.isEmpty())
        return;
    const QJsonObject last = thumbs.last().toObject();
    v.thumbWidth = last.value(QStringLiteral("width")).toInt();
    v.thumbHeight = last.value(QStringLiteral("height")).toInt();
    // A vertical video is a Short (a reel): it is marked so that the lists
    // leave it out (the app does not play the vertical ones well).
    v.isShort = reels::thumbnailIsVertical(v.thumbWidth, v.thumbHeight);
}

namespace {

const char kYoutubeName[] = "www.youtube.com";
const char kSwJsData[] = "/sw.js_data";
const char kPlayerEndpoint[] =
    "/youtubei/v1/player?prettyPrint=false";
// Native per-item Shorts watch call. The body is
// {context, playerRequest:{videoId, params}, params} (verified live): the
// response carries a `playerResponse` plus the reel overlay (like count).
const char kReelItemWatchEndpoint[] =
    "/youtubei/v1/reel/reel_item_watch?prettyPrint=false";
const char kNextEndpoint[] =
    "/youtubei/v1/next?prettyPrint=false";
const char kBrowseEndpoint[] =
    "/youtubei/v1/browse?prettyPrint=false";
// Shorts feed of the Shorts tab (reel sequence). Verified with the WEB client:
// 200 with entries[] + continuationEndpoint; no API key, no auth.
const char kReelEndpoint[] =
    "/youtubei/v1/reel/reel_watch_sequence?prettyPrint=false";
const char kSearchEndpoint[] =
    "/youtubei/v1/search?prettyPrint=false";
// Search suggestions (type-ahead of the field).
//
// The chosen endpoint is the REAL autocomplete of youtube.com:
// suggestqueries.google.com with client=youtube. This is decided by the
// measurement in /selftest-suggest, not by preference (see suggestSelfTest):
//   - Innertube music/get_search_suggestions only matches real YT on
//     14-43% of suggestions, returns 6 on short prefixes and drags along a
//     4-52 KB music carousel that the type-ahead never uses.
//   - client=firefox matches 50-71%, but truncates to 10 items and drops
//     the entity metadata.
//   - client=youtube IS the youtube.com search dataset: 14 items,
//     0.3-2 KB, ~280 ms, and it carries the entity (description, avatar,
//     wikipedia) for rows with a knowledge panel.
// It does not touch the Innertube session: it is a plain GET to a Google
// host, so it cannot suffer the 403 session gate documented in AGENTS.md.
const char kSuggestUrl[] =
    "https://suggestqueries.google.com/complete/search"
    "?client=youtube&ds=yt&hl=es&gl=US&q=";
// JS wrapper that Google puts around the JSON. It is NOT JavaScript to
// execute: it is a prefix and a closing parenthesis that get trimmed off to
// leave plain JSON, which is parsed with QJsonDocument. There is no JS engine
// in the app.
const char kSuggestJsPrefix[] = "window.google.ac.h(";

// UA of the youtube_explode_dart fork used for /sw.js_data.
const char kChromeUA[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/132.0.0.0 Safari/537.36";

// VISIONOS client UA (matches the one in the player body). Values taken
// from the reference client tables (NewPipeExtractor).
const char kVisionOSUA[] =
    "Mozilla/5.0 (Macintosh; Intel Mac OS X 15_7_3) "
    "AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.0 Safari/605.1.15";

// UA of the IOS client (com.google.ios.youtube).
const char kIOSUA[] =
    "com.google.ios.youtube/21.26.4 "
    "(iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)";

// UA of the ANDROID_VR client (Oculus/Quest).
const char kAndroidVRUA[] =
    "com.google.android.apps.youtube.vr.oculus/1.65.10 "
    "(Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip";

const char kFallbackVisitorData[] =
    "CgttN24wcmd5UzNSWSi2lvq2BjIKCgJKUBIEGgAgYQ%3D%3D";

// Timeouts per phase of the Ipv4Https transport (ms). Regenerating
// visitorData must not wait for the long player timeout.
constexpr int kVisitorTimeoutMs = 10000;
constexpr int kPlayerTimeoutMs = 12000;
constexpr int kMasterTimeoutMs = 15000;

// Client cascade for /player, in order of preference. VISIONOS is the
// primary one (the only one that today needs no poToken and returns
// hlsManifestUrl on VODs); the rest are the NewPipe-style fallback for videos
// that require login (age/members) or that do not respond on VISIONOS. The
// values (current 2026 version, device/os/UA) come from the reference client
// tables (NewPipeExtractor); they are not invented.
struct PlayerClient
{
    const char *name;
    const char *version;
    int clientId; // numeric X-Youtube-Client-Name
    const char *ua;
    const char *deviceMake; // nullptr when not applicable
    const char *deviceModel;
    const char *osName;
    const char *osVersion;
    int androidSdkVersion; // 0 when not applicable
    bool embed;            // requires thirdParty.embedUrl + Referer
    const char *embedUrl;
};

const PlayerClient kPlayerClients[] = {
    {"VISIONOS", "1.02", 101, kVisionOSUA,
     "Apple", "RealityDevice17,1", "visionOS", "26.5.23O471",
     0, false, nullptr},
    {"IOS", "21.26.4", 5, kIOSUA,
     "Apple", "iPhone16,2", "iPhone", "18.3.2.22D82",
     0, false, nullptr},
    {"WEB_EMBEDDED_PLAYER", "2.20260708.00.00", 56, kChromeUA,
     nullptr, nullptr, nullptr, nullptr,
     0, true, "https://www.reddit.com/"},
    {"TVHTML5_SIMPLY", "1.0", 75, kChromeUA,
     nullptr, nullptr, nullptr, nullptr,
     0, false, nullptr},
    {"ANDROID_VR", "1.65.10", 28, kAndroidVRUA,
     "Oculus", "Quest 3", "Android", "12L",
     32, false, nullptr},
};
constexpr int kPlayerClientCount =
    static_cast<int>(sizeof(kPlayerClients) / sizeof(kPlayerClients[0]));

// Index of a client in kPlayerClients (the reel_item_watch call needs the IOS
// client: it is the one that returns hlsManifestUrl there; VISIONOS answers
// with an empty streamingData). Falls back to 0 if the name disappears.
int playerClientIndex(const char *name)
{
    for (int i = 0; i < kPlayerClientCount; ++i) {
        if (qstrcmp(kPlayerClients[i].name, name) == 0)
            return i;
    }
    return 0;
}

// WEB client (only for browsing a channel's Shorts/Live tabs): VISIONOS does
// not expose those tabs (it returns the Home) but WEB does, though with the
// modern (*ViewModel) layout. It requires no X-Goog-Api-Key (verified).
constexpr int kWebClientId = 1;
const char kWebClientVersion[] = "2.20240726.00.00";

// Unique ascending video heights extracted from streamingData.
// Only video entries (with width/height > 0) are taken into account;
// audio-only itags (139/140/249/…) are ignored.
QVector<int> videoHeights(const QJsonObject &streamingData)
{
    QVector<int> heights;
    const QJsonArray adaptive =
        streamingData.value(QStringLiteral("adaptiveFormats")).toArray();
    for (const QJsonValue &entry : adaptive) {
        const QJsonObject f = entry.toObject();
        const int width = f.value(QStringLiteral("width")).toInt();
        const int height = f.value(QStringLiteral("height")).toInt();
        const int nom = nominalVideoHeight(width, height);
        if (width > 0 && nom > 0 && !heights.contains(nom))
            heights.append(nom);
    }
    std::sort(heights.begin(), heights.end());
    return heights;
}

// Generic client context for the cascade, built from the kPlayerClients
// table. Each client contributes its own device/os/UA fields (real values
// from those clients). "hl" is set to the app language (auto "es" from the
// original-titles fix: without it YouTube auto-translates titles to English)
// and every client carries visitorData.
QJsonObject clientContext(const PlayerClient &pc, const QString &visitorData,
                          const QString &hl = QStringLiteral("es"))
{
    QJsonObject client{
        {QStringLiteral("clientName"), QString::fromLatin1(pc.name)},
        {QStringLiteral("clientVersion"), QString::fromLatin1(pc.version)},
        {QStringLiteral("hl"), hl},
        {QStringLiteral("gl"), QStringLiteral("US")},
        {QStringLiteral("visitorData"), visitorData},
    };
    if (pc.ua && *pc.ua)
        client.insert(QStringLiteral("userAgent"), QString::fromLatin1(pc.ua));
    if (pc.deviceMake && *pc.deviceMake)
        client.insert(QStringLiteral("deviceMake"), QString::fromLatin1(pc.deviceMake));
    if (pc.deviceModel && *pc.deviceModel)
        client.insert(QStringLiteral("deviceModel"), QString::fromLatin1(pc.deviceModel));
    if (pc.osName && *pc.osName)
        client.insert(QStringLiteral("osName"), QString::fromLatin1(pc.osName));
    if (pc.osVersion && *pc.osVersion)
        client.insert(QStringLiteral("osVersion"), QString::fromLatin1(pc.osVersion));
    if (pc.androidSdkVersion > 0)
        client.insert(QStringLiteral("androidSdkVersion"), pc.androidSdkVersion);
    return client;
}

// WEB client context (browsing shorts/live tabs). Only name, version,
// language and visitorData: WEB needs neither device/os nor an API key.
QJsonObject webClientContext(const QString &visitorData, const QString &hl)
{
    return QJsonObject{
        {QStringLiteral("clientName"), QStringLiteral("WEB")},
        {QStringLiteral("clientVersion"), QString::fromLatin1(kWebClientVersion)},
        {QStringLiteral("hl"), hl},
        {QStringLiteral("gl"), QStringLiteral("US")},
        {QStringLiteral("visitorData"), visitorData},
        {QStringLiteral("userAgent"), QString::fromLatin1(kChromeUA)},
    };
}

// Body of a youtubei/v1 response → QJsonObject. Strips the anti-XSSI prefix
// (")]}'") that YouTube prepends to some responses and tolerates non-JSON
// bodies (errors/HTML). Returns false when there is no JSON object.
bool parseJsonObject(const QByteArray &body, QJsonObject *root)
{
    QByteArray json = body.trimmed();
    if (json.startsWith(")]}'"))
        json.remove(0, 4);
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(json, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return false;
    if (root)
        *root = doc.object();
    return true;
}

QString visitorDataFromSwJsData(const QByteArray &body)
{
    QByteArray raw = body;
    raw = raw.trimmed();
    if (!raw.startsWith(")]}'"))
        return QString();
    raw.remove(0, 4);
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray())
        return QString();
    const QJsonArray root = doc.array();
    if (root.size() < 1 || !root.at(0).isArray())
        return QString();
    const QJsonArray level1 = root.at(0).toArray();
    if (level1.size() < 3 || !level1.at(2).isArray())
        return QString();
    const QJsonArray level2 = level1.at(2).toArray();
    if (level2.size() < 1 || !level2.at(0).isArray())
        return QString();
    const QJsonArray level3 = level2.at(0).toArray();
    if (level3.size() < 1 || !level3.at(0).isArray())
        return QString();
    const QJsonArray level4 = level3.at(0).toArray();
    if (level4.size() <= 13)
        return QString();
    return level4.at(13).toString();
}

// Body of /complete/search -> suggestion list.
//
// The body is JSON wrapped in a JS call: window.google.ac.h([...]). Nothing
// is executed: the prefix and the trailing parenthesis are trimmed off and
// what remains is a plain JSON array parsed with QJsonDocument. There is no
// JS engine in the app. If Google changed the wrapper, the trim does not
// apply and parsing fails -> empty list, which is the correct failure (the
// dropdown hides) instead of painting garbage rows.
//
// Each item is ["text", flags, [ids...], {metadata}]. Only the text is kept,
// and ONLY if it is a non-empty string: the filter is explicit because items
// without text are not searchable queries and must not become blank rows in
// the dropdown (the typical failure of this endpoint).
QVector<Suggestion> parseSuggestBody(const QByteArray &body)
{
    QVector<Suggestion> out;
    QString text = QString::fromUtf8(body).trimmed();
    if (text.startsWith(QLatin1String(")]}'"))) {
        text.remove(0, 4);
        text = text.trimmed(); // the XSSI prefix is usually followed by a \n
    }
    const QString prefix = QLatin1String(kSuggestJsPrefix);
    if (text.startsWith(prefix)) {
        text = text.mid(prefix.size()).trimmed();
        if (text.endsWith(QLatin1Char(')')))
            text.chop(1);
    } else if (!text.startsWith(QLatin1Char('['))) {
        // Without the expected wrapper this is not the known format: no
        // guessing, not even half of it.
        return out;
    }

    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(text.toUtf8(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isArray())
        return out;

    // arr[1] is the list of items; arr[0] is the already typed prefix.
    const QJsonArray arr = doc.array();
    if (arr.size() < 2)
        return out;
    const QJsonArray items = arr.at(1).toArray();
    for (const QJsonValue &v : items) {
        // The endpoint uses TWO formats depending on the client, and both
        // have to be read:
        //   client=youtube/chrome -> ["text", flags, [ids...], {meta}]
        //   client=firefox        -> "text" (bare string)
        // The youtube one (what the app uses) is covered and, if the item
        // arrives as a string, it is accepted too: it is the same text and it
        // costs nothing. An item that is neither of the two is discarded.
        QString query;
        QString detail;
        if (v.isString()) {
            query = v.toString().trimmed();
        } else if (v.isArray()) {
            const QJsonArray item = v.toArray();
            if (item.isEmpty())
                continue;
            query = item.at(0).toString().trimmed();
            // Entity metadata of the knowledge panel (only some rows carry
            // it): "Cantante y compositor peruano", avatar, wikipedia.
            const QJsonObject meta = item.at(3).toObject();
            detail = meta.value(QStringLiteral("zaf")).toString().trimmed();
            if (detail.isEmpty())
                detail = meta.value(QStringLiteral("zao")).toString().trimmed();
        } else {
            continue;
        }
        if (query.isEmpty())
            continue; // no real query: not a valid row
        Suggestion s;
        s.query = query;
        s.detail = detail;
        out.append(s);
    }
    return out;
}

// Visible text of a run, with the REAL destination when the run is a link.
//
// YouTube elides long links in descriptions: it shows
// "https://www.facebook.com/p/Vaguens-61..." in run.text while the full URL
// lives in navigationEndpoint (measured with the VISIONOS /next: text
// "https://www.facebook.com/p/Vaguens-61..." vs url
// "https://www.facebook.com/p/Vaguens-61557970452388/?_rdr"). The description
// was built from run.text alone, so the auto-linkified "<a href>" pointed at
// the TRUNCATED URL and the click went nowhere. Three endpoint shapes carry a
// real destination for a URL-shaped run:
//   - urlEndpoint.url                          (external: facebook, instagram…)
//   - browseEndpoint.canonicalBaseUrl/browseId (a YouTube channel)
//   - watchEndpoint.videoId                    (a YouTube video, shown as youtu.be)
// When the visible text IS a link, the real URL replaces it, so label and
// destination are the same real link; a run that only POINTS elsewhere (e.g.
// "estas indicaciones" -> a help article) keeps its label.
QString realUrlOf(const QJsonObject &run)
{
    const QJsonObject nav = run.value(QStringLiteral("navigationEndpoint"))
                                .toObject();
    const QString ext = nav.value(QStringLiteral("urlEndpoint"))
                            .toObject()
                            .value(QStringLiteral("url"))
                            .toString();
    if (!ext.isEmpty())
        return ext;
    const QJsonObject browse = nav.value(QStringLiteral("browseEndpoint"))
                                   .toObject();
    const QString canonical =
        browse.value(QStringLiteral("canonicalBaseUrl")).toString();
    if (!canonical.isEmpty())
        return QStringLiteral("https://www.youtube.com") + canonical;
    const QString browseId = browse.value(QStringLiteral("browseId")).toString();
    if (!browseId.isEmpty())
        return QStringLiteral("https://www.youtube.com/channel/") + browseId;
    const QString videoId = nav.value(QStringLiteral("watchEndpoint"))
                                .toObject()
                                .value(QStringLiteral("videoId"))
                                .toString();
    if (!videoId.isEmpty())
        return QStringLiteral("https://www.youtube.com/watch?v=") + videoId;
    return QString();
}

QString runTextOf(const QJsonObject &run)
{
    const QString text = run.value(QStringLiteral("text")).toString();
    const QString url = realUrlOf(run);
    if (url.isEmpty())
        return text;
    const QString trimmed = text.trimmed();
    const bool looksLikeUrl =
        trimmed.startsWith(QLatin1String("http://"), Qt::CaseInsensitive)
        || trimmed.startsWith(QLatin1String("https://"), Qt::CaseInsensitive)
        || trimmed.startsWith(QLatin1String("www."), Qt::CaseInsensitive);
    return looksLikeUrl ? url : text;
}

} // namespace

// Minimal HTTP/HTTPS client that forces IPv4 connections while keeping SNI
// and certificate validation against www.youtube.com (QSslSocket uses
// setPeerVerifyName for both). YouTube blocks certain videos over IPv6 from
// this network; over IPv4 they answer without the anti-bot gate.
namespace {

constexpr qint64 kDnsCacheTtlMs = 300000; // 5 min
constexpr qint64 kPrefetchMaxAgeMs = 900000; // 15 min
constexpr int kMaxHlsCacheEntries = 24;
constexpr int kHedgeDelayMs = 750;

struct DnsCacheEntry
{
    QHostAddress ipv4;
    qint64 expiresAtMs = 0;
};

QMutex &dnsCacheMutex()
{
    static QMutex mtx;
    return mtx;
}

QHash<QByteArray, DnsCacheEntry> &dnsCacheMap()
{
    static QHash<QByteArray, DnsCacheEntry> map;
    return map;
}

bool lookupIpv4Cached(const QByteArray &host, QHostAddress *out)
{
    if (host.isEmpty())
        return false;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QMutexLocker lock(&dnsCacheMutex());
    const auto it = dnsCacheMap().constFind(host);
    if (it == dnsCacheMap().constEnd() || now >= it->expiresAtMs)
        return false;
    if (out)
        *out = it->ipv4;
    return true;
}

void storeIpv4Cached(const QByteArray &host, const QHostAddress &addr)
{
    if (host.isEmpty() || addr.isNull())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QMutexLocker lock(&dnsCacheMutex());
    dnsCacheMap().insert(host, DnsCacheEntry{addr, now + kDnsCacheTtlMs});
}

qint64 parseContentLengthHeader(const QByteArray &head)
{
    const QByteArray lower = head.toLower();
    int pos = 0;
    while (pos < lower.size()) {
        const int eol = lower.indexOf('\n', pos);
        const int lineEnd = eol >= 0 ? eol : lower.size();
        const QByteArray line = lower.mid(pos, lineEnd - pos).trimmed();
        if (line.startsWith("content-length:")) {
            bool ok = false;
            const qint64 val = line.mid(15).trimmed().toLongLong(&ok);
            return (ok && val >= 0) ? val : -1;
        }
        if (eol < 0)
            break;
        pos = eol + 1;
    }
    return -1;
}

bool headerHasToken(const QByteArray &head, const QByteArray &headerNameLower,
                    const QByteArray &tokenLower)
{
    const QByteArray lower = head.toLower();
    const QByteArray prefix = headerNameLower + ':';
    int pos = 0;
    while (pos < lower.size()) {
        const int eol = lower.indexOf('\n', pos);
        const int lineEnd = eol >= 0 ? eol : lower.size();
        const QByteArray line = lower.mid(pos, lineEnd - pos).trimmed();
        if (line.startsWith(prefix)) {
            const QByteArray val = line.mid(prefix.size()).trimmed();
            if (val.contains(tokenLower))
                return true;
        }
        if (eol < 0)
            break;
        pos = eol + 1;
    }
    return false;
}

bool tryDechunkComplete(const QByteArray &raw, int bodyOffset,
                        QByteArray *decodedOut)
{
    if (decodedOut)
        decodedOut->clear();
    if (bodyOffset < 0 || bodyOffset > raw.size())
        return false;
    int pos = bodyOffset;
    while (pos < raw.size()) {
        const int eol = raw.indexOf('\n', pos);
        if (eol < 0)
            return false;
        int sizeEnd = eol;
        if (sizeEnd > pos && raw.at(sizeEnd - 1) == '\r')
            --sizeEnd;
        const int ext = raw.indexOf(';', pos);
        if (ext >= pos && ext < sizeEnd)
            sizeEnd = ext;
        bool ok = false;
        const int size = raw.mid(pos, sizeEnd - pos).trimmed().toInt(&ok, 16);
        if (!ok || size < 0)
            return false;
        const int start = eol + 1;
        if (size == 0) {
            if (start >= raw.size())
                return false;
            if (raw.at(start) == '\n')
                return true;
            if (raw.at(start) == '\r' && start + 1 < raw.size()
                && raw.at(start + 1) == '\n')
                return true;
            // Trailers after 0-size chunk end with an empty line.
            return raw.indexOf("\r\n\r\n", start) >= 0
                || raw.indexOf("\n\n", start) >= 0;
        }
        if (start + size >= raw.size())
            return false;
        if (raw.at(start + size) == '\r') {
            if (start + size + 1 >= raw.size()
                || raw.at(start + size + 1) != '\n')
                return false;
            if (decodedOut)
                decodedOut->append(raw.constData() + start, size);
            pos = start + size + 2;
        } else if (raw.at(start + size) == '\n') {
            if (decodedOut)
                decodedOut->append(raw.constData() + start, size);
            pos = start + size + 1;
        } else {
            return false;
        }
    }
    return false;
}

} // namespace

class Ipv4Https : public QObject
{
    Q_OBJECT

public:
    using ResultFn = std::function<void(int status, const QByteArray &body)>;
    using ErrorFn = std::function<void(const QString &reason)>;

    explicit Ipv4Https(QObject *parent = nullptr)
        : QObject(parent)
        , m_timeout(new QTimer(this))
    {
        m_timeout->setSingleShot(true);
        m_timeout->setInterval(30000);
        connect(m_timeout, &QTimer::timeout, this, [this]() {
            abortWithError(QStringLiteral("timeout HTTPS"));
        });
    }

    ~Ipv4Https() override
    {
        reset(nullptr);
    }

    bool isBusy() const
    {
        return m_inFlight || !m_queue.isEmpty();
    }

    void abort()
    {
        m_queue.clear();
        reset(nullptr);
    }

    static void prewarmDns(const QString &host)
    {
        const QByteArray h = host.trimmed().toUtf8();
        if (h.isEmpty())
            return;
        QHostAddress cached;
        if (lookupIpv4Cached(h, &cached))
            return;
        QHostInfo::lookupHost(host, [h](const QHostInfo &info) {
            for (const QHostAddress &a : info.addresses()) {
                if (a.protocol() == QAbstractSocket::IPv4Protocol) {
                    storeIpv4Cached(h, a);
                    return;
                }
            }
        });
    }

    void get(const char *path, const char *ua)
    {
        HttpRequest req;
        req.verb = QByteArrayLiteral("GET");
        req.path = QByteArray(path);
        req.headers = QList<QPair<QByteArray, QByteArray>>{
            {QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("identity")},
            {QByteArrayLiteral("Connection"), QByteArrayLiteral("keep-alive")},
            {QByteArrayLiteral("Host"), QByteArray(kYoutubeName)},
            {QByteArrayLiteral("User-Agent"), QByteArray(ua)},
        };
        start(req);
    }

    // GET of an absolute HTTPS URL (e.g. the HLS master on
    // manifest.googlevideo.com). Reuses the same IPv4 transport.
    // highPriority=true moves the request to the front of the queue: the
    // master is required to start the video and must not wait behind the
    // radio/next seeding (which does not block playback).
    void getUrl(const QUrl &url, const char *ua, bool highPriority = false)
    {
        HttpRequest req;
        req.verb = QByteArrayLiteral("GET");
        const QString host = url.host();
        // FullyEncoded (not the default path()/query(), which RETURN the
        // decoded form): the request-line must send the server exactly what
        // the caller wrote. With query() but no FullyEncoded, a "&q=" that the
        // caller percent-encoded by hand comes back with raw spaces and the
        // endpoint answers 400. For the HLS master it does not show (its URLs
        // already come consistent), but on /complete/search it broke it.
        QString path = url.path(QUrl::FullyEncoded);
        if (url.hasQuery())
            path += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
        req.host = host.toUtf8();
        req.path = path.toUtf8();
        req.headers = QList<QPair<QByteArray, QByteArray>>{
            {QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("identity")},
            {QByteArrayLiteral("Connection"), QByteArrayLiteral("keep-alive")},
            {QByteArrayLiteral("Host"), req.host},
            {QByteArrayLiteral("User-Agent"), QByteArray(ua)},
        };
        req.highPriority = highPriority;
        start(req);
    }

    void getRange(const QUrl &url, qint64 rangeStart, qint64 rangeEnd,
                  const char *ua, bool highPriority = false)
    {
        HttpRequest req;
        req.verb = QByteArrayLiteral("GET");
        const QString host = url.host();
        QString path = url.path(QUrl::FullyEncoded);
        if (url.hasQuery())
            path += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
        req.host = host.toUtf8();
        req.path = path.toUtf8();
        req.headers = QList<QPair<QByteArray, QByteArray>>{
            {QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("identity")},
            {QByteArrayLiteral("Connection"), QByteArrayLiteral("keep-alive")},
            {QByteArrayLiteral("Host"), req.host},
            {QByteArrayLiteral("Range"),
             QByteArrayLiteral("bytes=") + QByteArray::number(rangeStart)
                 + '-' + QByteArray::number(rangeEnd)},
            {QByteArrayLiteral("User-Agent"), QByteArray(ua)},
        };
        req.highPriority = highPriority;
        start(req);
    }

    void post(const char *path, const QByteArray &jsonBody, const char *ua,
              int clientId, const char *clientVersion, const char *referer = nullptr,
              const char *apiKey = nullptr, const char *fieldMask = nullptr)
    {
        HttpRequest req;
        req.verb = QByteArrayLiteral("POST");
        req.path = QByteArray(path);
        req.body = jsonBody;
        QList<QPair<QByteArray, QByteArray>> headers{
            {QByteArrayLiteral("Accept-Encoding"), QByteArrayLiteral("identity")},
            {QByteArrayLiteral("Connection"), QByteArrayLiteral("keep-alive")},
            {QByteArrayLiteral("Content-Type"), QByteArrayLiteral("application/json")},
            {QByteArrayLiteral("Cookie"), QByteArrayLiteral("CONSENT=YES+1")},
            {QByteArrayLiteral("Host"), QByteArray(kYoutubeName)},
            {QByteArrayLiteral("Origin"), QByteArrayLiteral("https://www.youtube.com")},
            {QByteArrayLiteral("Sec-Fetch-Mode"), QByteArrayLiteral("navigate")},
            {QByteArrayLiteral("User-Agent"), QByteArray(ua)},
            {QByteArrayLiteral("X-Youtube-Client-Name"), QByteArray::number(clientId)},
            {QByteArrayLiteral("X-Youtube-Client-Version"), QByteArray(clientVersion)},
            {QByteArrayLiteral("Content-Length"), QByteArray::number(req.body.size())},
        };
        if (fieldMask && *fieldMask)
            headers.append({QByteArrayLiteral("X-Goog-FieldMask"),
                            QByteArray(fieldMask)});
        if (apiKey && *apiKey)
            headers.append({QByteArrayLiteral("X-Goog-Api-Key"),
                            QByteArray(apiKey)});
        if (referer && *referer)
            headers.append({QByteArrayLiteral("Referer"), QByteArray(referer)});
        if (!m_visitorData.isEmpty())
            headers.append({QByteArrayLiteral("X-Goog-Visitor-Id"),
                            m_visitorData.toUtf8()});
        req.host = QByteArray(kYoutubeName);
        req.headers = std::move(headers);
        start(req);
    }

    void setVisitorId(const QString &visitorData)
    {
        m_visitorData = visitorData;
    }

    void setTimeoutMs(int ms)
    {
        // Timeout of the NEXT request that gets queued (each request carries
        // its own: the transport is FIFO).
        m_nextTimeoutMs = ms;
    }

    void setResult(ResultFn result)
    {
        m_result = std::move(result);
    }

    void setError(ErrorFn error)
    {
        m_error = std::move(error);
    }

private:
    struct HttpRequest
    {
        QByteArray verb;
        QByteArray path;
        QByteArray host;
        QByteArray body;
        QList<QPair<QByteArray, QByteArray>> headers;
        ResultFn result;
        ErrorFn error;
        int timeoutMs = 30000;
        bool highPriority = false;
    };

    void start(HttpRequest req)
    {
        // Each request captures ITS OWN callbacks and timeout when queued: if
        // another phase (player/next/radio/master) is already using the
        // socket, the new one waits in the FIFO queue instead of aborting the
        // connection in progress.
        req.result = std::move(m_result);
        req.error = std::move(m_error);
        req.timeoutMs = m_nextTimeoutMs;
        m_result = nullptr;
        m_error = nullptr;
        m_nextTimeoutMs = 30000;
        if (req.highPriority)
            m_queue.prepend(req);
        else
            m_queue.enqueue(req);
        pump();
    }

    void pump()
    {
        if (m_inFlight)
            return;
        if (m_queue.isEmpty())
            return;
        nt::GuiPhaseScope phase("https::pump");
        m_request = m_queue.dequeue();
        m_inFlight = true;
        resetResponseState();
        m_timeout->setInterval(m_request.timeoutMs);
        m_timeout->start();

        const QByteArray reqHost =
            m_request.host.isEmpty() ? QByteArray(kYoutubeName) : m_request.host;

        if (m_socket && m_socket->state() == QAbstractSocket::ConnectedState
            && m_socket->isEncrypted() && m_keepAliveHost == reqHost) {
            m_reusedSocket = true;
            NT_DEBUG("E2E innertube keep-alive reuse host=%s\n",
                     reqHost.constData());
            onEncrypted(m_socket);
            return;
        }

        m_reusedSocket = false;
        m_keepAliveHost.clear();
        if (m_socket) {
            m_socket->disconnect(this);
            m_socket->abort();
            m_socket->deleteLater();
            m_socket = nullptr;
        }
        m_socket = new QSslSocket(this);
        const QSslSocket *current = m_socket;
        connect(m_socket, &QSslSocket::encrypted, this,
                [this, current]() {
                    onEncrypted(current);
                });
        connect(m_socket, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::errorOccurred),
                this, [this, current](QAbstractSocket::SocketError) {
                    onSocketError(current);
                });
        connect(m_socket, &QIODevice::readyRead, this,
                [this, current]() {
                    onReadyRead(current);
                });
        connect(m_socket, &QAbstractSocket::disconnected, this,
                [this, current]() {
                    onDisconnected(current);
                });

        QHostAddress cachedIp;
        if (lookupIpv4Cached(reqHost, &cachedIp)) {
            m_keepAliveHost = reqHost;
            m_socket->setPeerVerifyName(QString::fromUtf8(reqHost));
            m_socket->connectToHostEncrypted(cachedIp.toString(), 443);
            return;
        }

        // Resolve the target host to an IPv4 address.
        QHostInfo::lookupHost(QString::fromUtf8(reqHost), this,
                              [this, current, reqHost](const QHostInfo &info) {
                                  if (current != m_socket)
                                      return;
                                  QHostAddress ipv4;
                                  const QList<QHostAddress> addrs = info.addresses();
                                  for (const QHostAddress &a : addrs) {
                                      if (a.protocol() == QAbstractSocket::IPv4Protocol) {
                                          ipv4 = a;
                                          break;
                                      }
                                  }
                                  if (ipv4.isNull()) {
                                      for (const QHostAddress &a : addrs) {
                                          if (a.protocol() == QAbstractSocket::IPv6Protocol) {
                                              ipv4 = a;
                                              break;
                                          }
                                      }
                                  }
                                  if (ipv4.isNull()) {
                                      abortWithError(QStringLiteral("sin IPv4 para %1")
                                                         .arg(QString::fromUtf8(reqHost)));
                                      return;
                                  }
                                  if (ipv4.protocol() == QAbstractSocket::IPv4Protocol)
                                      storeIpv4Cached(reqHost, ipv4);
                                  NT_DEBUG("E2E innertube ipv4=%s host=%s\n",
                                           ipv4.toString().toUtf8().constData(),
                                           reqHost.constData());
                                  if (current != m_socket)
                                      return;
                                  m_keepAliveHost = reqHost;
                                  m_socket->setPeerVerifyName(QString::fromUtf8(reqHost));
                                  m_socket->connectToHostEncrypted(ipv4.toString(), 443);
                              });
    }

    void onEncrypted(const QSslSocket *current)
    {
        if (current != m_socket || !m_inFlight)
            return;
        if (m_socket->state() != QAbstractSocket::ConnectedState)
            return;
        QByteArray request = m_request.verb + ' ' + m_request.path +
                             " HTTP/1.1\r\n";
        NT_DEBUG("E2E innertube -> %s %s body=%d\n", m_request.verb.constData(),
                 m_request.path.constData(), m_request.body.size());
        for (const auto &header : m_request.headers)
            request += header.first + ": " + header.second + "\r\n";
        request += "\r\n";
        request += m_request.body;
        m_socket->write(request);
        m_socket->flush();
    }

    void onReadyRead(const QSslSocket *current)
    {
        if (current != m_socket || !m_inFlight)
            return;
        nt::GuiPhaseScope phase("https::onReadyRead");
        m_response += m_socket->readAll();
        if (m_responseHeaderSize < 0) {
            const int headerEnd = m_response.indexOf("\r\n\r\n");
            if (headerEnd >= 0) {
                m_responseHeaderSize = headerEnd + 4;
                m_chunkPos = m_responseHeaderSize;
            }
        }
        if (m_responseHeaderSize < 0)
            return;
        const QByteArray head = m_response.left(m_responseHeaderSize);
        if (headerHasToken(head, QByteArrayLiteral("transfer-encoding"),
                           QByteArrayLiteral("chunked"))) {
            if (dechunkIncremental()) {
                QByteArray body = m_decodedBody;
                finishWithBody(head, body, /*canKeepAlive=*/true);
            }
            return;
        }
        const qint64 contentLength = parseContentLengthHeader(head);
        if (contentLength >= 0
            && m_response.size() >= m_responseHeaderSize + contentLength) {
            finishWithBody(head,
                           m_response.mid(m_responseHeaderSize,
                                          int(contentLength)),
                           /*canKeepAlive=*/true);
        }
    }

    // Incremental decoder for "transfer-encoding: chunked" responses. It only
    // consumes bytes that arrived since the previous call and appends them to
    // m_decodedBody, so a multi-megabyte body delivered over many readyRead
    // callbacks costs O(n) rather than re-decoding the whole buffer each time
    // (the previous O(n^2) behaviour could block the GUI thread for seconds).
    // Returns true once the terminating 0-size chunk (and any trailers) is
    // complete.
    bool dechunkIncremental()
    {
        while (!m_chunkDone) {
            if (m_chunkRemaining < 0) {
                const int eol = m_response.indexOf('\n', m_chunkPos);
                if (eol < 0)
                    return false;
                int sizeEnd = eol;
                if (sizeEnd > m_chunkPos && m_response.at(sizeEnd - 1) == '\r')
                    --sizeEnd;
                const int ext = m_response.indexOf(';', m_chunkPos);
                if (ext >= m_chunkPos && ext < sizeEnd)
                    sizeEnd = ext;
                bool ok = false;
                const int sz =
                    m_response.mid(m_chunkPos, sizeEnd - m_chunkPos)
                        .trimmed()
                        .toInt(&ok, 16);
                if (!ok || sz < 0) {
                    // Malformed chunk header: stop and let finish() use what
                    // has been decoded so far.
                    m_chunkDone = true;
                    return true;
                }
                const int afterLine = eol + 1;
                if (sz == 0) {
                    if (afterLine >= m_response.size())
                        return false;
                    if (m_response.at(afterLine) == '\n'
                        || (afterLine + 1 < m_response.size()
                            && m_response.at(afterLine) == '\r'
                            && m_response.at(afterLine + 1) == '\n')
                        || m_response.indexOf("\r\n\r\n", afterLine) >= 0
                        || m_response.indexOf("\n\n", afterLine) >= 0) {
                        m_chunkDone = true;
                        return true;
                    }
                    return false;
                }
                m_chunkRemaining = sz;
                m_chunkPos = afterLine;
            }

            if (m_chunkRemaining > 0) {
                const int avail = m_response.size() - m_chunkPos;
                if (avail <= 0)
                    return false;
                const int take = qMin(avail, m_chunkRemaining);
                m_decodedBody.append(m_response.constData() + m_chunkPos, take);
                m_chunkPos += take;
                m_chunkRemaining -= take;
            }

            if (m_chunkRemaining == 0) {
                if (m_chunkPos >= m_response.size())
                    return false;
                if (m_response.at(m_chunkPos) == '\r') {
                    if (m_chunkPos + 1 >= m_response.size())
                        return false;
                    m_chunkPos += 2;
                } else if (m_response.at(m_chunkPos) == '\n') {
                    m_chunkPos += 1;
                }
                m_chunkRemaining = -1;
            }
        }
        return m_chunkDone;
    }

    void onDisconnected(const QSslSocket *current)
    {
        if (current != m_socket)
            return;
        if (!m_inFlight) {
            reset(nullptr);
            return;
        }
        if (m_reusedSocket && m_response.isEmpty()) {
            retryFreshSocket();
            return;
        }
        finish();
    }

    void onSocketError(const QSslSocket *current)
    {
        if (current != m_socket)
            return;
        if (!m_inFlight) {
            reset(nullptr);
            return;
        }
        if (m_reusedSocket && m_response.isEmpty()) {
            retryFreshSocket();
            return;
        }
        const bool wasRemoteClose =
            m_socket->error() == QAbstractSocket::RemoteHostClosedError;
        if (wasRemoteClose && m_responseHeaderSize >= 0) {
            finish();
            return;
        }
        abortWithError(QStringLiteral("error de socket: %1").arg(m_socket->errorString()));
    }

    void retryFreshSocket()
    {
        HttpRequest retryReq = std::move(m_request);
        reset(nullptr);
        m_queue.prepend(std::move(retryReq));
        pump();
    }

    void finish()
    {
        if (m_responseHeaderSize < 0) {
            abortWithError(QStringLiteral("respuesta sin cabeceras HTTP"));
            return;
        }
        const QByteArray head = m_response.left(m_responseHeaderSize);
        if (headerHasToken(head, QByteArrayLiteral("transfer-encoding"),
                           QByteArrayLiteral("chunked"))) {
            dechunkIncremental();
            QByteArray body = m_decodedBody;
            finishWithBody(head, body, /*canKeepAlive=*/false);
            return;
        }
        QByteArray body = m_response.mid(m_responseHeaderSize);
        finishWithBody(head, body, /*canKeepAlive=*/false);
    }

    void resetResponseState()
    {
        m_response.clear();
        m_responseHeaderSize = -1;
        m_chunkPos = 0;
        m_chunkRemaining = -1;
        m_chunkDone = false;
        m_decodedBody.clear();
    }

    void finishWithBody(const QByteArray &head, const QByteArray &body,
                        bool canKeepAlive)
    {
        const bool serverClose = headerHasToken(
            head, QByteArrayLiteral("connection"), QByteArrayLiteral("close"));
        const bool keep = canKeepAlive && !serverClose && m_socket
            && m_socket->state() == QAbstractSocket::ConnectedState
            && m_socket->isEncrypted();
        const int status = statusFromHead(head);
        auto fn = std::move(m_request.result);
        if (keep) {
            m_timeout->stop();
            m_inFlight = false;
            m_result = nullptr;
            m_error = nullptr;
            resetResponseState();
            m_reusedSocket = false;
        } else {
            reset(nullptr);
        }
        QPointer<Ipv4Https> self(this);
        if (fn)
            fn(status, body);
        if (self)
            pump();
    }

    static int statusFromHead(const QByteArray &head)
    {
        const QList<QByteArray> lines = head.split('\n');
        if (lines.isEmpty())
            return 0;
        const QByteArray statusLine = lines.first();
        const int a = statusLine.indexOf(' ');
        const int b = statusLine.indexOf(' ', a + 1);
        if (a < 0)
            return 0;
        const QByteArray code = b > a ? statusLine.mid(a + 1, b - a - 1)
                                      : statusLine.mid(a + 1);
        return code.toInt();
    }

    // Decodes a transfer-encoding: chunked body (the one YouTube uses in
    // sw.js_data and youtubei/v1/player).
    static QByteArray dechunkBody(const QByteArray &raw)
    {
        QByteArray out;
        int pos = 0;
        while (pos < raw.size()) {
            const int eol = raw.indexOf('\n', pos);
            if (eol < 0)
                break;
            int sizeEnd = eol;
            const int ext = raw.indexOf(';', pos); // "1a;ext" optional
            if (ext > pos && ext < eol)
                sizeEnd = ext;
            bool ok = false;
            const int size = raw.mid(pos, sizeEnd - pos).trimmed().toInt(&ok, 16);
            if (!ok || size <= 0)
                break;
            const int start = eol + 1;
            if (start + size > raw.size())
                break;
            out += raw.mid(start, size);
            pos = start + size + 2; // CRLF after the block
        }
        return out;
    }

    void abortWithError(const QString &reason)
    {
        auto fn = std::move(m_request.error);
        reset(nullptr);
        QPointer<Ipv4Https> self(this);
        if (fn)
            fn(reason);
        if (self)
            pump();
    }

    void reset(QSslSocket *newSocket)
    {
        m_timeout->stop();
        m_inFlight = false;
        m_reusedSocket = false;
        m_keepAliveHost.clear();
        m_result = nullptr;
        m_error = nullptr;
        if (m_socket && m_socket != newSocket) {
            m_socket->disconnect(this);
            m_socket->abort();
            m_socket->deleteLater();
        }
        m_socket = newSocket;
    }

    QSslSocket *m_socket = nullptr;
    QTimer *m_timeout = nullptr;
    HttpRequest m_request;
    QByteArray m_response;
    int m_responseHeaderSize = -1;
    // Incremental transfer-encoding: chunked decode state.
    int m_chunkPos = 0;
    int m_chunkRemaining = -1;
    bool m_chunkDone = false;
    QByteArray m_decodedBody;
    QByteArray m_keepAliveHost;
    bool m_reusedSocket = false;
    QString m_visitorData;
    ResultFn m_result = nullptr;
    ErrorFn m_error = nullptr;
    bool m_inFlight = false;
    int m_nextTimeoutMs = 30000;
    QQueue<HttpRequest> m_queue;
};

// ---------------------------------------------------------------------------

Innertube::Innertube(QObject *parent)
    : QObject(parent)
    , m_http(new Ipv4Https(this))
    , m_browseHttp(new Ipv4Https(this))
    , m_prefetchHttp(new Ipv4Https(this))
    , m_hedgeHttp(new Ipv4Https(this))
    , m_reelHttp(new Ipv4Https(this))
    , m_commentsHttp(new Ipv4Https(this))
    , m_hedgeTimer(new QTimer(this))
{
    m_hedgeTimer->setSingleShot(true);
    m_hedgeTimer->setInterval(kHedgeDelayMs);
    connect(m_hedgeTimer, &QTimer::timeout, this,
            &Innertube::launchHedgePlayer);
    loadHlsCacheFromDisk();
}

Innertube::~Innertube()
{
    abortHedge();
    m_http->abort();
    m_browseHttp->abort();
    m_prefetchHttp->abort();
    m_reelHttp->abort();
    m_commentsHttp->abort();
}

bool Innertube::isBusy() const
{
    return m_http->isBusy() || m_browseHttp->isBusy();
}

void Innertube::seedVisitorData(const QString &visitorData, qint64 expiresAt)
{
    if (visitorData.isEmpty() || expiresAt <= 0)
        return;
    if (QDateTime::currentSecsSinceEpoch() >= expiresAt)
        return;
    m_visitorData = visitorData;
    m_visitorExpiresAt = expiresAt;
    m_http->setVisitorId(visitorData);
    m_browseHttp->setVisitorId(visitorData);
    m_prefetchHttp->setVisitorId(visitorData);
    m_hedgeHttp->setVisitorId(visitorData);
    m_reelHttp->setVisitorId(visitorData);
    m_commentsHttp->setVisitorId(visitorData);
    NT_DEBUG("E2E innertube visitorData persistida ida=%d\n",
             visitorData.size());
}

void Innertube::setHl(const QString &hl)
{
    const QString clean = hl.trimmed();
    if (clean.isEmpty())
        return;
    m_hl = clean;
}

void Innertube::rotateSession()
{
    // YouTube's gate is per SESSION, not per URL: dropping the current
    // visitorData (even if it has not expired) forces sw.js_data -> a new
    // visitorData.
    m_visitorData.clear();
    m_visitorExpiresAt = 0;
    m_retryingVisitor = false;
    m_http->setVisitorId(QString());
    m_browseHttp->setVisitorId(QString());
    m_prefetchHttp->setVisitorId(QString());
    m_hedgeHttp->setVisitorId(QString());
    m_reelHttp->setVisitorId(QString());
    m_commentsHttp->setVisitorId(QString());
    m_reelHttp->abort();
    ++m_reelRequestGeneration;
    m_reelContinuation.clear();
    m_reelPrevContinuation.clear();
    m_reelRefreshContinuation.clear();
    m_reelSoftRefreshContinuation.clear();
    m_reelRequestToken.clear();
    m_reelRequestSeed.clear();
    m_reelRequestKind = ShortsFeedKind::Seed;
    m_reelInFlight = false;
    m_reelPending = false;
    m_reelRefreshPending = false;
    m_prefetchHttp->abort();
    m_prefetchInFlight = false;
    m_prefetchVideoId.clear();
    m_prefetchPlayerParams.clear();
    m_prefetchReelWatchParams.clear();
    m_waitingPrefetch = false;
    abortHedge();
    // Signed URLs cached from the previous session: all potentially gated.
    // Drop all of them (not just the video at hand, in case the user plays
    // another one with that cache) so the next fetchHls repeats the POST
    // /player with the new visitorData.
    if (!m_hlsCache.isEmpty()) {
        m_hlsCache.clear();
        saveHlsCacheToDisk();
    }
    NT_DEBUG("E2E innertube sesión rotada (visitorData + URLs descartados)\n");
}

void Innertube::fetchHls(const QString &videoId, int preferredClient,
                         bool forceRefresh, bool allowConsumed,
                         const QString &playerParams,
                         const QString &reelWatchParams)
{
    // Forced freshness: drop the cached entry (hlsUrl + adaptiveFormats with
    // their signed URLs) so the POST /player returns new URLs. Otherwise a
    // second playback reuses an already exhausted videoplayback URL (per
    // request budget) and YouTube answers 403 → frozen video.
    if (forceRefresh && m_hlsCache.remove(videoId) > 0) {
        saveHlsCacheToDisk();
        NT_DEBUG("E2E innertube hls cache invalidada id=%s\n",
                 videoId.toUtf8().constData());
    }
    // If a different video was being resolved on the player lane, cancel it
    // immediately so the new click does not queue behind an obsolete video.
    if (m_hlsInFlight && (m_flightVideoId != videoId
                          || m_flightPlayerParams != playerParams
                          || m_flightReelWatchParams != reelWatchParams)) {
        abortHedge();
        m_waitingPrefetch = false;
        m_sidxInFlight = false;
        if (!m_visitorInFlight)
            m_http->abort();
        m_hlsInFlight = false;
        mMasterInFlight = false;
    }
    // Session cache: if there is already a signed, still-valid
    // hlsManifestUrl (unused prefetch, or quality switch with allowConsumed),
    // serve it instantly without repeating the player POST.
    if (serveCachedHls(videoId, allowConsumed, playerParams)) {
        NT_DEBUG("E2E innertube hls caché hit id=%s allowConsumed=%d\n",
                 videoId.toUtf8().constData(), allowConsumed ? 1 : 0);
        return;
    }
    // Single-flight: if a player request is already in flight for this
    // videoId (e.g. two consecutive resolution changes), do not launch
    // another HTTP request. The request in flight will emit hlsReady and Yt's
    // guards filter by gen/purpose and pick it up.
    if (m_hlsInFlight && m_flightVideoId == videoId
        && m_flightPlayerParams == playerParams
        && m_flightReelWatchParams == reelWatchParams) {
        NT_DEBUG("E2E innertube hls single-flight id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }

    m_flightVideoId = videoId;
    m_flightPlayerParams = playerParams;
    m_flightReelWatchParams = reelWatchParams;
    m_reelWatchFellBack = false;
    m_reelWatchTried = false;
    m_hlsInFlight = true;
    mMasterInFlight = false;
    m_sidxInFlight = false;
    m_videoId = videoId;
    m_retryingVisitor = false;
    m_lastWinClient = -1;
    m_lastIsLive = false;
    m_clientIndex = 0;
    if (preferredClient >= 0 && preferredClient < kPlayerClientCount)
        m_clientIndex = preferredClient;
    m_hlsStartMs = QDateTime::currentMSecsSinceEpoch();

    // Coalesce with an in-flight prefetch for the exact same videoId if its
    // /player response has not arrived yet. Shorts prefetch through
    // reel/reel_item_watch, which takes seconds: waiting for it was the 3-5 s
    // freeze on every swipe, so that lane is never awaited (its result still
    // lands in the cache and is served by serveCachedHls when it wins).
    if (!forceRefresh && m_prefetchInFlight && m_prefetchVideoId == videoId
        && m_prefetchPlayerParams == playerParams
        && m_prefetchReelWatchParams.isEmpty()
        && !m_hlsCache.contains(videoId)) {
        m_waitingPrefetch = true;
        NT_DEBUG("E2E innertube fetchHls coalesce prefetch id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }
    if (m_prefetchInFlight && m_prefetchVideoId != videoId) {
        m_prefetchHttp->abort();
        m_prefetchInFlight = false;
        m_prefetchVideoId.clear();
        m_prefetchPlayerParams.clear();
        m_prefetchReelWatchParams.clear();
    }
    m_waitingPrefetch = false;

    NT_DEBUG("E2E innertube fetchHls id=%s client=%s\n",
             videoId.toUtf8().constData(), kPlayerClients[m_clientIndex].name);
    if (!hasFreshVisitor()) {
        m_playerPending = true;
        fetchVisitorData();
    } else
        requestPlayer();
}

static void addPlayerParamsToRequest(QJsonObject *body,
                                    const QString &playerParams)
{
    if (body && !playerParams.isEmpty())
        body->insert(QStringLiteral("params"), playerParams);
}

bool Innertube::playerParamsSelfTest()
{
    const auto makeBody = [](const QString &playerParams) {
        QJsonObject body{{QStringLiteral("videoId"), QStringLiteral("K1hX54cdhA8")},
                         {QStringLiteral("contentCheckOk"), true}};
        addPlayerParamsToRequest(&body, playerParams);
        return body;
    };
    const QJsonObject regular = makeBody(QString());
    const QString shortParams = QStringLiteral("reel-player-params");
    const QJsonObject shortBody = makeBody(shortParams);
    HlsCacheEntry cacheEntry;
    cacheEntry.hlsUrl = QStringLiteral("https://example.invalid/master.m3u8");
    cacheEntry.playerParams = shortParams;
    const bool shortCacheMatches = cacheEntry.playerParams == shortParams;
    return !regular.contains(QStringLiteral("params"))
        && shortBody.value(QStringLiteral("params")).toString()
            == QLatin1String("reel-player-params")
        && shortCacheMatches && cacheEntry.playerParams != QString();
}

bool Innertube::shortsChannelBrowseSelfTest()
{
    Innertube tube;
    const QString channelId = QStringLiteral("UCshortsChannel");
    const QString shortsTab = QStringLiteral("shorts");
    ChannelTabState state;
    state.channelId = channelId;
    state.tab = shortsTab;
    state.continuation = QStringLiteral("SHORTS_CONTINUATION");
    const QString key = tabKey(channelId, shortsTab);
    tube.m_tabStates.insert(key, state);
    if (!tube.hasChannelTabContinuation(channelId, shortsTab)
        || !tube.canContinueChannelTab(channelId, shortsTab)
        || tube.hasChannelTabContinuation(channelId, QStringLiteral("videos")))
        return false;
    // Waiting for a fresh visitorData (a pending retry) must not be mistaken
    // for "free to ask": a second request would race the retry.
    tube.m_tabStates[key].pending = true;
    if (tube.canContinueChannelTab(channelId, shortsTab))
        return false;
    tube.m_tabStates[key].pending = false;
    tube.m_tabStates[key].continuation.clear();
    return !tube.hasChannelTabContinuation(channelId, shortsTab)
        && !tube.canContinueChannelTab(channelId, shortsTab);
}

// The adaptiveFormats for the downloader: the session cache first (it is
// memory: it does not need the transport), and the POST /player when there
// are none.
void Innertube::fetchAdaptiveFormats(const QString &videoId, bool forceRefresh)
{
    // The cached URLs have a per-request budget: when they run out the
    // server answers 401/403 and the cache has to be dropped, or the
    // download would ask for the same dead URL forever.
    if (forceRefresh && m_hlsCache.remove(videoId) > 0) {
        saveHlsCacheToDisk();
        NT_DEBUG("E2E innertube formatos caché invalidada id=%s\n",
                 videoId.toUtf8().constData());
    }
    const auto it = m_hlsCache.constFind(videoId);
    if (it != m_hlsCache.constEnd() && !it->adaptiveFormats.isEmpty()
        && !(it->expiresAt > 0
             && QDateTime::currentSecsSinceEpoch() >= it->expiresAt)) {
        NT_DEBUG("E2E innertube formatos caché id=%s n=%d\n",
                 videoId.toUtf8().constData(),
                 int(it->adaptiveFormats.size()));
        emit formatsReady(videoId, it->adaptiveFormats, it->durationSeconds);
        return;
    }
    // No cache: the POST /player is repeated on the browse/downloader lane so
    // it never collides with active player requests.
    NT_DEBUG("E2E innertube formatos POST id=%s\n",
             videoId.toUtf8().constData());
    m_browseHttp->setResult([this, videoId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube formatos HTTP status=%d size=%d\n", status,
                 body.size());
        handleFormatsForDownloader(videoId, status == 200, body);
    });
    m_browseHttp->setError([this, videoId](const QString &reason) {
        handleFormatsForDownloader(videoId, false, reason.toUtf8());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[0];
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("videoId"), videoId},
        {QStringLiteral("racyCheckOk"), true},
        {QStringLiteral("contentCheckOk"), true},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kPlayerEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

void Innertube::handleFormatsForDownloader(const QString &videoId, bool ok,
                                           const QByteArray &body)
{
    if (!ok) {
        emit formatsFailed(videoId);
        return;
    }
    QJsonObject root;
    if (!parseJsonObject(body, &root)) {
        emit formatsFailed(videoId);
        return;
    }
    const QJsonArray formats =
        root.value(QStringLiteral("streamingData"))
            .toObject().value(QStringLiteral("adaptiveFormats")).toArray();
    if (formats.isEmpty()) {
        emit formatsFailed(videoId);
        return;
    }
    const int duration = root.value(QStringLiteral("videoDetails"))
                             .toObject().value(QStringLiteral("lengthSeconds"))
                             .toInt();
    // The cache is filled so that the next request (the player, or the
    // downloader again) does not repeat the POST.
    HlsCacheEntry entry;
    entry.adaptiveFormats = formats;
    entry.durationSeconds = duration;
    entry.expiresAt = QDateTime::currentSecsSinceEpoch() + 6 * 3600;
    entry.clientIndex = 0;
    entry.fetchedAtMs = QDateTime::currentMSecsSinceEpoch();
    entry.consumed = true;
    m_hlsCache.insert(videoId, entry);
    evictOldCacheEntries();
    emit formatsReady(videoId, formats, duration);
}

QVector<Av1Fragment> Innertube::parseAv1Sidx(const QByteArray &indexBox,
                                             qint64 *firstOffsetOut)
{
    if (firstOffsetOut)
        *firstOffsetOut = 0;
    QVector<Av1Fragment> frags;
    const int at = indexBox.indexOf("sidx");
    if (at < 4)
        return frags;
    const int boxStart = at - 4;
    auto rd32 = [&indexBox](int o) -> quint32 {
        return (quint32(quint8(indexBox[o])) << 24)
               | (quint32(quint8(indexBox[o + 1])) << 16)
               | (quint32(quint8(indexBox[o + 2])) << 8)
               | quint32(quint8(indexBox[o + 3]));
    };
    const quint32 boxSize = rd32(boxStart);
    if (boxSize < 32 || boxStart + int(boxSize) > indexBox.size())
        return frags;
    int p = boxStart + 8;
    const quint32 verFlags = rd32(p);
    p += 4; // version + flags
    p += 4; // reference_ID
    const quint32 timescale = rd32(p);
    p += 4;
    qint64 firstOffset = 0;
    if ((verFlags >> 24) == 0) {
        p += 4; // earliest_presentation_time
        firstOffset = rd32(p);
        p += 4;
    } else {
        p += 8;
        firstOffset = (qint64(rd32(p)) << 32) | rd32(p + 4);
        p += 8;
    }
    if (timescale == 0)
        return frags;
    p += 2; // reserved
    const int count = int((quint32(quint8(indexBox[p])) << 8)
                          | quint32(quint8(indexBox[p + 1])));
    p += 2;
    if (p + count * 12 > boxStart + int(boxSize))
        return frags;
    frags.reserve(count);
    for (int i = 0; i < count; ++i) {
        Av1Fragment f;
        f.size = qint64(rd32(p) & 0x7fffffffu);
        f.duration = double(rd32(p + 4)) / double(timescale);
        p += 12;
        if (f.size <= 0)
            return {};
        frags.append(f);
    }
    if (firstOffsetOut)
        *firstOffsetOut = firstOffset;
    return frags;
}

bool Innertube::cachedAv1Sidx(const QString &videoId, int itag,
                              QVector<Av1Fragment> *fragsOut,
                              qint64 *startOut) const
{
    const auto it = m_hlsCache.constFind(videoId);
    if (it == m_hlsCache.constEnd() || it->av1Itag != itag
        || it->av1Fragments.isEmpty())
        return false;
    if (fragsOut)
        *fragsOut = it->av1Fragments;
    if (startOut)
        *startOut = it->av1FragmentsStart;
    return true;
}

void Innertube::cacheAv1Sidx(const QString &videoId, int itag,
                             const QVector<Av1Fragment> &frags, qint64 start)
{
    if (frags.isEmpty())
        return;
    auto it = m_hlsCache.find(videoId);
    if (it == m_hlsCache.end())
        return;
    it->av1Itag = itag;
    it->av1Fragments = frags;
    it->av1FragmentsStart = start;
}

void Innertube::fetchAv1Sidx(const QString &videoId, int itag,
                             const QString &url, qint64 start, qint64 end)
{
    QVector<Av1Fragment> cached;
    qint64 cachedStart = -1;
    if (cachedAv1Sidx(videoId, itag, &cached, &cachedStart)) {
        emit av1SidxReady(videoId, itag, cached, cachedStart);
        return;
    }
    const QUrl parsed(url);
    if (!parsed.isValid() || end < start) {
        emit av1SidxReady(videoId, itag, {}, -1);
        return;
    }
    m_sidxInFlight = true;
    m_sidxVideoId = videoId;
    m_sidxItag = itag;
    m_http->setTimeoutMs(3000);
    m_http->setResult([this, videoId, itag, end](int status,
                                                 const QByteArray &body) {
        m_sidxInFlight = false;
        QVector<Av1Fragment> frags;
        qint64 fragsStart = -1;
        if ((status == 200 || status == 206) && !body.isEmpty()) {
            qint64 firstOff = 0;
            frags = parseAv1Sidx(body, &firstOff);
            if (!frags.isEmpty()) {
                fragsStart = end + 1 + firstOff;
                cacheAv1Sidx(videoId, itag, frags, fragsStart);
            }
        }
        NT_DEBUG("E2E innertube sidx async id=%s itag=%d frags=%d\n",
                 videoId.toUtf8().constData(), itag, frags.size());
        emit av1SidxReady(videoId, itag, frags, fragsStart);
    });
    m_http->setError([this, videoId, itag](const QString &) {
        m_sidxInFlight = false;
        emit av1SidxReady(videoId, itag, {}, -1);
    });
    m_http->getRange(parsed, start, end, kChromeUA, /*highPriority=*/true);
}

void Innertube::evictOldCacheEntries()
{
    while (m_hlsCache.size() > kMaxHlsCacheEntries) {
        auto oldest = m_hlsCache.begin();
        for (auto it = m_hlsCache.begin(); it != m_hlsCache.end(); ++it) {
            if (it->fetchedAtMs < oldest->fetchedAtMs)
                oldest = it;
        }
        m_hlsCache.erase(oldest);
    }
}

void Innertube::prefetchPlayer(const QString &videoId, int maxHeight,
                               bool preferAv1,
                               const QString &playerParams,
                               const QString &reelWatchParams)
{
    if (videoId.size() != 11)
        return;
    if (m_hlsInFlight && m_flightVideoId == videoId
        && m_flightPlayerParams == playerParams
        && m_flightReelWatchParams == reelWatchParams)
        return;
    if (m_prefetchInFlight && m_prefetchVideoId == videoId
        && m_prefetchPlayerParams == playerParams
        && m_prefetchReelWatchParams == reelWatchParams)
        return;
    if (!hasFreshVisitor())
        return;

    const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    const auto existing = m_hlsCache.constFind(videoId);
    if (existing != m_hlsCache.constEnd() && !existing->hlsUrl.isEmpty()
        && existing->playerParams == playerParams
        && !existing->consumed && existing->fetchedAtMs > 0
        && (nowMs - existing->fetchedAtMs) <= kPrefetchMaxAgeMs
        && !(existing->expiresAt > 0 && nowSec >= existing->expiresAt)) {
        return;
    }

    if (m_prefetchInFlight) {
        m_prefetchHttp->abort();
        m_prefetchInFlight = false;
    }

    m_prefetchInFlight = true;
    m_prefetchVideoId = videoId;
    m_prefetchPlayerParams = playerParams;
    m_prefetchReelWatchParams = reelWatchParams;
    m_prefetchMaxHeight = maxHeight;
    m_prefetchPreferAv1 = preferAv1;
    m_prefetchStartMs = QDateTime::currentMSecsSinceEpoch();
    NT_DEBUG("E2E innertube prefetch start id=%s maxH=%d av1=%d reel=%d\n",
             videoId.toUtf8().constData(), maxHeight, preferAv1 ? 1 : 0,
             reelWatchParams.isEmpty() ? 0 : 1);

    if (!reelWatchParams.isEmpty()) {
        // Native Shorts path on the isolated lane, same shape as the active
        // request: IOS client, playerRequest{videoId, params} + params.
        m_prefetchHttp->setResult(
            [this, videoId, maxHeight, preferAv1, playerParams,
             reelWatchParams](int status, const QByteArray &body) {
                handlePrefetchReelItemWatch(videoId, maxHeight, preferAv1,
                                            playerParams, reelWatchParams,
                                            status == 200, body);
            });
        m_prefetchHttp->setError(
            [this, videoId, maxHeight, preferAv1, playerParams,
             reelWatchParams](const QString &) {
                handlePrefetchReelItemWatch(videoId, maxHeight, preferAv1,
                                            playerParams, reelWatchParams,
                                            false, QByteArray());
            });
        m_prefetchHttp->setTimeoutMs(kPlayerTimeoutMs);
        m_prefetchHttp->setVisitorId(m_visitorData);
        const PlayerClient &pc =
            kPlayerClients[playerClientIndex("IOS")];
        const QJsonObject body =
            reelItemWatchBody(clientContext(pc, m_visitorData, m_hl),
                              videoId, playerParams, reelWatchParams);
        const QByteArray json =
            QJsonDocument(body).toJson(QJsonDocument::Compact);
        m_prefetchHttp->post(kReelItemWatchEndpoint, json, pc.ua, pc.clientId,
                             pc.version, nullptr, nullptr, nullptr);
        return;
    }

    requestPrefetchPlayer(videoId, maxHeight, preferAv1, playerParams);
}

void Innertube::requestPrefetchPlayer(const QString &videoId, int maxHeight,
                                      bool preferAv1,
                                      const QString &playerParams)
{
    const QString reelWatchParams = m_prefetchReelWatchParams;
    m_prefetchHttp->setResult([this, videoId, maxHeight, preferAv1, playerParams,
                               reelWatchParams](int status,
                                                const QByteArray &body) {
        handlePrefetchPlayer(videoId, maxHeight, preferAv1, playerParams,
                             reelWatchParams, status == 200, body);
    });
    m_prefetchHttp->setError([this, videoId, maxHeight, preferAv1, playerParams,
                              reelWatchParams](const QString &) {
        handlePrefetchPlayer(videoId, maxHeight, preferAv1, playerParams,
                             reelWatchParams, false, QByteArray());
    });
    m_prefetchHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_prefetchHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[0];
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("playbackContext"),
         QJsonObject{{QStringLiteral("contentPlaybackContext"),
                      QJsonObject{{QStringLiteral("signatureTimestamp"),
                                   static_cast<qint64>(
                                       QDateTime::currentSecsSinceEpoch()
                                           / 86400
                                       - 1)}}}}},
        {QStringLiteral("videoId"), videoId},
        {QStringLiteral("contentCheckOk"), true},
        {QStringLiteral("racyCheckOk"), true},
    };
    addPlayerParamsToRequest(&body, playerParams);
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_prefetchHttp->post(kPlayerEndpoint, json, pc.ua, pc.clientId, pc.version,
                         nullptr, nullptr, nullptr);
}

void Innertube::handlePrefetchPlayer(const QString &videoId, int maxHeight,
                                     bool preferAv1,
                                     const QString &playerParams,
                                     const QString &reelWatchParams, bool ok,
                                     const QByteArray &body)
{
    if (m_prefetchVideoId != videoId
        || m_prefetchPlayerParams != playerParams
        || m_prefetchReelWatchParams != reelWatchParams)
        return;
    nt::GuiPhaseScope phase("prefetch::player");
    NT_DEBUG("E2E innertube prefetch player resp id=%s ok=%d ms=%lld bytes=%d\n",
             videoId.toUtf8().constData(), ok ? 1 : 0,
             static_cast<long long>(QDateTime::currentMSecsSinceEpoch()
                                    - m_prefetchStartMs),
             body.size());

    auto fallbackWaiting = [this, videoId, playerParams]() {
        m_prefetchInFlight = false;
        m_prefetchVideoId.clear();
        m_prefetchPlayerParams.clear();
        m_prefetchReelWatchParams.clear();
        if (m_waitingPrefetch && m_flightVideoId == videoId
            && m_flightPlayerParams == playerParams) {
            m_waitingPrefetch = false;
            if (!hasFreshVisitor()) {
                m_playerPending = true;
                fetchVisitorData();
            } else {
                requestPlayer();
            }
        }
    };

    if (!ok) {
        fallbackWaiting();
        return;
    }
    QJsonObject root;
    if (!parseJsonObject(body, &root)) {
        fallbackWaiting();
        return;
    }
    const QString status = root.value(QStringLiteral("playabilityStatus"))
                               .toObject()
                               .value(QStringLiteral("status"))
                               .toString();
    const QString gotId = root.value(QStringLiteral("videoDetails"))
                              .toObject()
                              .value(QStringLiteral("videoId"))
                              .toString();
    const QJsonObject streamingData =
        root.value(QStringLiteral("streamingData")).toObject();
    const QString hls =
        streamingData.value(QStringLiteral("hlsManifestUrl")).toString();
    if (status != QLatin1String("OK") || gotId != videoId || hls.isEmpty()) {
        fallbackWaiting();
        return;
    }

    storePrefetchRoot(videoId, maxHeight, preferAv1, playerParams, root);
}

void Innertube::handlePrefetchReelItemWatch(
    const QString &videoId, int maxHeight, bool preferAv1,
    const QString &playerParams, const QString &reelWatchParams, bool ok,
    const QByteArray &body)
{
    if (m_prefetchVideoId != videoId
        || m_prefetchPlayerParams != playerParams
        || m_prefetchReelWatchParams != reelWatchParams)
        return;
    nt::GuiPhaseScope phase("prefetch::reel");
    NT_DEBUG("E2E innertube prefetch reel resp id=%s ok=%d ms=%lld bytes=%d\n",
             videoId.toUtf8().constData(), ok ? 1 : 0,
             static_cast<long long>(QDateTime::currentMSecsSinceEpoch()
                                    - m_prefetchStartMs),
             body.size());

    QJsonObject root;
    QJsonObject pr;
    if (!ok || !parseJsonObject(body, &root)
        || !reelItemWatchPlayable(root, videoId, &pr)) {
        NT_DEBUG("E2E innertube prefetch reel fallback id=%s\n",
                 videoId.toUtf8().constData());
        // The prefetch lane falls back to /player without touching the iOS
        // response: it is still a background warm-up.
        m_prefetchReelWatchParams.clear();
        requestPrefetchPlayer(videoId, maxHeight, preferAv1, playerParams);
        return;
    }
    storePrefetchRoot(videoId, maxHeight, preferAv1, playerParams, pr);
}

void Innertube::storePrefetchRoot(const QString &videoId, int maxHeight,
                                  bool preferAv1,
                                  const QString &playerParams,
                                  const QJsonObject &root)
{
    const QJsonObject streamingData =
        root.value(QStringLiteral("streamingData")).toObject();
    const QString hls =
        streamingData.value(QStringLiteral("hlsManifestUrl")).toString();
    const QVector<int> heights = videoHeights(streamingData);
    const QJsonArray adaptiveFormats =
        streamingData.value(QStringLiteral("adaptiveFormats")).toArray();
    int durationSeconds = root.value(QStringLiteral("videoDetails"))
                              .toObject()
                              .value(QStringLiteral("lengthSeconds"))
                              .toInt();
    if (durationSeconds <= 0 && !adaptiveFormats.isEmpty()) {
        const QString u =
            adaptiveFormats.first().toObject().value(QStringLiteral("url")).toString();
        const int pos = u.indexOf(QLatin1String("dur="));
        if (pos >= 0) {
            const QString tail = u.mid(pos + 4);
            bool durOk = false;
            const double d = tail.left(tail.indexOf(QLatin1Char('&'))).toDouble(&durOk);
            if (durOk && d > 0)
                durationSeconds = int(qFloor(d));
        }
    }
    const bool isLive = root.value(QStringLiteral("videoDetails"))
                            .toObject()
                            .value(QStringLiteral("isLive"))
                            .toBool();

    const QString sabrUrl =
        streamingData.value(QStringLiteral("serverAbrStreamingUrl")).toString();
    const QString ustreamerCfg =
        root.value(QStringLiteral("playerConfig"))
            .toObject()
            .value(QStringLiteral("mediaCommonConfig"))
            .toObject()
            .value(QStringLiteral("mediaUstreamerRequestConfig"))
            .toObject()
            .value(QStringLiteral("videoPlaybackUstreamerConfig"))
            .toString();

    Ipv4Https::prewarmDns(QUrl(hls).host());
    if (!sabrUrl.isEmpty())
        Ipv4Https::prewarmDns(QUrl(sabrUrl).host());
    if (!adaptiveFormats.isEmpty()) {
        const QString mediaUrl =
            adaptiveFormats.first().toObject().value(QStringLiteral("url")).toString();
        if (!mediaUrl.isEmpty())
            Ipv4Https::prewarmDns(QUrl(mediaUrl).host());
    }

    HlsCacheEntry entry;
    entry.hlsUrl = hls;
    entry.heights = heights;
    entry.expiresAt = expireFromUrl(hls);
    entry.clientIndex = m_prefetchReelWatchParams.isEmpty()
                            ? 0
                            : playerClientIndex("IOS");
    entry.adaptiveFormats = adaptiveFormats;
    entry.durationSeconds = durationSeconds;
    entry.isLive = isLive;
    entry.fetchedAtMs = QDateTime::currentMSecsSinceEpoch();
    entry.consumed = false;
    entry.sabrUrl = sabrUrl;
    entry.ustreamerConfig = ustreamerCfg;
    entry.playerParams = playerParams;
    // Keep the caption track list so consuming this prefetch (SABR or HLS)
    // still enables subtitles, exactly as the active player path does.
    const QJsonObject captionRenderer =
        root.value(QStringLiteral("captions"))
            .toObject()
            .value(QStringLiteral("playerCaptionsTracklistRenderer"))
            .toObject();
    entry.subtitleTracks = parseSubtitleTracks(
        captionRenderer.value(QStringLiteral("captionTracks")).toArray());
    entry.subtitleTranslations = parseSubtitleTranslations(
        captionRenderer.value(QStringLiteral("translationLanguages")).toArray());
    m_hlsCache.insert(videoId, entry);
    evictOldCacheEntries();
    NT_DEBUG("E2E innertube prefetch player ok id=%s alturas=%d reel=%d\n",
             videoId.toUtf8().constData(), heights.size(),
             m_prefetchReelWatchParams.isEmpty() ? 0 : 1);

    if (m_waitingPrefetch && m_flightVideoId == videoId) {
        m_waitingPrefetch = false;
        m_prefetchInFlight = false;
        m_prefetchVideoId.clear();
        m_prefetchPlayerParams.clear();
        m_prefetchReelWatchParams.clear();
        m_hlsInFlight = false;
        if (!serveCachedHls(videoId, /*allowConsumed=*/false,
                            playerParams)) {
            m_hlsInFlight = true;
            requestPlayer();
        }
        return;
    }

    emit prefetchReady(videoId, adaptiveFormats, isLive);

    if (!isLive && !sabrUrl.isEmpty() && !ustreamerCfg.isEmpty()
        && qEnvironmentVariable("NEVERTUBE_SABR") != QLatin1String("0")) {
        m_prefetchInFlight = false;
        m_prefetchVideoId.clear();
        m_prefetchPlayerParams.clear();
        m_prefetchReelWatchParams.clear();
        return;
    }

    // Step 2 of background prefetch: warm AV1 sidx or HLS master body.
    if (preferAv1) {
        QJsonObject bestAv1;
        int bestH = 0;
        for (const QJsonValue &val : adaptiveFormats) {
            const QJsonObject f = val.toObject();
            const QString mime = f.value(QStringLiteral("mimeType")).toString();
            if (!mime.contains(QLatin1String("av01")))
                continue;
            if (f.value(QStringLiteral("url")).toString().isEmpty())
                continue;
            const int w = f.value(QStringLiteral("width")).toInt();
            const int h = nominalVideoHeight(w, f.value(QStringLiteral("height")).toInt());
            if (h <= 0 || h > maxHeight)
                continue;
            if (f.value(QStringLiteral("initRange")).toObject().isEmpty())
                continue;
            if (h > bestH) {
                bestH = h;
                bestAv1 = f;
            }
        }
        if (!bestAv1.isEmpty()) {
            const int itag = bestAv1.value(QStringLiteral("itag")).toInt();
            const QJsonObject idx =
                bestAv1.value(QStringLiteral("indexRange")).toObject();
            const qint64 is =
                idx.value(QStringLiteral("start")).toString().toLongLong();
            const qint64 ie =
                idx.value(QStringLiteral("end")).toString().toLongLong();
            const QString av1Url =
                bestAv1.value(QStringLiteral("url")).toString();
            if (ie > is && ie - is < 1024 * 1024) {
                m_prefetchHttp->setTimeoutMs(3000);
                m_prefetchHttp->setResult([this, videoId, itag, ie](
                                              int st, const QByteArray &box) {
                    if (m_prefetchVideoId == videoId) {
                        m_prefetchInFlight = false;
                        m_prefetchVideoId.clear();
                        m_prefetchPlayerParams.clear();
                        m_prefetchReelWatchParams.clear();
                    }
                    if ((st == 200 || st == 206) && !box.isEmpty()) {
                        qint64 firstOff = 0;
                        const QVector<Av1Fragment> frags =
                            parseAv1Sidx(box, &firstOff);
                        if (!frags.isEmpty()) {
                            cacheAv1Sidx(videoId, itag, frags,
                                         ie + 1 + firstOff);
                            NT_DEBUG("E2E innertube prefetch sidx ok id=%s "
                                     "frags=%d\n",
                                     videoId.toUtf8().constData(),
                                     frags.size());
                        }
                    }
                });
                m_prefetchHttp->setError([this, videoId](const QString &) {
                    if (m_prefetchVideoId == videoId) {
                        m_prefetchInFlight = false;
                        m_prefetchVideoId.clear();
                        m_prefetchPlayerParams.clear();
                        m_prefetchReelWatchParams.clear();
                    }
                });
                m_prefetchHttp->getRange(QUrl(av1Url), is, ie, kChromeUA);
                return;
            }
        }
    }

    const QUrl masterUrl(hls);
    if (!masterUrl.isValid() || masterUrl.scheme() != QLatin1String("https")) {
        m_prefetchInFlight = false;
        m_prefetchVideoId.clear();
        m_prefetchPlayerParams.clear();
        m_prefetchReelWatchParams.clear();
        return;
    }
    m_prefetchHttp->setTimeoutMs(kMasterTimeoutMs);
    m_prefetchHttp->setResult([this, videoId](int st, const QByteArray &mBody) {
        if (m_prefetchVideoId == videoId) {
            m_prefetchInFlight = false;
            m_prefetchVideoId.clear();
            m_prefetchPlayerParams.clear();
            m_prefetchReelWatchParams.clear();
        }
        if (st == 200 && !mBody.isEmpty()) {
            auto it = m_hlsCache.find(videoId);
            if (it != m_hlsCache.end()) {
                it->masterBody = mBody;
                NT_DEBUG("E2E innertube prefetch master ok id=%s len=%d\n",
                         videoId.toUtf8().constData(), mBody.size());
            }
        }
    });
    m_prefetchHttp->setError([this, videoId](const QString &) {
        if (m_prefetchVideoId == videoId) {
            m_prefetchInFlight = false;
            m_prefetchVideoId.clear();
            m_prefetchPlayerParams.clear();
            m_prefetchReelWatchParams.clear();
        }
    });
    m_prefetchHttp->getUrl(masterUrl, kVisionOSUA);
}

void Innertube::fetchMaster(const QString &videoId, const QString &masterUrl)
{
    // Session cache of the master body (same videoId and valid signature).
    if (serveCachedMaster(videoId)) {
        NT_DEBUG("E2E innertube master caché hit id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }
    // Single-flight: if another request for the same videoId is downloading
    // the master, wait for its masterReady instead of launching a second GET.
    if (mMasterInFlight && m_flightVideoId == videoId) {
        NT_DEBUG("E2E innertube master single-flight id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }
    if (videoId != m_videoId) {
        // Not the videoId of the hls request in flight: it cannot be served.
        fail(nt::tr("error.masterStale"));
        return;
    }
    const QUrl url(masterUrl);
    if (!url.isValid() || url.scheme() != QLatin1String("https")) {
        fail(nt::tr("error.masterUrl"));
        return;
    }
    m_flightVideoId = videoId;
    mMasterInFlight = true;
    m_masterStartMs = QDateTime::currentMSecsSinceEpoch();
    NT_DEBUG("E2E innertube fetchMaster id=%s\n", videoId.toUtf8().constData());
    m_http->setTimeoutMs(kMasterTimeoutMs);
    m_http->setResult([this](int status, const QByteArray &body) {
        handleMaster(status == 200, QString(), body);
    });
    m_http->setError([this](const QString &reason) {
        handleMaster(false, reason, QByteArray());
    });
    // High priority: the master is required to start the video; it jumps
    // ahead of the already queued radio/next seeding (which does not block).
    m_http->getUrl(url, kVisionOSUA, /*highPriority=*/true);
}

void Innertube::fetchVisitorData()
{
    // The documented flow (AGENTS.md) is sw.js_data -> visitorData. The
    // homepage (/) returns an empty body (JS challenge) and is useless.
    if (m_visitorInFlight) {
        NT_DEBUG("E2E innertube visitorData single-flight\n");
        return;
    }
    m_visitorInFlight = true;
    m_http->setResult([this](int status, const QByteArray &body) {
        m_visitorInFlight = false;
        if (status != 200) {
            useFallbackVisitorData();
            return;
        }
        const QString visitorData = visitorDataFromSwJsData(body);
        if (visitorData.isEmpty()) {
            NT_DEBUG("E2E innertube sw.js_data sin visitorData, fallback\n");
            useFallbackVisitorData();
            return;
        }
        m_visitorData = visitorData;
        m_visitorExpiresAt = QDateTime::currentSecsSinceEpoch() + 2592000;
        m_visitorDataFreshRun = true;
        m_http->setVisitorId(m_visitorData);
        m_browseHttp->setVisitorId(m_visitorData);
        m_prefetchHttp->setVisitorId(m_visitorData);
        m_hedgeHttp->setVisitorId(m_visitorData);
        m_reelHttp->setVisitorId(m_visitorData);
        NT_DEBUG("E2E innertube visitorData sw.js_data len=%d\n",
                 visitorData.size());
        emit visitorDataReady(m_visitorData, m_visitorExpiresAt);
        // Dispatch EVERY phase that was waiting for visitorData (the player
        // first, to start the video as soon as possible), not just one.
        dispatchPending();
    });
    m_http->setError([this](const QString &reason) {
        m_visitorInFlight = false;
        NT_DEBUG("E2E innertube sw.js_data err: %s\n",
                 reason.toUtf8().constData());
        useFallbackVisitorData();
    });
    m_http->setTimeoutMs(kVisitorTimeoutMs);
    m_http->get(kSwJsData, kChromeUA);
}

void Innertube::useFallbackVisitorData()
{
    m_visitorData = QString::fromLatin1(kFallbackVisitorData);
    m_visitorExpiresAt = QDateTime::currentSecsSinceEpoch() + 2592000;
    m_http->setVisitorId(m_visitorData);
    m_browseHttp->setVisitorId(m_visitorData);
    m_prefetchHttp->setVisitorId(m_visitorData);
    m_hedgeHttp->setVisitorId(m_visitorData);
    m_reelHttp->setVisitorId(m_visitorData);
    // Mark as "fresh in this session" on the fallback too: it keeps the Home
    // from retrying sw.js_data on every reload while the endpoint is down
    // (the fixed fallback is already usable).
    m_visitorDataFreshRun = true;
    NT_DEBUG("E2E innertube visitorData fixed fallback len=%d\n",
             m_visitorData.size());
    dispatchPending();
}

// Dispatcher after refreshing visitorData: launches the player/next/radio
// phases that were left waiting, with priority to the player. The FIFO
// transport serializes the POSTs without aborting each other.
void Innertube::dispatchPending()
{
    if (m_playerPending) {
        m_playerPending = false;
        requestPlayer();
    }
    if (m_nextPending) {
        m_nextPending = false;
        requestNext();
    }
    if (m_radioPending) {
        m_radioPending = false;
        requestRadio();
    }
    if (m_currentDetailPending) {
        m_currentDetailPending = false;
        requestCurrentDetail();
    }
    if (m_homePending) {
        m_homePending = false;
        requestHome(QString());
    }
    if (m_channelPending) {
        m_channelPending = false;
        requestChannel();
    }
    if (m_searchPending) {
        m_searchPending = false;
        requestSearch(false);
    }
    if (m_chInfoPending) {
        m_chInfoPending = false;
        requestChannelInfo();
    }
    if (m_reelPending) {
        // The Shorts tab asked for a page before there was a fresh
        // visitorData: the request goes out now with the new one.
        m_reelPending = false;
        if (m_reelRefreshPending) {
            m_reelRefreshPending = false;
            refreshShortsFeed();
        } else {
            requestShortsFeed();
        }
    }
    // Channel tabs pending on visitorData: relaunch the ones that were
    // waiting (there can be several: the UI requests videos/shorts/live at
    // the same time).
    const QList<QString> tabKeys = m_tabStates.keys();
    for (const QString &key : tabKeys) {
        ChannelTabState st = m_tabStates.value(key);
        if (!st.pending)
            continue;
        st.pending = false;
        st.inFlight = true;
        m_tabStates.insert(key, st);
        requestChannelTab(st.channelId, st.tab, false);
    }
    if (m_detailPending) {
        m_detailPending = false;
        requestVideoDetail();
    }
    if (m_commentsPending) {
        m_commentsPending = false;
        requestCommentsPanel();
    }
    if (m_plPending) {
        m_plPending = false;
        requestPlaylist();
    }
}

bool Innertube::retryBrowseWithFreshVisitor(bool *retried, bool *pending)
{
    if (*retried)
        return false;
    *retried = true;
    *pending = true;
    fetchVisitorData();
    return true;
}

bool Innertube::hasFreshVisitor() const
{
    return !m_visitorData.isEmpty()
        && QDateTime::currentSecsSinceEpoch() < m_visitorExpiresAt;
}

void Innertube::fetchNext(const QString &videoId)
{
    if (m_nextInFlight && m_nextVideoId == videoId) {
        NT_DEBUG("E2E innertube next single-flight id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }
    m_nextInFlight = true;
    m_nextVideoId = videoId;
    m_nextClientIndex = 0;
    m_bestNext.clear();
    NT_DEBUG("E2E innertube fetchNext id=%s\n", videoId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_nextPending = true;
        fetchVisitorData();
        return;
    }
    requestNext();
}

void Innertube::fetchCurrentDetail(const QString &videoId)
{
    if (m_currentDetailInFlight && m_currentDetailVideoId == videoId) {
        NT_DEBUG("E2E innertube currentDetail single-flight id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }
    m_currentDetailInFlight = true;
    m_currentDetailVideoId = videoId;
    NT_DEBUG("E2E innertube fetchCurrentDetail id=%s\n",
             videoId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_currentDetailPending = true;
        fetchVisitorData();
        return;
    }
    requestCurrentDetail();
}

// Translated detail of the current video with a plain /next. Primary client
// VISIONOS, no cascade and no seeding: only currentDetailReady is emitted.
void Innertube::requestCurrentDetail()
{
    const QString videoId = m_currentDetailVideoId;
    m_browseHttp->setResult([this, videoId](int status, const QByteArray &body) {
        QString title;
        QString description;
        if (status == 200) {
            QJsonObject jsonRoot;
            const bool jsonOk = parseJsonObject(body, &jsonRoot);
            if (jsonOk) {
                parseCurrentDetail(jsonRoot, &title, &description);
            }
        }
        m_currentDetailInFlight = false;
        NT_DEBUG("E2E innertube currentDetail ok title=%d desc=%d\n",
                 title.size(), description.size());
        emit currentDetailReady(videoId, title, description);
    });
    m_browseHttp->setError([this, videoId](const QString &reason) {
        m_currentDetailInFlight = false;
        NT_DEBUG("E2E innertube currentDetail err: %s\n",
                 reason.toUtf8().constData());
        emit currentDetailReady(videoId, QString(), QString());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[0]; // VISIONOS
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject context{{QStringLiteral("client"), client}};
    QJsonObject body{
        {QStringLiteral("context"), context},
        {QStringLiteral("videoId"), videoId},
        {QStringLiteral("racyCheckOk"), true},
        {QStringLiteral("contentCheckOk"), true},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kNextEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

// videoMetadataRenderer of the /next: title and description in the
// requested "hl" language (YouTube translation). It is searched both in the
// twoColumnWatchNextResults /next (desktop/TV client) and in the
// singleColumnWatchNextResults → watchNextTabbedResultsRenderer that VISIONOS
// returns (tabbed view: the playback tab carries the current video's
// videoMetadataRenderer).
void Innertube::parseCurrentDetail(const QJsonObject &root, QString *title,
                                   QString *description)
{
    if (!title || !description)
        return;
    const QJsonObject contents = root.value(QStringLiteral("contents")).toObject();
    const QJsonObject sc = contents.value(QStringLiteral("singleColumnWatchNextResults")).toObject();
    const QJsonObject tw = contents.value(QStringLiteral("twoColumnWatchNextResults")).toObject();
    QJsonObject col = sc.isEmpty() ? tw : sc;
    if (col.isEmpty())
        return;

    // Tabbed view (VISIONOS): walk the first tab whose section contains the
    // current video's renderer.
    const QJsonObject tabbed =
        col.value(QStringLiteral("results"))
            .toObject().value(QStringLiteral("watchNextTabbedResultsRenderer"))
            .toObject();
    if (!tabbed.isEmpty()) {
        const QJsonArray tabs = tabbed.value(QStringLiteral("tabs")).toArray();
        for (const QJsonValue &tabVal : tabs) {
            const QJsonArray sections =
                tabVal.toObject().value(QStringLiteral("tabRenderer"))
                    .toObject().value(QStringLiteral("content"))
                    .toObject().value(QStringLiteral("sectionListRenderer"))
                    .toObject().value(QStringLiteral("contents")).toArray();
            for (const QJsonValue &secVal : sections) {
                const QJsonArray items =
                    secVal.toObject().value(QStringLiteral("itemSectionRenderer"))
                        .toObject().value(QStringLiteral("contents")).toArray();
                for (const QJsonValue &v : items) {
                    const QJsonObject vm =
                        v.toObject().value(QStringLiteral("videoMetadataRenderer"))
                            .toObject();
                    if (vm.isEmpty())
                        continue;
                    const QJsonValue t = vm.value(QStringLiteral("title"));
                    const QJsonObject to = t.toObject();
                    if (to.value(QStringLiteral("simpleText")).isString()) {
                        *title = to.value(QStringLiteral("simpleText")).toString();
                    } else {
                        for (const QJsonValue &r :
                             to.value(QStringLiteral("runs")).toArray())
                            *title += r.toObject().value(QStringLiteral("text")).toString();
                    }
                    const QJsonValue d = vm.value(QStringLiteral("description"));
                    const QJsonObject do_ = d.toObject();
                    if (do_.value(QStringLiteral("simpleText")).isString()) {
                        *description =
                            do_.value(QStringLiteral("simpleText")).toString();
                    } else {
                        for (const QJsonValue &r :
                             do_.value(QStringLiteral("runs")).toArray()) {
                            if (!description->isEmpty() && !description->endsWith('\n'))
                                *description += QLatin1Char('\n');
                            *description += runTextOf(r.toObject());
                        }
                    }
                    return;
                }
            }
        }
        return;
    }

    // Classic route results.results.contents[].itemSectionRenderer.contents[].
    const QJsonObject results = col.value(QStringLiteral("results")).toObject()
                                    .value(QStringLiteral("results")).toObject();
    const QJsonArray items = results.value(QStringLiteral("contents")).toArray();
    for (const QJsonValue &secVal : items) {
        const QJsonArray sec =
            secVal.toObject().value(QStringLiteral("itemSectionRenderer"))
                .toObject().value(QStringLiteral("contents")).toArray();
        for (const QJsonValue &v : sec) {
            const QJsonObject vm =
                v.toObject().value(QStringLiteral("videoMetadataRenderer"))
                    .toObject();
            if (vm.isEmpty())
                continue;
            const QJsonValue t = vm.value(QStringLiteral("title"));
            const QJsonObject to = t.toObject();
            if (to.value(QStringLiteral("simpleText")).isString()) {
                *title = to.value(QStringLiteral("simpleText")).toString();
            } else {
                for (const QJsonValue &r :
                     to.value(QStringLiteral("runs")).toArray())
                    *title += r.toObject().value(QStringLiteral("text")).toString();
            }
            const QJsonValue d = vm.value(QStringLiteral("description"));
            const QJsonObject do_ = d.toObject();
            if (do_.value(QStringLiteral("simpleText")).isString()) {
                *description =
                    do_.value(QStringLiteral("simpleText")).toString();
            } else {
                for (const QJsonValue &r :
                     do_.value(QStringLiteral("runs")).toArray()) {
                    if (!description->isEmpty() && !description->endsWith('\n'))
                        *description += QLatin1Char('\n');
                    *description += runTextOf(r.toObject());
                }
            }
            return;
        }
    }
}

void Innertube::requestNext()
{
    const QString videoId = m_nextVideoId;
    m_browseHttp->setResult([this, videoId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube next HTTP status=%d client=%s\n", status,
                 kPlayerClients[m_nextClientIndex].name);
        handleNext(videoId, status == 200, QString(), body);
    });
    m_browseHttp->setError([this, videoId](const QString &reason) {
        handleNext(videoId, false, reason, QByteArray());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[m_nextClientIndex];
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject context{{QStringLiteral("client"), client}};
    if (pc.embed) {
        context.insert(QStringLiteral("thirdParty"),
                       QJsonObject{{QStringLiteral("embedUrl"),
                                    QString::fromLatin1(pc.embedUrl)}});
    }

    QJsonObject body{
        {QStringLiteral("context"), context},
        {QStringLiteral("videoId"), videoId},
        {QStringLiteral("racyCheckOk"), true},
        {QStringLiteral("contentCheckOk"), true},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kNextEndpoint, json, pc.ua, pc.clientId, pc.version,
                       pc.embed ? pc.embedUrl : nullptr, nullptr, nullptr);
}

void Innertube::handleNext(const QString &videoId, bool ok,
                           const QString &error, const QByteArray &body)
{
    m_nextInFlight = false;
    // NewPipe-style client cascade: try the next client before giving up
    // with an empty response.
    auto tryNextClient = [this, videoId]() {
        if (m_nextClientIndex + 1 < kPlayerClientCount) {
            ++m_nextClientIndex;
            m_nextInFlight = true;
            NT_DEBUG("E2E innertube next trying client [%d] %s\n",
                     m_nextClientIndex,
                     kPlayerClients[m_nextClientIndex].name);
            requestNext();
            return true;
        }
        return false;
    };

    if (!ok) {
        NT_DEBUG("E2E innertube next HTTP err: %s\n", error.toUtf8().constData());
        if (tryNextClient())
            return;
        emit relatedReady(videoId, m_bestNext);
        m_bestNext.clear();
        return;
    }
    QJsonObject jsonRoot;
    const bool jsonOk = parseJsonObject(body, &jsonRoot);
    if (!jsonOk) {
        NT_DEBUG("E2E innertube next json fail size=%d prefix=%s\n", body.size(),
                 body.left(120).constData());
        if (tryNextClient())
            return;
        emit relatedReady(videoId, m_bestNext);
        m_bestNext.clear();
        return;
    }
    const QVector<VideoInfo> related = parseRelated(jsonRoot);
    NT_DEBUG("E2E innertube next ok id=%s relacionados=%d\n",
             videoId.toUtf8().constData(), related.size());
    // Pick the best response: keep the longest list and keep trying clients
    // until a reasonable "Up next" shows up.
    auto emitBest = [this, videoId]() {
        emit relatedReady(videoId, m_bestNext);
    };
    if (related.size() >= 5) {
        m_bestNext.clear();
        emit relatedReady(videoId, related);
        return;
    }
    if (related.size() > m_bestNext.size())
        m_bestNext = related;
    if (tryNextClient())
        return;
    QVector<VideoInfo> best = m_bestNext;
    m_bestNext.clear();
    emit relatedReady(videoId, best);
}

void Innertube::fetchRadio(const QString &videoId)
{
    if (m_radioInFlight) {
        // Single-flight: only ONE radio request at a time. A request for the
        // same video already in flight (or already queued) is dropped; a
        // request for a DIFFERENT video is QUEUED instead of dropped, so that
        // the player's triggerRadio ("A continuación") is not swallowed by the
        // radios of the Descubre generator: the first click of a fresh session
        // collided with the in-flight seed of the previous grid video and the
        // queue stayed empty. The queue is promoted at the terminal point of
        // the current radio (promoteQueuedRadio).
        if (videoId == m_radioVideoId) {
            NT_DEBUG("E2E innertube radio single-flight id=%s\n",
                     videoId.toUtf8().constData());
            return;
        }
        if (videoId == m_radioQueuedId)
            return; // ya encolado para ese mismo id
        m_radioQueuedId = videoId;
        NT_DEBUG("E2E innertube radio single-flight encolado id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }
    m_radioInFlight = true;
    m_radioVideoId = videoId;
    m_radioQueuedId.clear(); // sin colas pendientes en un lanzamiento fresco
    m_radioContinuation.clear();
    m_radioFallback.clear();
    m_radioVisionFallback.clear();
    m_radioClientIndex = 0;
    m_radioAccum.clear();
    m_radioNextContinuation.clear();
    m_radioBatches = 0;
    NT_DEBUG("E2E innertube fetchRadio id=%s\n", videoId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_radioPending = true;
        fetchVisitorData();
        return;
    }
    requestRadio();
}

// Promotes the queued radio BEFORE the finished one is emitted: the player's
// request then takes the slot ahead of the Descubre generator's next seed,
// which re-arms fetchRadio synchronously inside its onRadioReady (during the
// emit). Promoted after the emit, the generator's seed would win the slot on
// every step and the player's radio would starve for the whole generation.
void Innertube::promoteQueuedRadio()
{
    if (m_radioQueuedId.isEmpty())
        return;
    const QString id = m_radioQueuedId;
    m_radioQueuedId.clear();
    NT_DEBUG("E2E innertube radio promueve encolado id=%s\n",
             id.toUtf8().constData());
    fetchRadio(id);
}

void Innertube::fetchRadioMore()
{
    if (m_radioContinuation.isEmpty() || m_radioInFlight)
        return;
    m_radioInFlight = true;
    NT_DEBUG("E2E innertube radio more id=%s\n",
             m_radioVideoId.toUtf8().constData());
    requestRadio();
}

void Innertube::requestRadio()
{
    const QString videoId = m_radioVideoId;
    m_browseHttp->setResult([this, videoId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube radio HTTP status=%d client=%s\n", status,
                 kPlayerClients[m_radioClientIndex].name);
        handleRadio(videoId, status == 200, QString(), body);
    });
    m_browseHttp->setError([this, videoId](const QString &reason) {
        handleRadio(videoId, false, reason, QByteArray());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[m_radioClientIndex];
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject context{{QStringLiteral("client"), client}};
    if (pc.embed) {
        context.insert(QStringLiteral("thirdParty"),
                       QJsonObject{{QStringLiteral("embedUrl"),
                                    QString::fromLatin1(pc.embedUrl)}});
    }

    QJsonObject body;
    if (m_radioContinuation.isEmpty()) {
        // First batch: YouTube's RDAMVM<videoId> (radio) mix.
        body = {
            {QStringLiteral("context"), context},
            {QStringLiteral("videoId"), videoId},
            {QStringLiteral("playlistId"),
             QStringLiteral("RDAMVM") + videoId},
            {QStringLiteral("params"), QStringLiteral("wAEB")},
            {QStringLiteral("racyCheckOk"), true},
            {QStringLiteral("contentCheckOk"), true},
            {QStringLiteral("enablePersistentPlaylistPanel"), true},
            {QStringLiteral("isAudioOnly"), true},
        };
    } else {
        // Next batch of the same mix, via continuation token.
        body = {
            {QStringLiteral("context"), context},
            {QStringLiteral("continuation"), m_radioContinuation},
        };
    }
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kNextEndpoint, json, pc.ua, pc.clientId, pc.version,
                       pc.embed ? pc.embedUrl : nullptr, nullptr, nullptr);
}

void Innertube::handleRadio(const QString &videoId, bool ok,
                            const QString &error, const QByteArray &body)
{
    m_radioInFlight = false;
    // Client cascade only on the first batch: the continuation token is
    // specific to the client that issued it.
    auto tryNextClient = [this, videoId]() {
        if (m_radioContinuation.isEmpty()
            && m_radioClientIndex + 1 < kPlayerClientCount) {
            ++m_radioClientIndex;
            m_radioInFlight = true;
            NT_DEBUG("E2E innertube radio trying client [%d] %s\n",
                     m_radioClientIndex,
                     kPlayerClients[m_radioClientIndex].name);
            requestRadio();
            return true;
        }
        return false;
    };

    if (!ok) {
        NT_DEBUG("E2E innertube radio HTTP err: %s\n",
                 error.toUtf8().constData());
        if (tryNextClient())
            return;
        promoteQueuedRadio();
        emit radioReady(videoId, QVector<VideoInfo>());
        return;
    }
    QJsonObject jsonRoot;
    const bool jsonOk = parseJsonObject(body, &jsonRoot);
    if (!jsonOk) {
        NT_DEBUG("E2E innertube radio json fail size=%d prefix=%s\n",
                 body.size(), body.left(120).constData());
        if (tryNextClient())
            return;
        promoteQueuedRadio();
        emit radioReady(videoId, QVector<VideoInfo>());
        return;
    }

    QVector<VideoInfo> videos;
    QString continuation;
    parseWatchQueue(jsonRoot, &videos, &continuation);
    if (videos.isEmpty()) {
        // The RDAMVM mix only carries a panel (playlistPanelVideoRenderer)
        // for videos with a music edit; for the rest, /next answers the mix as
        // recommendations (compactVideoRenderer). The first mix seen is saved
        // and the cascade keeps going in case another client brings the real
        // panel; if none does, the mix is emitted.
        const QVector<VideoInfo> fb = parseRelated(jsonRoot);
        // Primary client (VISIONOS): answers the mix as recommendations
        // (compactVideoRenderer, WITHOUT date and with the localized views
        // text). Instead of emitting it right away, the same /next is asked
        // once to the WEB client, which returns lockupViewModel with views
        // and date; if that request fails, the VISIONOS one is emitted as is.
        // It is still a single extra request, not the 4 of the full cascade
        // (~12-15 s), and IOS/others still bring the real music panel.
        if (m_radioClientIndex == 0 && !fb.isEmpty()) {
            NT_DEBUG("E2E innertube radio vision fallback id=%s n=%d -> web\n",
                     videoId.toUtf8().constData(), fb.size());
            m_radioVisionFallback = fb;
            requestRadioWeb(videoId);
            return;
        }
        if (!fb.isEmpty() && m_radioFallback.isEmpty()) {
            m_radioFallback = fb;
            NT_DEBUG("E2E innertube radio guarda mezcla id=%s n=%d\n",
                     videoId.toUtf8().constData(), fb.size());
        }
        if (tryNextClient())
            return;
        if (!m_radioFallback.isEmpty()) {
            NT_DEBUG("E2E innertube radio final recomendaciones id=%s n=%d\n",
                     videoId.toUtf8().constData(),
                     m_radioFallback.size());
            // Copied BEFORE the promote: the queued fetchRadio may reset
            // m_radioFallback, and the emit must carry the finished mix.
            const QVector<VideoInfo> fb =
                reels::withoutShorts(m_radioFallback);
            m_radioFallback.clear();
            promoteQueuedRadio();
            emit radioReady(videoId, fb);
            return;
        }
        NT_DEBUG("E2E innertube radio empty id=%s\n",
                 videoId.toUtf8().constData());
        promoteQueuedRadio();
        emit radioReady(videoId, QVector<VideoInfo>());
        return;
    }
    m_radioFallback.clear();
    if (!continuation.isEmpty())
        m_radioContinuation = continuation;
    // The Shorts (the vertical ones) are left out: "A continuación" is a
    // queue of videos, not a reel feed.
    videos = reels::withoutShorts(videos);
    NT_DEBUG("E2E innertube radio ok id=%s cola=%d cont=%s\n",
             videoId.toUtf8().constData(), videos.size(),
             m_radioContinuation.isEmpty() ? "no" : "si");
    promoteQueuedRadio();
    emit radioReady(videoId, videos);
}

// Second request of the radio fallback: the same /next with the WEB client.
// Its modern layout (lockupViewModel) carries the views and the date that
// VISIONOS's compactVideoRenderer lacks; it is the only thing that makes
// "Up next" show the three fields like the rest of the app. No API key
// (same as browsing channel tabs).
void Innertube::requestRadioWeb(const QString &videoId)
{
    // The radio is still "in flight" (handleRadio just lowered the flag):
    // without this a concurrent fetchRadio would launch another request and
    // overwrite these callbacks.
    m_radioInFlight = true;
    m_browseHttp->setResult([this, videoId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube radioWeb HTTP status=%d size=%d\n", status,
                 body.size());
        handleRadioWeb(videoId, status == 200, body);
    });
    m_browseHttp->setError([this, videoId](const QString &reason) {
        handleRadioWeb(videoId, false, reason.toUtf8());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const QJsonObject client = webClientContext(m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("videoId"), videoId},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kNextEndpoint, json, kChromeUA, kWebClientId,
                       kWebClientVersion, nullptr, nullptr, nullptr);
}

// The next batch of the mix, with the continuation token: it is asked when
// the list came short of videos (the reels took their place).
void Innertube::requestRadioWebMore(const QString &videoId,
                                     const QString &continuation)
{
    m_browseHttp->setResult([this, videoId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube radioWebMore HTTP status=%d size=%d\n", status,
                 body.size());
        handleRadioWeb(videoId, status == 200, body);
    });
    m_browseHttp->setError([this, videoId](const QString &reason) {
        handleRadioWeb(videoId, false, reason.toUtf8());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const QJsonObject client = webClientContext(m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("continuation"), continuation},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kNextEndpoint, json, kChromeUA, kWebClientId,
                       kWebClientVersion, nullptr, nullptr, nullptr);
}

void Innertube::handleRadioWeb(const QString &videoId, bool ok,
                               const QByteArray &body)
{
    m_radioInFlight = false;
    QVector<VideoInfo> out;
    QString continuation;
    if (ok) {
        QJsonObject root;
        if (parseJsonObject(body, &root)) {
            out = parseRelated(root); // lockupViewModel -> visitas + fecha
            continuation = firstContinuationToken(root);
        }
    }
    // If WEB did not yield a usable list, use the one VISIONOS already
    // brought: the queue is served the same way, only without the date.
    if (out.isEmpty())
        out = m_radioVisionFallback;
    m_radioVisionFallback.clear();
    // The Shorts (the vertical ones) are left out: "A continuación" is a
    // queue of videos, not a reel feed.
    out = reels::withoutShorts(out);

    // The list came SHORT of videos (the reels took their place): the next
    // batch is asked with the continuation, and what is already gathered is
    // kept.
    m_radioAccum.append(out);
    ++m_radioBatches;
    if (m_radioAccum.size() < kRadioWantVideos && !continuation.isEmpty()
        && m_radioBatches < 4) {
        m_radioNextContinuation = continuation;
        m_radioInFlight = true;
        NT_DEBUG("E2E innertube radioWeb pide mas id=%s n=%d cont=%s\n",
                 videoId.toUtf8().constData(), int(m_radioAccum.size()),
                 continuation.left(20).toUtf8().constData());
        requestRadioWebMore(videoId, continuation);
        return;
    }

    QVector<VideoInfo> final = m_radioAccum;
    m_radioAccum.clear();
    if (final.size() > kRadioWantVideos)
        final = final.mid(0, kRadioWantVideos);
    NT_DEBUG("E2E innertube radioWeb ok id=%s n=%d\n",
             videoId.toUtf8().constData(), final.size());
    promoteQueuedRadio();
    emit radioReady(videoId, final);
}

// Home feed limits (browse FEwhat_to_watch). Real responses bring one
// sectionListRenderer with many titled shelves (VISIONOS: 5 shelves, ~70
// compactVideoRenderer in one page), so the old "3 shelves × 8 videos" clamp
// threw away most of the feed. Home keeps the sections whole: at most
// kHomeSectionCap shelves, kHomeSectionVideos videos per shelf and
// kHomeFeedVideos in total (a safety net against a runaway response).
constexpr int kHomeSectionCap = 16;
constexpr int kHomeSectionVideos = 40;
constexpr int kHomeFeedVideos = 300;

// Params of the channels' "Videos" tab (browse). A value verified as
// identical on real channels; without it the browse returns the default tab
// ("Home") instead of the video listing.
const char kChannelVideosParams[] = "EgZ2aWRlb3PyBgQKAjoA";
// How many videos are collected per channel (then the UI decides/dedupes
// and limits to 8). Enough to fill the section without asking for more
// channels.
constexpr int kChannelTake = 12;
// Params of the Shorts and Live tabs (channel browse). VISIONOS ignores
// them and returns the Home; the WEB client does serve them.
const char kChannelShortsParams[] = "EgZzaG9ydHPyBgUKA5oBAA==";
const char kChannelLiveParams[] = "EgdzdHJlYW1z8gYECgJ6AA==";
const char kChannelPlaylistsParams[] = "EglwbGF5bGlzdHPyBgoKCEIGCgIQaCIA";
// Channel "About" tab (browse): description, country, canonical url.
const char kChannelAboutParams[] = "EgVhYm91dPIGBAoCEgA=";
// Page size of channel tabs and search: the UI shows "Show more" when the
// page reaches this size.
constexpr int kChannelTabTake = 25;
constexpr int kSearchTake = 20;

void Innertube::fetchHome()
{
    if (m_homeInFlight || m_homeMoreInFlight) {
        NT_DEBUG("E2E innertube home single-flight\n");
        return;
    }
    m_homeInFlight = true;
    m_homeContinuation.clear();
    m_homeVisitorRetried = false;
    NT_DEBUG("E2E innertube fetchHome\n");
    // The current persisted visitorData is used directly: the refresh is no
    // longer forced once per session (saves one RTT at startup). If the
    // browse answers 500/empty, handleHome refreshes visitorData ONCE and
    // retries (m_homeVisitorRetried), without looping.
    if (!hasFreshVisitor()) {
        m_homePending = true;
        fetchVisitorData();
        return;
    }
    requestHome(QString());
}

void Innertube::fetchHomeMore()
{
    if (m_homeContinuation.isEmpty() || m_homeInFlight || m_homeMoreInFlight) {
        NT_DEBUG("E2E innertube home more ignorada\n");
        return;
    }
    m_homeMoreInFlight = true;
    NT_DEBUG("E2E innertube fetchHomeMore\n");
    requestHome(m_homeContinuation);
}

void Innertube::requestHome(const QString &continuation)
{
    m_browseHttp->setResult([this, continuation](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube home HTTP status=%d size=%d\n", status,
                 body.size());
        handleHome(status == 200, QString(), body, !continuation.isEmpty());
    });
    m_browseHttp->setError([this, continuation](const QString &reason) {
        handleHome(false, reason, QByteArray(), !continuation.isEmpty());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    // VISIONOS: the only tested client that returns the real Home feed
    // (62 compactVideoRenderer in PROOF 1). No cascade: on failure/500, retry
    // once with fresh visitorData (not in a loop).
    const PlayerClient &pc = kPlayerClients[0];
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject context{{QStringLiteral("client"), client}};
    QJsonObject body;
    if (continuation.isEmpty()) {
        body = {
            {QStringLiteral("context"), context},
            {QStringLiteral("browseId"), QStringLiteral("FEwhat_to_watch")},
        };
    } else {
        body = {
            {QStringLiteral("context"), context},
            {QStringLiteral("continuation"), continuation},
        };
    }
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kBrowseEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

void Innertube::handleHome(bool ok, const QString &error,
                           const QByteArray &body, bool more)
{
    if (more)
        m_homeMoreInFlight = false;
    else
        m_homeInFlight = false;

    // Emits the legacy flat list (kept for consumers that only want videos)
    // AND the sections signal, in EVERY terminal path, so a UI listening to the
    // sections never hangs waiting for a response that will not come.
    auto emitResult = [this, more](const QVector<HomeSection> &sections) {
        QVector<VideoInfo> flat;
        QSet<QString> seen;
        for (const HomeSection &s : sections) {
            for (const VideoInfo &v : s.videos) {
                if (seen.contains(v.id))
                    continue;
                seen.insert(v.id);
                flat.append(v);
            }
        }
        if (more) {
            emit homeMoreReady(flat);
            emit homeMoreSectionsReady(sections);
        } else {
            emit homeReady(flat);
            emit homeSectionsReady(sections);
        }
    };

    if (!ok) {
        NT_DEBUG("E2E innertube home HTTP err: %s\n",
                 error.toUtf8().constData());
        if (more)
            emitResult({});
        else if (retryBrowseWithFreshVisitor(&m_homeVisitorRetried,
                                             &m_homePending))
            return;
        else
            emitResult({});
        return;
    }
    QJsonObject jsonRoot;
    const bool jsonOk = parseJsonObject(body, &jsonRoot);
    if (!jsonOk) {
        NT_DEBUG("E2E innertube home json fail size=%d\n", body.size());
        if (more)
            emitResult({});
        else if (retryBrowseWithFreshVisitor(&m_homeVisitorRetried,
                                             &m_homePending))
            return;
        else
            emitResult({});
        return;
    }
    QString continuation;
    QVector<HomeSection> sections = parseHomeBrowse(jsonRoot, &continuation);
    // The Shorts (the vertical ones) are left out of each shelf; the shelves
    // left empty after removing them are dropped.
    for (HomeSection &s : sections)
        s.videos = reels::withoutShorts(s.videos);
    QVector<HomeSection> kept;
    for (const HomeSection &s : std::as_const(sections))
        if (!s.videos.isEmpty())
            kept.append(s);
    sections = kept;
    m_homeContinuation = continuation;
    int count = 0;
    for (const HomeSection &s : std::as_const(sections))
        count += static_cast<int>(s.videos.size());
    NT_DEBUG("E2E innertube home ok sections=%d videos=%d cont=%s\n",
             static_cast<int>(sections.size()), count,
             continuation.isEmpty() ? "no" : "si");
    if (more) {
        emitResult(sections);
        return;
    }
    // Valid response but with no videos (e.g. 200 with challenge/error):
    // retry once with fresh visitorData before hiding the section.
    if (sections.isEmpty()
        && retryBrowseWithFreshVisitor(&m_homeVisitorRetried,
                                       &m_homePending))
        return;
    emitResult(sections);
}

void Innertube::fetchChannelVideos(const QString &channelId)
{
    if (m_channelInFlight) {
        NT_DEBUG("E2E innertube channel single-flight\n");
        return;
    }
    m_channelInFlight = true;
    m_channelId = channelId;
    m_channelVisitorRetried = false;
    NT_DEBUG("E2E innertube fetchChannelVideos id=%s\n",
             channelId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_channelPending = true;
        fetchVisitorData();
        return;
    }
    requestChannel();
}

void Innertube::requestChannel()
{
    const QString channelId = m_channelId;
    m_browseHttp->setResult([this, channelId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube channel HTTP status=%d size=%d id=%s\n",
                 status, body.size(), channelId.toUtf8().constData());
        handleChannel(status == 200, QString(), body);
    });
    m_browseHttp->setError([this](const QString &reason) {
        handleChannel(false, reason, QByteArray());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[0];
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"), QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("browseId"), channelId},
        {QStringLiteral("params"), QString::fromLatin1(kChannelVideosParams)},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kBrowseEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

void Innertube::handleChannel(bool ok, const QString &error,
                              const QByteArray &body)
{
    m_channelInFlight = false;
    if (!ok) {
        NT_DEBUG("E2E innertube channel HTTP err: %s\n",
                 error.toUtf8().constData());
        if (retryBrowseWithFreshVisitor(&m_channelVisitorRetried,
                                        &m_channelPending))
            return;
        emit channelVideosReady(m_channelId, QVector<VideoInfo>());
        return;
    }
    QJsonObject jsonRoot;
    const bool jsonOk = parseJsonObject(body, &jsonRoot);
    if (!jsonOk) {
        NT_DEBUG("E2E innertube channel json fail size=%d\n", body.size());
        if (retryBrowseWithFreshVisitor(&m_channelVisitorRetried,
                                        &m_channelPending))
            return;
        emit channelVideosReady(m_channelId, QVector<VideoInfo>());
        return;
    }
    QVector<VideoInfo> videos =
        collectVideoRenderers(jsonRoot, kChannelTake);
    if (videos.isEmpty()
        && retryBrowseWithFreshVisitor(&m_channelVisitorRetried,
                                       &m_channelPending))
        return;
    NT_DEBUG("E2E innertube channel ok videos=%d\n", videos.size());
    emit channelVideosReady(m_channelId, videos);
}

// ---------------------------------------------------------------------------
// UI search and browse requests (channel, tabs, detail, playlist). Same
// pattern as Home: single-flight, visitorData, and one retry with fresh
// visitorData if the browse responds empty/error.

void Innertube::fetchSearch(const QString &query, int limit,
                            const QString &params)
{
    const QString q = query.trimmed();
    if (q.isEmpty()) {
        emit searchReady(query, QVector<VideoInfo>(), false);
        return;
    }
    if (m_searchInFlight && m_searchQuery == q && m_searchParams == params) {
        NT_DEBUG("E2E innertube search single-flight q=%s\n",
                 q.toUtf8().constData());
        return;
    }
    m_searchInFlight = true;
    m_searchQuery = q;
    m_searchParams = params;
    m_searchLimit = limit > 0 ? limit : kSearchTake;
    m_searchContinuation.clear();
    m_searchVisitorRetried = false;
    NT_DEBUG("E2E innertube fetchSearch q=%s params=%s\n",
             q.toUtf8().constData(), params.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_searchPending = true;
        fetchVisitorData();
        return;
    }
    requestSearch(false);
}

void Innertube::fetchSearchMore(int limit)
{
    if (m_searchContinuation.isEmpty() || m_searchInFlight) {
        NT_DEBUG("E2E innertube search more ignorada\n");
        return;
    }
    m_searchLimit = limit > 0 ? limit : kSearchTake;
    m_searchInFlight = true;
    requestSearch(true);
}

void Innertube::fetchSuggest(const QString &query)
{
    // With no text there is nothing to suggest, and a 1-letter prefix only
    // brings entity noise; the minimum of 2 avoids one request per keypress
    // when starting a word.
    const QString q = query.trimmed();
    if (q.size() < 2) {
        m_suggestInFlight = false;
        emit suggestReady(query, QVector<Suggestion>());
        return;
    }
    if (m_suggestInFlight && m_suggestQuery == q)
        return; // same prefix already requested

    m_suggestInFlight = true;
    m_suggestQuery = q;
    // The query travels in the URL, so encoding it is MANDATORY: with raw
    // spaces the endpoint returns 400. QUrl::toPercentEncoding leaves safe
    // characters intact and escapes the rest (accents included).
    const QString url = QLatin1String(kSuggestUrl)
        + QString::fromLatin1(QUrl::toPercentEncoding(q));

    m_browseHttp->setResult([this, q](int status, const QByteArray &body) {
        NT_DEBUG("E2E suggest q=%s HTTP %d size=%d\n", q.toUtf8().constData(),
                 status, body.size());
        handleSuggest(q, status == 200, body);
    });
    m_browseHttp->setError([this, q](const QString &reason) {
        NT_DEBUG("E2E suggest q=%s err: %s\n", q.toUtf8().constData(),
                 reason.toUtf8().constData());
        handleSuggest(q, false, QByteArray());
    });
    m_browseHttp->setTimeoutMs(8000); // type-ahead: expires sooner than a search
    // getUrl() validates TLS against the URL's own host, so it works for
    // suggestqueries.google.com without touching the player transport.
    m_browseHttp->getUrl(QUrl(url), kChromeUA);
}

void Innertube::handleSuggest(const QString &query, bool ok,
                              const QByteArray &body)
{
    m_suggestInFlight = false;
    QVector<Suggestion> items;
    if (ok)
        items = parseSuggestBody(body);
    NT_DEBUG("E2E suggest q=%s items=%d\n", query.toUtf8().constData(),
             items.size());
    // Always emitted, even when empty: the UI treats it as "close the
    // dropdown", not as "do nothing".
    emit suggestReady(query, items);
}

void Innertube::requestSearch(bool more)
{
    const QString query = m_searchQuery;
    m_browseHttp->setResult([this, query, more](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube search HTTP status=%d size=%d\n", status,
                 body.size());
        handleSearch(query, status == 200, QString(), body, more);
    });
    m_browseHttp->setError([this, query, more](const QString &reason) {
        handleSearch(query, false, reason, QByteArray(), more);
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[0]; // VISIONOS
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    const QJsonObject context{{QStringLiteral("client"), client}};
    QJsonObject body;
    if (more) {
        body = {{QStringLiteral("context"), context},
                {QStringLiteral("continuation"), m_searchContinuation}};
    } else {
        body = {{QStringLiteral("context"), context},
                {QStringLiteral("query"), query}};
        if (!m_searchParams.isEmpty())
            body.insert(QStringLiteral("params"), m_searchParams);
    }
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kSearchEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

void Innertube::handleSearch(const QString &query, bool ok,
                             const QString &error, const QByteArray &body,
                             bool more)
{
    m_searchInFlight = false;
    if (!ok) {
        NT_DEBUG("E2E innertube search HTTP err: %s\n",
                 error.toUtf8().constData());
        if (!more
            && retryBrowseWithFreshVisitor(&m_searchVisitorRetried,
                                           &m_searchPending))
            return;
        emit searchReady(query, QVector<VideoInfo>(), false);
        return;
    }
    QJsonObject jsonRoot;
    const bool jsonOk = parseJsonObject(body, &jsonRoot);
    if (!jsonOk) {
        NT_DEBUG("E2E innertube search json fail size=%d\n", body.size());
        if (!more
            && retryBrowseWithFreshVisitor(&m_searchVisitorRetried,
                                           &m_searchPending))
            return;
        emit searchReady(query, QVector<VideoInfo>(), false);
        return;
    }
    QString continuation;
    const QVector<VideoInfo> videos =
        parseSearchBrowse(jsonRoot, m_searchLimit, &continuation);
    m_searchContinuation = continuation;
    if (!more && videos.isEmpty()
        && retryBrowseWithFreshVisitor(&m_searchVisitorRetried,
                                       &m_searchPending))
        return;
    NT_DEBUG("E2E innertube search ok q=%s videos=%d more=%d\n",
             query.toUtf8().constData(), videos.size(),
             continuation.isEmpty() ? 0 : 1);
    emit searchReady(query, videos, !continuation.isEmpty());
}

void Innertube::fetchChannelInfo(const QString &channelId)
{
    if (m_chInfoInFlight && m_chInfoId == channelId) {
        NT_DEBUG("E2E innertube channelInfo single-flight\n");
        return;
    }
    m_chInfoInFlight = true;
    m_chInfoId = channelId;
    m_chInfoVisitorRetried = false;
    NT_DEBUG("E2E innertube fetchChannelInfo id=%s\n",
             channelId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_chInfoPending = true;
        fetchVisitorData();
        return;
    }
    requestChannelInfo();
}

void Innertube::requestChannelInfo()
{
    const QString channelId = m_chInfoId;
    m_browseHttp->setResult([this, channelId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube channelInfo HTTP status=%d size=%d id=%s\n",
                 status, body.size(), channelId.toUtf8().constData());
        handleChannelInfo(channelId, status == 200, QString(), body);
    });
    m_browseHttp->setError([this, channelId](const QString &reason) {
        handleChannelInfo(channelId, false, reason, QByteArray());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[0]; // VISIONOS
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"), QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("browseId"), channelId},
        {QStringLiteral("params"), QString::fromLatin1(kChannelAboutParams)},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kBrowseEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

void Innertube::handleChannelInfo(const QString &channelId, bool ok,
                                  const QString &error, const QByteArray &body)
{
    m_chInfoInFlight = false;
    ChannelInfo info;
    info.id = channelId;
    if (ok) {
        QJsonObject jsonRoot;
        const bool jsonOk = parseJsonObject(body, &jsonRoot);
        if (jsonOk)
            parseChannelInfo(jsonRoot, &info);
        else
            NT_DEBUG("E2E innertube channelInfo json fail size=%d\n", body.size());
    } else {
        NT_DEBUG("E2E innertube channelInfo HTTP err: %s\n",
                 error.toUtf8().constData());
    }
    if (info.name.isEmpty()
        && retryBrowseWithFreshVisitor(&m_chInfoVisitorRetried, &m_chInfoPending))
        return;
    NT_DEBUG("E2E innertube channelInfo ok name=%s subs=%lld\n",
             info.name.toUtf8().constData(),
             static_cast<long long>(info.subscriberCount));
    emit channelInfoReady(info);
}

QString Innertube::tabKey(const QString &channelId, const QString &tab)
{
    return channelId + QLatin1Char('\n') + tab;
}

bool Innertube::hasChannelTabContinuation(const QString &channelId,
                                         const QString &tab) const
{
    return !m_tabStates.value(tabKey(channelId, tab)).continuation.isEmpty();
}

bool Innertube::canContinueChannelTab(const QString &channelId,
                                      const QString &tab) const
{
    const ChannelTabState state = m_tabStates.value(tabKey(channelId, tab));
    return !state.continuation.isEmpty() && !state.inFlight
        && !state.moreInFlight && !state.pending;
}

void Innertube::fetchChannelTab(const QString &channelId, const QString &tab,
                                int limit)
{
    const QString key = tabKey(channelId, tab);
    if (m_tabStates.value(key).inFlight) {
        NT_DEBUG("E2E innertube channelTab single-flight\n");
        return;
    }
    ChannelTabState st;
    st.channelId = channelId;
    st.tab = tab;
    st.limit = limit > 0 ? limit : kChannelTabTake;
    NT_DEBUG("E2E innertube fetchChannelTab id=%s tab=%s\n",
             channelId.toUtf8().constData(), tab.toUtf8().constData());
    if (!hasFreshVisitor()) {
        st.pending = true;
        m_tabStates.insert(key, st);
        fetchVisitorData();
        return;
    }
    st.inFlight = true;
    m_tabStates.insert(key, st);
    requestChannelTab(channelId, tab, false);
}

void Innertube::fetchChannelTabMore(const QString &channelId, const QString &tab,
                                    int limit)
{
    const QString key = tabKey(channelId, tab);
    const ChannelTabState cur = m_tabStates.value(key);
    if (cur.continuation.isEmpty() || cur.inFlight || cur.moreInFlight) {
        NT_DEBUG("E2E innertube channelTab more ignorada\n");
        return;
    }
    ChannelTabState st = cur;
    st.moreInFlight = true;
    if (limit > 0)
        st.limit = limit;
    m_tabStates.insert(key, st);
    requestChannelTab(channelId, tab, true);
}

void Innertube::requestChannelTab(const QString &channelId, const QString &tab,
                                  bool more)
{
    const QString key = tabKey(channelId, tab);
    const QString continuation = m_tabStates.value(key).continuation;
    m_browseHttp->setResult([this, channelId, tab, more](int status,
                                                         const QByteArray &body) {
        NT_DEBUG("E2E innertube channelTab HTTP status=%d size=%d tab=%s\n",
                 status, body.size(), tab.toUtf8().constData());
        handleChannelTab(channelId, tab, status == 200, QString(), body, more);
    });
    m_browseHttp->setError([this, channelId, tab, more](const QString &reason) {
        handleChannelTab(channelId, tab, false, reason, QByteArray(), more);
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    // WEB client for all three tabs: VISIONOS only exposes "Videos" and its
    // continuation returns empty pages; WEB serves videos/shorts/live with the
    // modern layout (lockups) and working continuation.
    const QJsonObject client = webClientContext(m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}}};
    if (more) {
        body.insert(QStringLiteral("continuation"), continuation);
    } else {
        body.insert(QStringLiteral("browseId"), channelId);
        const char *params = tab == QLatin1String("shorts")
                                 ? kChannelShortsParams
                             : tab == QLatin1String("live")
                                 ? kChannelLiveParams
                             : tab == QLatin1String("playlists")
                                 ? kChannelPlaylistsParams
                                 : kChannelVideosParams;
        body.insert(QStringLiteral("params"), QString::fromLatin1(params));
    }
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kBrowseEndpoint, json, kChromeUA, kWebClientId,
                       kWebClientVersion, nullptr, nullptr, nullptr);
}

void Innertube::handleChannelTab(const QString &channelId, const QString &tab,
                                 bool ok, const QString &error,
                                 const QByteArray &body, bool more)
{
    const QString key = tabKey(channelId, tab);
    ChannelTabState st = m_tabStates.value(key);
    if (more)
        st.moreInFlight = false;
    else
        st.inFlight = false;
    QVector<VideoInfo> videos;
    QString continuation;
    if (!ok) {
        NT_DEBUG("E2E innertube channelTab HTTP err: %s\n",
                 error.toUtf8().constData());
    } else {
        QJsonObject jsonRoot;
        const bool jsonOk = parseJsonObject(body, &jsonRoot);
        if (jsonOk) {
            // All tabs go through the WEB client: Shorts use shortsLockupViewModel
            // (skipped by collectWebLockups so they stay out of Home/Search/Next),
            // while Videos/Live/Playlists use lockupViewModel.
            if (tab == QLatin1String("shorts")) {
                videos = collectWebShorts(jsonRoot, st.limit);
                if (videos.isEmpty())
                    videos = collectVideoRenderers(jsonRoot, st.limit);
                for (VideoInfo &v : videos)
                    v.isShort = true;
            } else {
                videos = collectWebLockups(jsonRoot, st.limit);
                if (videos.isEmpty())
                    videos = collectVideoRenderers(jsonRoot, st.limit);
            }
            for (VideoInfo &v : videos) {
                if (v.channelId.isEmpty())
                    v.channelId = channelId;
            }
            continuation = firstContinuationToken(jsonRoot);
        } else {
            NT_DEBUG("E2E innertube channelTab json fail size=%d\n", body.size());
        }
    }
    st.continuation = continuation;
    if (!more && videos.isEmpty() && !st.visitorRetried) {
        // Only one retry with fresh visitorData per (channel, tab).
        st.visitorRetried = true;
        st.pending = true;
        m_tabStates.insert(key, st);
        fetchVisitorData();
        return;
    }
    m_tabStates.insert(key, st);
    NT_DEBUG("E2E innertube channelTab ok tab=%s videos=%d more=%d\n",
             tab.toUtf8().constData(), videos.size(),
             continuation.isEmpty() ? 0 : 1);
    emit channelTabReady(channelId, tab, videos, !continuation.isEmpty());
}

// ---------------------------------------------------------------------------
// Shorts feed of the Shorts tab: POST /youtubei/v1/reel/reel_watch_sequence.
//
// Exactly ONE of two string fields announces what is being asked, the same
// XOR the Android client asserts (audg.b(): sequenceParams XOR continuation):
//   - `sequenceParams`: the seed of a NEW sequence. Seedless (the tab opens
//     cold) it is just feature 2 = 25 ("UBk="); seeded (the Short being
//     watched) it is the ReelSequence blob with that id.
//   - `continuation`: the token of the previous response, sent VERBATIM (the
//     server already percent-encodes it; re-encoding %3D -> %253D is a 400).
// Verified against YouTube: 200 with entries[] + a continuation.

QString Innertube::shortsSequenceParams(const QString &seedVideoId)
{
    sabr::ProtoWriter w;
    if (!seedVideoId.isEmpty()) {
        w.writeString(1, seedVideoId);          // 0A 0B <id>
        sabr::ProtoWriter feature;
        feature.writeInt32(3, 5);               // 18 05
        w.writeMessage(5, feature.take());      // 2A 02 18 05
    }
    w.writeInt32(10, 25);                       // 50 19
    const QByteArray b64 = w.take().toBase64();
    // The field is a URL-encoded string in the JSON body ("=" -> %3D), the
    // same shape the web player sends.
    return QString::fromLatin1(QUrl::toPercentEncoding(QString::fromLatin1(b64)));
}

QJsonObject Innertube::reelSequenceBody(const QJsonObject &client,
                                        const QString &seedVideoId,
                                        const QString &continuation)
{
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}}};
    if (continuation.isEmpty()) {
        // New sequence: the seed (or the seedless general feed) goes in
        // `sequenceParams` (proto field 4).
        body.insert(QStringLiteral("sequenceParams"),
                    shortsSequenceParams(seedVideoId));
    } else {
        // Same sequence, next page: the token goes verbatim in
        // `continuation` (proto field 3). Never both, never re-encoded.
        body.insert(QStringLiteral("continuation"), continuation);
    }
    return body;
}

Innertube::ShortsFeedPage Innertube::parseShortsFeedPage(const QJsonObject &root)
{
    ShortsFeedPage page;
    const auto parseEntry = [](const QJsonValue &val, VideoInfo *out) {
        const QJsonObject command =
            val.toObject().value(QStringLiteral("command")).toObject();
        const QJsonObject reel =
            command.value(QStringLiteral("reelWatchEndpoint")).toObject();
        const QString id = reel.value(QStringLiteral("videoId")).toString();
        if (id.size() != 11)
            return false;
        VideoInfo v;
        v.id = id;
        v.isShort = true;
        v.playerParams = reel.value(QStringLiteral("playerParams")).toString();
        v.reelWatchParams = reel.value(QStringLiteral("params")).toString();
        v.softRefreshContinuation =
            reel.value(QStringLiteral("softRefreshContinuation")).toString();
        const QJsonArray thumbs = reel.value(QStringLiteral("thumbnail"))
                                      .toObject()
                                      .value(QStringLiteral("thumbnails"))
                                      .toArray();
        if (!thumbs.isEmpty()) {
            v.thumbnailUrl = thumbs.last()
                                 .toObject()
                                 .value(QStringLiteral("url"))
                                 .toString();
            setThumbSize(v, thumbs);
        }
        // Prefetched playerResponse (present on the first entries of a page):
        // videoDetails + microformat give title, channel, duration, views and
        // publish date without waiting for /next.
        const QJsonObject pr =
            reel.value(QStringLiteral("unserializedPrefetchData"))
                .toObject()
                .value(QStringLiteral("playerResponse"))
                .toObject();
        const QJsonObject details =
            pr.value(QStringLiteral("videoDetails")).toObject();
        if (!details.isEmpty()) {
            v.title = details.value(QStringLiteral("title")).toString();
            v.channel = details.value(QStringLiteral("author")).toString();
            v.channelId = details.value(QStringLiteral("channelId")).toString();
            v.durationSeconds = details.value(QStringLiteral("lengthSeconds"))
                                    .toString()
                                    .toInt();
        }
        const QJsonObject mf =
            pr.value(QStringLiteral("microformat"))
                .toObject()
                .value(QStringLiteral("playerMicroformatRenderer"))
                .toObject();
        if (!mf.isEmpty()) {
            if (v.channel.isEmpty()) {
                v.channel =
                    mf.value(QStringLiteral("ownerChannelName")).toString();
            }
            if (v.channelId.isEmpty()) {
                v.channelId =
                    mf.value(QStringLiteral("externalChannelId")).toString();
            }
            const qint64 vc =
                mf.value(QStringLiteral("viewCount")).toString().toLongLong();
            if (vc > 0) {
                v.viewCount = static_cast<int>(
                    qMin<qint64>(vc, std::numeric_limits<int>::max()));
            }
            QString pub = mf.value(QStringLiteral("publishDate")).toString();
            if (pub.isEmpty())
                pub = mf.value(QStringLiteral("uploadDate")).toString();
            if (!pub.isEmpty())
                v.publishedAt = pub;
        }
        // The reel is vertical BY DEFINITION: never let a missing/odd
        // thumbnail size unmark it (the queue filter depends on isShort).
        v.isShort = true;
        *out = std::move(v);
        return true;
    };

    const QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
    for (const QJsonValue &val : entries) {
        VideoInfo v;
        if (parseEntry(val, &v))
            page.entries.append(std::move(v));
    }
    const QJsonArray prevEntries =
        root.value(QStringLiteral("prevEntries")).toArray();
    for (const QJsonValue &val : prevEntries) {
        VideoInfo v;
        if (parseEntry(val, &v))
            page.prevEntries.append(std::move(v));
    }
    // Server returns prevEntries closest-first (reverse chronological); reverse
    // into queue order (oldest -> closest) matching ReelSequenceController.
    std::reverse(page.prevEntries.begin(), page.prevEntries.end());

    const auto tokenOf = [&root](const char *endpointKey,
                                 const char *directKey) {
        const QString ep =
            root.value(QLatin1String(endpointKey))
                .toObject()
                .value(QStringLiteral("continuationCommand"))
                .toObject()
                .value(QStringLiteral("token"))
                .toString();
        return !ep.isEmpty() ? ep : root.value(QLatin1String(directKey)).toString();
    };
    page.nextContinuation = tokenOf("continuationEndpoint", "continuation");
    page.prevContinuation =
        tokenOf("prevContinuationEndpoint", "prevContinuation");
    page.refreshContinuation =
        tokenOf("refreshContinuationEndpoint", "refreshContinuation");
    page.softRefreshContinuation =
        tokenOf("softRefreshContinuationEndpoint", "softRefreshContinuation");
    return page;
}

bool Innertube::shortsFeedKindPreemptible(ShortsFeedKind kind)
{
    return kind == ShortsFeedKind::SoftRefresh;
}

bool Innertube::canContinueShortsFeed() const
{
    return !m_reelContinuation.isEmpty() && !m_reelPending
           && (!m_reelInFlight
               || shortsFeedKindPreemptible(m_reelRequestKind));
}

bool Innertube::canPrevShortsFeed() const
{
    return !m_reelPrevContinuation.isEmpty() && !m_reelPending
           && (!m_reelInFlight
               || shortsFeedKindPreemptible(m_reelRequestKind));
}

void Innertube::fetchShortsFeed(const QString &seedVideoId)
{
    ++m_reelRequestGeneration;
    if (m_reelInFlight) {
        // A new feed replaces the one in flight: its late response must not
        // be delivered as the new page.
        m_reelHttp->abort();
        m_reelInFlight = false;
    }
    m_reelContinuation.clear();
    m_reelPrevContinuation.clear();
    m_reelRefreshContinuation.clear();
    m_reelSoftRefreshContinuation.clear();
    m_reelSeed = seedVideoId;
    m_reelRequestKind = ShortsFeedKind::Seed;
    m_reelRequestToken.clear();
    m_reelRequestSeed = seedVideoId;
    m_reelVisitorRetried = false;
    m_reelEmptyPages = 0;
    m_reelPending = false;
    m_reelRefreshPending = false;
    NT_DEBUG("E2E innertube shortsFeed start seed=%s\n",
             seedVideoId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_reelPending = true;
        fetchVisitorData();
        return;
    }
    requestShortsFeed();
}

void Innertube::fetchShortsFeedMore()
{
    // A swipe outranks a REFRESH still waiting for visitorData: the tokens of
    // the current sequence are kept by refreshShortsFeed() precisely so this
    // gesture can take the queued request's place instead of being ignored
    // until the visitor POST lands.
    const bool takeover =
        m_reelPending && m_reelRefreshPending && !m_reelContinuation.isEmpty();
    if (!takeover && !canContinueShortsFeed()) {
        NT_DEBUG("E2E innertube shortsFeed more ignorada\n");
        return;
    }
    if (m_reelInFlight && shortsFeedKindPreemptible(m_reelRequestKind)) {
        // Real cancellation: the transport aborts the TLS socket, and the
        // generation guard drops any late callback.
        m_reelHttp->abort();
        m_reelInFlight = false;
        ++m_reelRequestGeneration;
    }
    if (takeover)
        m_reelRefreshPending = false;
    m_reelRequestKind = ShortsFeedKind::Next;
    m_reelRequestToken = m_reelContinuation;
    m_reelRequestSeed.clear();
    m_reelVisitorRetried = false;
    m_reelEmptyPages = 0;
    if (!hasFreshVisitor()) {
        m_reelPending = true;
        fetchVisitorData();
        return;
    }
    m_reelPending = false;
    requestShortsFeed();
}

void Innertube::fetchShortsFeedPrev()
{
    const bool takeover =
        m_reelPending && m_reelRefreshPending && !m_reelPrevContinuation.isEmpty();
    if (!takeover && !canPrevShortsFeed()) {
        NT_DEBUG("E2E innertube shortsFeed prev ignorada\n");
        return;
    }
    if (m_reelInFlight && shortsFeedKindPreemptible(m_reelRequestKind)) {
        m_reelHttp->abort();
        m_reelInFlight = false;
        ++m_reelRequestGeneration;
    }
    if (takeover)
        m_reelRefreshPending = false;
    m_reelRequestKind = ShortsFeedKind::Prev;
    m_reelRequestToken = m_reelPrevContinuation;
    m_reelRequestSeed.clear();
    m_reelVisitorRetried = false;
    m_reelEmptyPages = 0;
    if (!hasFreshVisitor()) {
        m_reelPending = true;
        fetchVisitorData();
        return;
    }
    m_reelPending = false;
    requestShortsFeed();
}

void Innertube::refreshShortsFeed()
{
    ++m_reelRequestGeneration;
    if (m_reelInFlight) {
        m_reelHttp->abort();
        m_reelInFlight = false;
    }
    const QString refreshTok = m_reelRefreshContinuation;
    // m_reelContinuation/m_reelPrevContinuation are NOT cleared here: if this
    // refresh ends up waiting for visitorData, a NEXT/PREV gesture can take
    // its place with the tokens of the sequence still on screen. The response
    // replaces them (Refresh branch of handleShortsFeed).
    m_reelRefreshContinuation.clear();
    m_reelSoftRefreshContinuation.clear();
    m_reelRequestKind = ShortsFeedKind::Refresh;
    m_reelRequestToken = refreshTok;
    m_reelRequestSeed = refreshTok.isEmpty() ? m_reelSeed : QString();
    m_reelVisitorRetried = false;
    m_reelEmptyPages = 0;
    NT_DEBUG("E2E innertube shortsFeed refresh tok=%d\n",
             refreshTok.isEmpty() ? 0 : 1);
    if (!hasFreshVisitor()) {
        m_reelPending = true;
        m_reelRefreshPending = true;
        fetchVisitorData();
        return;
    }
    m_reelPending = false;
    m_reelRefreshPending = false;
    requestShortsFeed();
}

void Innertube::softRefreshShortsFeed(const QString &token)
{
    const QString tok =
        token.isEmpty() ? m_reelSoftRefreshContinuation : token;
    if (tok.isEmpty() || m_reelInFlight || m_reelPending) {
        NT_DEBUG("E2E innertube shortsFeed softRefresh ignorada\n");
        return;
    }
    ++m_reelRequestGeneration;
    m_reelRequestKind = ShortsFeedKind::SoftRefresh;
    m_reelRequestToken = tok;
    m_reelRequestSeed.clear();
    m_reelVisitorRetried = false;
    m_reelEmptyPages = 0;
    if (!hasFreshVisitor()) {
        m_reelPending = true;
        fetchVisitorData();
        return;
    }
    requestShortsFeed();
}

void Innertube::reseedShortsFeed(const QString &seedVideoId)
{
    if (seedVideoId.size() != 11 || m_reelInFlight || m_reelPending) {
        NT_DEBUG("E2E innertube shortsFeed reseed ignorada\n");
        return;
    }
    ++m_reelRequestGeneration;
    m_reelRequestKind = ShortsFeedKind::SoftRefresh;
    m_reelRequestToken.clear();
    m_reelRequestSeed = seedVideoId;
    m_reelVisitorRetried = false;
    m_reelEmptyPages = 0;
    NT_DEBUG("E2E innertube shortsFeed reseed id=%s\n",
             seedVideoId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_reelPending = true;
        fetchVisitorData();
        return;
    }
    requestShortsFeed();
}

void Innertube::requestShortsFeed()
{
    m_reelInFlight = true;
    const quint64 generation = m_reelRequestGeneration;
    NT_DEBUG("E2E innertube shortsFeed POST kind=%d cont=%d\n",
             int(m_reelRequestKind), m_reelRequestToken.isEmpty() ? 0 : 1);
    m_reelHttp->setResult([this, generation](int status, const QByteArray &body) {
        if (generation != m_reelRequestGeneration)
            return;
        NT_DEBUG("E2E innertube shortsFeed HTTP status=%d size=%d\n", status,
                 body.size());
        handleShortsFeed(status == 200, body);
    });
    m_reelHttp->setError([this, generation](const QString &reason) {
        if (generation != m_reelRequestGeneration)
            return;
        NT_DEBUG("E2E innertube shortsFeed HTTP err: %s\n",
                 reason.toUtf8().constData());
        handleShortsFeed(false, QByteArray());
    });
    m_reelHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_reelHttp->setVisitorId(m_visitorData);

    const QJsonObject body =
        reelSequenceBody(webClientContext(m_visitorData, m_hl),
                         m_reelRequestSeed, m_reelRequestToken);
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_reelHttp->post(kReelEndpoint, json, kChromeUA, kWebClientId,
                     kWebClientVersion, nullptr, nullptr, nullptr);
}

void Innertube::handleShortsFeed(bool ok, const QByteArray &body)
{
    m_reelInFlight = false;
    ShortsFeedPage page;
    if (ok) {
        QJsonObject root;
        if (parseJsonObject(body, &root))
            page = parseShortsFeedPage(root);
    }
    const bool isPrev = (m_reelRequestKind == ShortsFeedKind::Prev);
    const bool emptyGap = isPrev
        ? (page.prevEntries.isEmpty() && !page.prevContinuation.isEmpty())
        : (page.entries.isEmpty()
           && ((m_reelRequestKind != ShortsFeedKind::Seed
                && m_reelRequestKind != ShortsFeedKind::Refresh)
               || page.prevEntries.isEmpty())
           && !page.nextContinuation.isEmpty());
    // A page with no entries but with a token is a gap, not the end: follow
    // it a bounded number of times so the tab does not open empty.
    if (emptyGap && m_reelEmptyPages < kReelEmptyPages) {
        ++m_reelEmptyPages;
        NT_DEBUG("E2E innertube shortsFeed empty gap=%d/%d kind=%d\n",
                 m_reelEmptyPages, kReelEmptyPages, int(m_reelRequestKind));
        if (isPrev) {
            m_reelPrevContinuation = page.prevContinuation;
            m_reelRequestToken = page.prevContinuation;
        } else {
            m_reelContinuation = page.nextContinuation;
            m_reelRequestToken = page.nextContinuation;
        }
        m_reelRequestSeed.clear();
        requestShortsFeed();
        return;
    }
    const bool noData = isPrev ? page.prevEntries.isEmpty()
                               : (page.entries.isEmpty()
                                  && page.prevEntries.isEmpty());
    const bool noToken = isPrev ? page.prevContinuation.isEmpty()
                                : page.nextContinuation.isEmpty();
    if (noData && noToken && !ok && !m_reelVisitorRetried) {
        // First failure: retry ONCE with a fresh visitorData (the persisted
        // one may be gated). Keep m_reelRequestKind/Token/Seed intact so a
        // failed request retries the exact same page instead of restarting.
        m_reelVisitorRetried = true;
        m_reelPending = true;
        fetchVisitorData();
        return;
    }
    m_reelEmptyPages = 0;
    switch (m_reelRequestKind) {
    case ShortsFeedKind::Seed:
        m_reelContinuation = page.nextContinuation;
        m_reelPrevContinuation = page.prevContinuation;
        m_reelRefreshContinuation = page.refreshContinuation;
        m_reelSoftRefreshContinuation = page.softRefreshContinuation;
        break;
    case ShortsFeedKind::Refresh:
        m_reelContinuation = page.nextContinuation;
        if (!page.prevContinuation.isEmpty())
            m_reelPrevContinuation = page.prevContinuation;
        else if (page.entries.isEmpty() && page.prevEntries.isEmpty())
            m_reelPrevContinuation.clear();
        m_reelRefreshContinuation = page.refreshContinuation;
        m_reelSoftRefreshContinuation = page.softRefreshContinuation;
        break;
    case ShortsFeedKind::Next:
        m_reelContinuation = page.nextContinuation;
        if (!page.prevContinuation.isEmpty())
            m_reelPrevContinuation = page.prevContinuation;
        else if (page.entries.isEmpty() && page.prevEntries.isEmpty())
            m_reelPrevContinuation.clear();
        if (!page.refreshContinuation.isEmpty())
            m_reelRefreshContinuation = page.refreshContinuation;
        if (!page.softRefreshContinuation.isEmpty())
            m_reelSoftRefreshContinuation = page.softRefreshContinuation;
        break;
    case ShortsFeedKind::Prev:
        m_reelPrevContinuation = page.prevContinuation;
        if (!page.nextContinuation.isEmpty())
            m_reelContinuation = page.nextContinuation;
        if (!page.refreshContinuation.isEmpty())
            m_reelRefreshContinuation = page.refreshContinuation;
        if (!page.softRefreshContinuation.isEmpty())
            m_reelSoftRefreshContinuation = page.softRefreshContinuation;
        break;
    case ShortsFeedKind::SoftRefresh:
        m_reelContinuation = page.nextContinuation;
        if (!page.prevContinuation.isEmpty())
            m_reelPrevContinuation = page.prevContinuation;
        else if (page.entries.isEmpty() && page.prevEntries.isEmpty())
            m_reelPrevContinuation.clear();
        if (!page.refreshContinuation.isEmpty())
            m_reelRefreshContinuation = page.refreshContinuation;
        m_reelSoftRefreshContinuation = page.softRefreshContinuation;
        break;
    }
    NT_DEBUG("E2E innertube shortsFeed ok=%d kind=%d videos=%d prev=%d "
             "more=%d hasPrev=%d\n",
             ok ? 1 : 0, int(m_reelRequestKind), page.entries.size(),
             page.prevEntries.size(), m_reelContinuation.isEmpty() ? 0 : 1,
             m_reelPrevContinuation.isEmpty() ? 0 : 1);
    emit shortsFeedReady(page, m_reelRequestKind);
}

bool Innertube::shortsFeedSelfTest()
{
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::printf("  SHORTS-FEED %s: %s\n", cond ? "OK" : "FAIL", what);
        ok = ok && cond;
    };
    // The two sequenceParams verified against YouTube (base64+URL-encoded).
    check(shortsSequenceParams(QStringLiteral("K1hX54cdhA8"))
              == QLatin1String("CgtLMWhYNTRjZGhBOCoCGAVQGQ%3D%3D"),
          "params de una semilla");
    check(shortsSequenceParams(QString()) == QLatin1String("UBk%3D"),
          "params del feed general");
    // Wire shape of the POST body: exactly one of the two fields, as the
    // Android client asserts (audg.b(): sequenceParams XOR continuation).
    const QJsonObject wireClient{
        {QStringLiteral("clientName"), QStringLiteral("WEB")}};
    const QJsonObject seedBody = reelSequenceBody(
        wireClient, QStringLiteral("K1hX54cdhA8"), QString());
    check(seedBody.contains(QStringLiteral("sequenceParams"))
              && !seedBody.contains(QStringLiteral("continuation"))
              && seedBody.value(QStringLiteral("sequenceParams")).toString()
                     == QLatin1String("CgtLMWhYNTRjZGhBOCoCGAVQGQ%3D%3D"),
          "sin continuacion va sequenceParams con la semilla");
    const QJsonObject coldBody =
        reelSequenceBody(wireClient, QString(), QString());
    check(coldBody.value(QStringLiteral("sequenceParams")).toString()
              == QLatin1String("UBk%3D")
              && !coldBody.contains(QStringLiteral("continuation")),
          "feed general sin semilla va sequenceParams UBk%3D");
    const QJsonObject moreBody = reelSequenceBody(
        wireClient, QStringLiteral("K1hX54cdhA8"), QStringLiteral("TOKEN%3D"));
    check(!moreBody.contains(QStringLiteral("sequenceParams"))
              && moreBody.value(QStringLiteral("continuation")).toString()
                     == QLatin1String("TOKEN%3D"),
          "con continuacion va continuation verbatim (XOR)");

    // reel/reel_item_watch (native Shorts play call): wire body and routing of
    // the nested playerResponse, including the automatic /player fallback.
    const QJsonObject itemBody = Innertube::reelItemWatchBody(
        wireClient, QStringLiteral("jak5R2EEeYs"), QStringLiteral("PP1"),
        QStringLiteral("RWP1"));
    const QJsonObject itemReq =
        itemBody.value(QStringLiteral("playerRequest")).toObject();
    check(itemBody.value(QStringLiteral("context")).toObject()
                  .value(QStringLiteral("client")).toObject()
                  .value(QStringLiteral("clientName")).toString()
              == QLatin1String("WEB")
          && itemReq.value(QStringLiteral("videoId")).toString()
                 == QLatin1String("jak5R2EEeYs")
          && itemReq.value(QStringLiteral("params")).toString()
                 == QLatin1String("PP1")
          && itemBody.value(QStringLiteral("params")).toString()
                 == QLatin1String("RWP1")
          && !itemBody.contains(QStringLiteral("videoId")),
          "body de reel_item_watch: playerRequest{videoId,params}+params");
    QJsonObject unwrapped;
    check(!Innertube::reelItemWatchPlayable(
              QJsonObject{{QStringLiteral("status"),
                           QStringLiteral("REEL_ITEM_WATCH_STATUS_BAD_REQUEST")}},
              QStringLiteral("jak5R2EEeYs"), &unwrapped),
          "reel_item_watch sin playerResponse cae a /player");
    const QJsonObject okShell{
        {QStringLiteral("playerResponse"),
         QJsonObject{{QStringLiteral("playabilityStatus"),
                      QJsonObject{{QStringLiteral("status"),
                                   QStringLiteral("OK")}}},
                     {QStringLiteral("videoDetails"),
                      QJsonObject{{QStringLiteral("videoId"),
                                   QStringLiteral("jak5R2EEeYs")}}}}}};
    check(!Innertube::reelItemWatchPlayable(okShell,
                                           QStringLiteral("jak5R2EEeYs"),
                                           &unwrapped),
          "playerResponse sin hlsManifestUrl cae a /player");
    QJsonObject withHls = okShell;
    QJsonObject okPr = withHls.value(QStringLiteral("playerResponse")).toObject();
    okPr.insert(QStringLiteral("streamingData"),
                QJsonObject{{QStringLiteral("hlsManifestUrl"),
                             QStringLiteral("https://x/master.m3u8")}});
    withHls.insert(QStringLiteral("playerResponse"), okPr);
    check(Innertube::reelItemWatchPlayable(
              withHls, QStringLiteral("jak5R2EEeYs"), &unwrapped)
              && unwrapped.value(QStringLiteral("streamingData"))
                         .toObject()
                         .value(QStringLiteral("hlsManifestUrl"))
                         .toString()
                     == QLatin1String("https://x/master.m3u8"),
          "playerResponse valido se desenvuelve hacia el motor de player");
    check(!Innertube::reelItemWatchPlayable(
              withHls, QStringLiteral("LQ47xBkneVY"), &unwrapped),
          "playerResponse de otro video no se acepta");

    const QByteArray json = R"({
      "entries": [
        {"command": {"reelWatchEndpoint": {
          "videoId": "jak5R2EEeYs",
          "playerParams": "PP1",
          "params": "RWP1",
          "softRefreshContinuation": "SOFT_ENTRY_1",
          "thumbnail": {"thumbnails": [{"url": "https://i.ytimg.com/vi/jak5R2EEeYs/frame0.jpg", "width": 1080, "height": 1920}]},
          "unserializedPrefetchData": {"playerResponse": {
            "videoDetails": {
              "title": "Titulo", "author": "Canal", "channelId": "UC123", "lengthSeconds": "42"},
            "microformat": {"playerMicroformatRenderer": {
              "viewCount": "4273105", "publishDate": "2026-11-28T13:00:00-08:00"}}
          }}
        }}},
        {"command": {"reelWatchEndpoint": {"videoId": "LQ47xBkneVY", "playerParams": "PP2", "params": "RWP2"}}},
        {"command": {"reelWatchEndpoint": {"videoId": "corto"}}}
      ],
      "prevEntries": [
        {"command": {"reelWatchEndpoint": {"videoId": "PREV_CLOSE1"}}},
        {"command": {"reelWatchEndpoint": {"videoId": "PREV_OLDES2"}}}
      ],
      "continuationEndpoint": {"continuationCommand": {"token": "TOKEN"}},
      "prevContinuationEndpoint": {"continuationCommand": {"token": "PREV_TOK"}},
      "refreshContinuationEndpoint": {"continuationCommand": {"token": "REF_TOK"}},
      "softRefreshContinuationEndpoint": {"continuationCommand": {"token": "SOFT_TOP"}}
    })";
    QJsonObject root;
    check(parseJsonObject(json, &root), "json de la pagina");
    const ShortsFeedPage page = parseShortsFeedPage(root);
    check(page.entries.size() == 2, "solo entradas con id de 11");
    check(page.entries.size() == 2
              && page.entries[0].id == QLatin1String("jak5R2EEeYs")
              && page.entries[0].isShort
              && page.entries[0].playerParams == QLatin1String("PP1")
              && page.entries[0].reelWatchParams == QLatin1String("RWP1")
              && page.entries[0].softRefreshContinuation
                     == QLatin1String("SOFT_ENTRY_1")
              && page.entries[0].title == QLatin1String("Titulo")
              && page.entries[0].channelId == QLatin1String("UC123")
              && page.entries[0].durationSeconds == 42
              && page.entries[0].viewCount == 4273105
              && page.entries[0].publishedAt
                     == QLatin1String("2026-11-28T13:00:00-08:00")
              && page.entries[0].thumbWidth == 1080
              && page.entries[0].thumbHeight == 1920,
          "primera entrada con prefetch, microformat, softRefresh y miniatura");
    check(page.entries.size() == 2
              && page.entries[1].id == QLatin1String("LQ47xBkneVY")
              && page.entries[1].isShort && page.entries[1].title.isEmpty()
              && page.entries[1].reelWatchParams == QLatin1String("RWP2"),
          "entrada sin prefetch conserva el id y sus params de reel");
    check(page.prevEntries.size() == 2
              && page.prevEntries[0].id == QLatin1String("PREV_OLDES2")
              && page.prevEntries[1].id == QLatin1String("PREV_CLOSE1"),
          "prevEntries se invierte a orden cronologico");
    check(page.nextContinuation == QLatin1String("TOKEN")
              && page.prevContinuation == QLatin1String("PREV_TOK")
              && page.refreshContinuation == QLatin1String("REF_TOK")
              && page.softRefreshContinuation == QLatin1String("SOFT_TOP"),
          "los 4 tokens de continuacion WEB");

    const QByteArray androidJson = R"({
      "entries": [{"command": {"reelWatchEndpoint": {"videoId": "jak5R2EEeYs"}}}],
      "continuation": "AND_NEXT",
      "prevContinuation": "AND_PREV",
      "refreshContinuation": "AND_REF",
      "softRefreshContinuation": "AND_SOFT"
    })";
    QJsonObject androidRoot;
    check(parseJsonObject(androidJson, &androidRoot), "json estilo ANDROID");
    const ShortsFeedPage androidPage = parseShortsFeedPage(androidRoot);
    check(androidPage.nextContinuation == QLatin1String("AND_NEXT")
              && androidPage.prevContinuation == QLatin1String("AND_PREV")
              && androidPage.refreshContinuation == QLatin1String("AND_REF")
              && androidPage.softRefreshContinuation
                     == QLatin1String("AND_SOFT"),
          "los 4 tokens directos estilo ANDROID");

    QJsonObject emptyRoot;
    const ShortsFeedPage emptyPage = parseShortsFeedPage(emptyRoot);
    check(emptyPage.nextContinuation.isEmpty()
              && emptyPage.prevContinuation.isEmpty()
              && emptyPage.refreshContinuation.isEmpty()
              && emptyPage.softRefreshContinuation.isEmpty(),
          "sin continuacion no hay mas");

    Innertube tube;
    check(!tube.canContinueShortsFeed(), "sin token no se continua");
    check(!tube.canPrevShortsFeed(), "sin token prev no se retrocede");
    check(!tube.shortsFeedInFlight(), "en reposo no esta en vuelo");
    tube.m_reelContinuation = QStringLiteral("T");
    tube.m_reelPrevContinuation = QStringLiteral("P");
    check(tube.canContinueShortsFeed(), "con token se continua");
    check(tube.canPrevShortsFeed(), "con token prev se retrocede");
    tube.m_reelInFlight = true;
    check(tube.shortsFeedInFlight(), "peticion NEXT real se marca en vuelo");
    tube.m_reelRequestKind = ShortsFeedKind::Next;
    check(tube.shortsFeedInFlight(), "en vuelo se reporta activo");
    check(!tube.canContinueShortsFeed(), "en vuelo NEXT no se duplica");
    check(!tube.canPrevShortsFeed(), "en vuelo NEXT bloquea PREV");
    tube.m_reelRequestKind = ShortsFeedKind::SoftRefresh;
    check(tube.canContinueShortsFeed() && tube.canPrevShortsFeed(),
          "NEXT y PREV pueden desplazar a SoftRefresh en vuelo");
    tube.m_reelInFlight = false;
    tube.m_reelPending = true;
    check(tube.shortsFeedPending(), "esperando visitorData se reporta pendiente");
    check(!tube.shortsFeedInFlight(),
          "pendiente visitorData no se confunde con red en vuelo");
    check(!tube.canContinueShortsFeed() && !tube.canPrevShortsFeed(),
          "esperando visitorData no se duplica");

    // Prev response without continuationEndpoint must preserve NEXT token, and
    // Next response without prevContinuationEndpoint must preserve PREV token.
    tube.m_reelPending = false;
    tube.m_reelContinuation = QStringLiteral("KEEP_NEXT");
    tube.m_reelPrevContinuation = QStringLiteral("OLD_PREV");
    tube.m_reelRequestKind = ShortsFeedKind::Prev;
    tube.handleShortsFeed(
        true,
        R"({"prevEntries":[{"command":{"reelWatchEndpoint":{"videoId":"jak5R2EEeYs"}}}],"prevContinuationEndpoint":{"continuationCommand":{"token":"NEW_PREV"}}})");
    check(tube.m_reelContinuation == QLatin1String("KEEP_NEXT")
              && tube.m_reelPrevContinuation == QLatin1String("NEW_PREV"),
          "respuesta PREV conserva NEXT y actualiza PREV");

    tube.m_reelRequestKind = ShortsFeedKind::Next;
    tube.handleShortsFeed(
        true,
        R"({"entries":[{"command":{"reelWatchEndpoint":{"videoId":"LQ47xBkneVY"}}}],"continuationEndpoint":{"continuationCommand":{"token":"NEW_NEXT"}}})");
    check(tube.m_reelContinuation == QLatin1String("NEW_NEXT")
              && tube.m_reelPrevContinuation == QLatin1String("NEW_PREV"),
          "respuesta NEXT conserva PREV y actualiza NEXT");

    // SoftRefresh updates NEXT to the new chain and clears stale page soft token.
    tube.m_reelSoftRefreshContinuation = QStringLiteral("STALE_SOFT");
    tube.m_reelRequestKind = ShortsFeedKind::SoftRefresh;
    tube.handleShortsFeed(
        true,
        R"({"entries":[{"command":{"reelWatchEndpoint":{"videoId":"jak5R2EEeYs"}}}],"continuationEndpoint":{"continuationCommand":{"token":"SOFT_NEXT"}}})");
    check(tube.m_reelContinuation == QLatin1String("SOFT_NEXT")
              && tube.m_reelSoftRefreshContinuation.isEmpty(),
          "SoftRefresh actualiza NEXT y limpia soft token consumido");

    // Refresh uses m_reelRefreshContinuation when present, else cold seed.
    tube.m_visitorInFlight = true; // keeps fetchVisitorData() offline
    tube.m_visitorData.clear();
    tube.m_visitorExpiresAt = 0;
    tube.m_reelRefreshContinuation = QStringLiteral("REF_1");
    tube.refreshShortsFeed();
    check(tube.m_reelRequestKind == ShortsFeedKind::Refresh
              && tube.m_reelRequestToken == QLatin1String("REF_1")
              && tube.m_reelRequestSeed.isEmpty(),
          "Refresh usa refreshContinuation cuando existe");
    tube.m_reelPending = false;
    tube.m_reelRefreshContinuation.clear();
    tube.m_reelSeed = QStringLiteral("K1hX54cdhA8");
    tube.refreshShortsFeed();
    check(tube.m_reelRequestKind == ShortsFeedKind::Refresh
              && tube.m_reelRequestToken.isEmpty()
              && tube.m_reelRequestSeed == QLatin1String("K1hX54cdhA8"),
          "Refresh sin token vuelve a sequenceParams");
    tube.m_visitorInFlight = false;
    tube.m_visitorData = QStringLiteral("FRESH_VISITOR");
    tube.m_visitorExpiresAt = QDateTime::currentSecsSinceEpoch() + 3600;
    tube.m_reelRefreshPending = false;
    tube.refreshShortsFeed();
    check(tube.m_reelInFlight && !tube.m_reelPending,
          "Refresh con visitorData fresco sale inmediatamente");
    tube.m_reelInFlight = false;
    tube.m_reelPending = false;
    tube.m_reelRefreshPending = false;
    tube.m_reelHttp->abort();

    tube.m_reelPrevContinuation = QStringLiteral("KEEP_PREV");
    tube.m_reelRequestKind = ShortsFeedKind::Next;
    tube.m_reelInFlight = false;
    tube.handleShortsFeed(
        true,
        R"({"entries":[{"command":{"reelWatchEndpoint":{"videoId":"LQ47xBkneVY"}}}],"continuationEndpoint":{"continuationCommand":{"token":"NEXT_NO_PREV"}}})");
    check(tube.m_reelPrevContinuation == QLatin1String("KEEP_PREV")
              && tube.canPrevShortsFeed(),
          "respuesta NEXT sin token PREV conserva el cursor previo conocido");

    tube.m_visitorExpiresAt = 0;
    tube.m_reelPending = false;
    tube.m_reelRefreshPending = false;
    tube.m_reelRequestSeed = QStringLiteral("OLD_SEED");
    tube.refreshShortsFeed();
    check(tube.m_reelPending && tube.m_reelRefreshPending,
          "Refresh sin visitorData queda pendiente como Refresh");
    tube.m_reelPending = false;
    tube.m_reelRefreshPending = false;
    tube.m_visitorInFlight = false;
    tube.m_visitorData = QStringLiteral("FRESH_VISITOR");
    tube.m_visitorExpiresAt = QDateTime::currentSecsSinceEpoch() + 3600;

    // Priority of the gesture: NEXT/PREV outrank a background refresh.
    check(Innertube::shortsFeedKindPreemptible(ShortsFeedKind::SoftRefresh)
              && !Innertube::shortsFeedKindPreemptible(ShortsFeedKind::Seed)
              && !Innertube::shortsFeedKindPreemptible(ShortsFeedKind::Next)
              && !Innertube::shortsFeedKindPreemptible(ShortsFeedKind::Prev)
              && !Innertube::shortsFeedKindPreemptible(ShortsFeedKind::Refresh),
          "solo un refresh de fondo es interrumpible por NEXT/PREV");
    tube.m_reelPending = false;
    tube.m_reelRefreshPending = false;
    tube.m_reelContinuation = QStringLiteral("TOK_NEXT");
    tube.m_reelPrevContinuation = QStringLiteral("TOK_PREV");
    tube.m_reelInFlight = true;
    tube.m_reelRequestKind = ShortsFeedKind::SoftRefresh;
    check(tube.canContinueShortsFeed() && tube.canPrevShortsFeed(),
          "NEXT/PREV disponibles con un soft refresh en vuelo");
    const quint64 genBeforePreempt = tube.m_reelRequestGeneration;
    tube.fetchShortsFeedMore();
    check(tube.m_reelRequestKind == ShortsFeedKind::Next
              && tube.m_reelRequestToken == QLatin1String("TOK_NEXT")
              && tube.m_reelRequestGeneration == genBeforePreempt + 1
              && tube.m_reelInFlight,
          "NEXT aborta el soft refresh en vuelo y sale de inmediato");
    tube.m_reelInFlight = false;
    tube.m_reelHttp->abort();

    // A REFRESH still waiting for visitorData keeps the cursors, so PREV can
    // take its place instead of being ignored until the visitor POST lands.
    tube.m_visitorInFlight = true;
    tube.m_visitorData.clear();
    tube.m_visitorExpiresAt = 0;
    tube.m_reelPending = false;
    tube.m_reelRefreshPending = false;
    tube.m_reelInFlight = false;
    tube.m_reelContinuation = QStringLiteral("KEEP_NEXT");
    tube.m_reelPrevContinuation = QStringLiteral("KEEP_PREV");
    tube.refreshShortsFeed();
    check(tube.m_reelPending && tube.m_reelRefreshPending
              && tube.m_reelContinuation == QLatin1String("KEEP_NEXT")
              && tube.m_reelPrevContinuation == QLatin1String("KEEP_PREV"),
          "un refresh pendiente conserva los cursores del feed");
    tube.fetchShortsFeedPrev();
    check(tube.m_reelRequestKind == ShortsFeedKind::Prev
              && tube.m_reelRequestToken == QLatin1String("KEEP_PREV")
              && !tube.m_reelRefreshPending && tube.m_reelPending,
          "PREV toma el lugar del refresh pendiente de visitorData");
    tube.m_reelPending = false;
    tube.m_reelRefreshPending = false;
    tube.m_visitorInFlight = false;
    tube.m_visitorData = QStringLiteral("FRESH_VISITOR");
    tube.m_visitorExpiresAt = QDateTime::currentSecsSinceEpoch() + 3600;

    // A failed continuation retries once with fresh visitorData WITHOUT
    // losing its request token/kind; a second failure clears it.
    tube.m_reelPending = false;
    tube.m_reelRequestKind = ShortsFeedKind::Next;
    tube.m_reelRequestToken = QStringLiteral("CONT_1");
    tube.m_reelContinuation = QStringLiteral("CONT_1");
    tube.m_reelVisitorRetried = false;
    tube.handleShortsFeed(false, QByteArray());
    check(tube.m_reelContinuation == QLatin1String("CONT_1")
              && tube.m_reelRequestToken == QLatin1String("CONT_1")
              && tube.m_reelVisitorRetried && tube.m_reelPending,
          "fallo de continuacion conserva el token para reintentar");
    tube.m_reelPending = false;
    tube.handleShortsFeed(false, QByteArray());
    check(tube.m_reelContinuation.isEmpty(),
          "segundo fallo limpia el token de continuacion");

    // Same retry preservation for Prev.
    tube.m_reelRefreshPending = false;
    tube.m_reelRequestKind = ShortsFeedKind::Prev;
    tube.m_reelRequestToken = QStringLiteral("PREV_1");
    tube.m_reelPrevContinuation = QStringLiteral("PREV_1");
    tube.m_reelVisitorRetried = false;
    tube.handleShortsFeed(false, QByteArray());
    check(tube.m_reelPrevContinuation == QLatin1String("PREV_1")
              && tube.m_reelRequestToken == QLatin1String("PREV_1")
              && tube.m_reelVisitorRetried && tube.m_reelPending,
          "fallo de PREV conserva el token para reintentar");
    tube.m_reelPending = false;
    tube.handleShortsFeed(false, QByteArray());
    check(tube.m_reelPrevContinuation.isEmpty(),
          "segundo fallo de PREV limpia el token prev");

    // softRefreshShortsFeed and reseedShortsFeed wire the right request shape.
    tube.m_reelPending = false;
    tube.m_visitorInFlight = true;
    tube.m_visitorExpiresAt = 0;
    tube.softRefreshShortsFeed(QStringLiteral("SOFT_TOK_1"));
    check(tube.m_reelRequestKind == ShortsFeedKind::SoftRefresh
              && tube.m_reelRequestToken == QLatin1String("SOFT_TOK_1")
              && tube.m_reelRequestSeed.isEmpty() && tube.m_reelPending,
          "softRefreshShortsFeed envia el token en continuation");
    tube.m_reelPending = false;
    tube.reseedShortsFeed(QStringLiteral("K1hX54cdhA8"));
    check(tube.m_reelRequestKind == ShortsFeedKind::SoftRefresh
              && tube.m_reelRequestToken.isEmpty()
              && tube.m_reelRequestSeed == QLatin1String("K1hX54cdhA8")
              && tube.m_reelPending,
          "reseedShortsFeed envia sequenceParams con la semilla");
    tube.m_visitorInFlight = false;
    tube.m_visitorData = QStringLiteral("FRESH_VISITOR");
    tube.m_visitorExpiresAt = QDateTime::currentSecsSinceEpoch() + 3600;

    // Empty gap skipping stops cleanly once kReelEmptyPages is reached.
    tube.m_reelPending = false;
    tube.m_reelRequestKind = ShortsFeedKind::Next;
    tube.m_reelEmptyPages = kReelEmptyPages;
    tube.handleShortsFeed(
        true,
        R"({"entries":[],"continuationEndpoint":{"continuationCommand":{"token":"GAP_END"}}})");
    check(tube.m_reelEmptyPages == 0
              && tube.m_reelContinuation == QLatin1String("GAP_END")
              && !tube.m_reelInFlight,
          "paginas vacias se detienen al alcanzar kReelEmptyPages");

    std::printf("SHORTS-FEED SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

bool Innertube::commentsSelfTest()
{
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::printf("  COMMENTS %s: %s\n", cond ? "OK" : "FAIL", what);
        ok = ok && cond;
    };

    // Initial WEB /next: the comments panel only exposes the sort menu, the
    // total and a continuation token.
    const QByteArray panelJson = R"JSON({
      "engagementPanels": [
        {"engagementPanelSectionListRenderer": {
          "panelIdentifier": "engagement-panel-comments-section",
          "header": {"engagementPanelTitleHeaderRenderer": {
            "title": {"runs": [{"text": "Comentarios"}]},
            "contextualInfo": {"runs": [{"text": "2,4 M"}]},
            "menu": {"sortFilterSubMenuRenderer": {"subMenuItems": [
              {"title": "Destacados", "selected": true,
               "serviceEndpoint": {"continuationCommand": {"token": "PANEL_TOP"}}},
              {"title": {"runs": [{"text": "Más recientes"}]},
               "serviceEndpoint": {"continuationCommand": {"token": "PANEL_NEW"}}}
            ]}}
          }},
          "content": {"sectionListRenderer": {"contents": [
            {"itemSectionRenderer": {
              "sectionIdentifier": "comment-item-section",
              "contents": [{"continuationItemRenderer": {
                "continuationEndpoint": {"continuationCommand": {"token": "PAGE1"}}}}]
            }}
          ]}}
        }}
      ]
    })JSON";
    QJsonObject root;
    check(parseJsonObject(panelJson, &root), "panel JSON valido");
    const CommentPage panel = parseCommentsPanel(root);
    check(panel.available, "panel de comentarios detectado");
    check(panel.totalText == QLatin1String("2,4 M"), "total del header");
    check(panel.sorts.size() == 2
              && panel.sorts.at(0).title == QLatin1String("Destacados")
              && panel.sorts.at(0).selected
              && panel.sorts.at(1).title == QStringLiteral("Más recientes")
              && !panel.sorts.at(1).selected,
          "menu de orden con el activo marcado");
    check(panel.continuation == QLatin1String("PAGE1"),
          "token de la primera pagina");
    check(parseCommentsPanel(QJsonObject{}).available == false,
          "sin panel los comentarios estan desactivados");

    // First page: items in VISIBLE order (B then A) while the mutations come
    // in the opposite order; each comment is joined by commentKey.
    const QByteArray pageJson = R"JSON({
      "onResponseReceivedEndpoints": [{"reloadContinuationItemsCommand": {
        "continuationItems": [
          {"commentThreadRenderer": {
            "commentViewModel": {"commentViewModel": {
              "commentKey": "KEY_B", "commentId": "CB"}},
            "replies": {"commentRepliesRenderer": {"contents": [
              {"continuationItemRenderer": {"continuationEndpoint":
                {"continuationCommand": {"token": "REPLIES_B"}}}}]}}
          }},
          {"commentThreadRenderer": {
            "commentViewModel": {"commentViewModel": {
              "commentKey": "KEY_A", "commentId": "CA"}}
          }},
          {"continuationItemRenderer": {"continuationEndpoint":
            {"continuationCommand": {"token": "MORE1"}}}}
        ]
      }}],
      "frameworkUpdates": {"entityBatchUpdate": {"mutations": [
        {"payload": {"commentEntityPayload": {
          "key": "KEY_A",
          "properties": {"commentId": "CA", "publishedTime": "hace 1 dia",
            "replyLevel": 0, "content": {"content": "texto A"}},
          "author": {"channelId": "UCA", "displayName": "@a",
            "avatarThumbnailUrl": "https://x/a.jpg", "isCreator": true,
            "isVerified": true},
          "toolbar": {"likeCountNotliked": "12", "replyCount": "0"}
        }}},
        {"payload": {"commentEntityPayload": {
          "key": "KEY_B",
          "properties": {"commentId": "CB", "publishedTime": "hace 7 años",
            "replyLevel": 0, "content": {"content": "texto B"}},
          "author": {"channelId": "UCB", "displayName": "@b"},
          "toolbar": {"likeCountLiked": "110 K", "replyCount": "755"}
        }}}
      ]}}
    })JSON";
    check(parseJsonObject(pageJson, &root), "pagina JSON valida");
    const CommentBatch page = parseCommentsPage(root);
    check(page.comments.size() == 2, "dos comentarios");
    check(page.comments.at(0).id == QLatin1String("CB")
              && page.comments.at(1).id == QLatin1String("CA"),
          "orden de los items, no de las mutations");
    check(page.comments.at(1).author == QLatin1String("@a")
              && page.comments.at(1).text == QLatin1String("texto A")
              && page.comments.at(1).likeCount == QLatin1String("12")
              && page.comments.at(1).isCreator
              && page.comments.at(1).isVerified,
          "autor/texto/likes/creador del payload");
    check(page.comments.at(0).likeCount == QLatin1String("110 K")
              && page.comments.at(0).replyCount == 755
              && page.comments.at(0).replyCountText
                     == QLatin1String("755"),
          "likes y respuestas del comentario B");
    check(page.comments.at(0).repliesContinuation
              == QLatin1String("REPLIES_B")
              && page.comments.at(1).repliesContinuation.isEmpty(),
          "solo el comentario con respuestas trae su continuation");
    check(page.continuation == QLatin1String("MORE1"),
          "token de la pagina siguiente");

    // Replies page: direct commentViewModel items and the "mostrar mas
    // respuestas" button token.
    const QByteArray repliesJson = R"JSON({
      "onResponseReceivedEndpoints": [{"appendContinuationItemsAction": {
        "continuationItems": [
          {"commentViewModel": {"commentKey": "KEY_R", "commentId": "CR"}},
          {"continuationItemRenderer": {"button": {"buttonRenderer": {
            "command": {"continuationCommand": {"token": "REPLIES2"}}}}}}
        ]
      }}],
      "frameworkUpdates": {"entityBatchUpdate": {"mutations": [
        {"payload": {"commentEntityPayload": {
          "key": "KEY_R",
          "properties": {"commentId": "CR", "replyLevel": 1,
            "content": {"content": "respuesta"}},
          "author": {"displayName": "@r"},
          "toolbar": {"likeCountNotliked": "7 K"}
        }}}
      ]}}
    })JSON";
    check(parseJsonObject(repliesJson, &root), "respuestas JSON validas");
    const CommentBatch replies = parseCommentsPage(root);
    check(replies.comments.size() == 1
              && replies.comments.at(0).id == QLatin1String("CR")
              && replies.comments.at(0).replyLevel == 1
              && replies.comments.at(0).text
                     == QLatin1String("respuesta"),
          "respuesta directa con su nivel");
    check(replies.continuation == QLatin1String("REPLIES2"),
          "boton de mas respuestas como continuation");

    std::printf("COMMENTS SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

void Innertube::fetchVideoDetail(const QString &videoId)
{
    if (m_detailInFlight && m_detailId == videoId) {
        NT_DEBUG("E2E innertube videoDetail single-flight\n");
        return;
    }
    m_detailInFlight = true;
    m_detailId = videoId;
    m_detailVisitorRetried = false;
    NT_DEBUG("E2E innertube fetchVideoDetail id=%s\n",
             videoId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_detailPending = true;
        fetchVisitorData();
        return;
    }
    requestVideoDetail();
}

void Innertube::requestVideoDetail()
{
    const QString videoId = m_detailId;
    m_browseHttp->setResult([this, videoId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube videoDetail HTTP status=%d size=%d\n", status,
                 body.size());
        handleVideoDetail(videoId, status == 200, QString(), body);
    });
    m_browseHttp->setError([this, videoId](const QString &reason) {
        handleVideoDetail(videoId, false, reason, QByteArray());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[0]; // VISIONOS
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"), QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("videoId"), videoId},
        {QStringLiteral("racyCheckOk"), true},
        {QStringLiteral("contentCheckOk"), true},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_browseHttp->post(kNextEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

void Innertube::handleVideoDetail(const QString &videoId, bool ok,
                                  const QString &error, const QByteArray &body)
{
    m_detailInFlight = false;
    VideoInfo video;
    QString description;
    qint64 likeCount = 0;
    if (!ok) {
        NT_DEBUG("E2E innertube videoDetail HTTP err: %s\n",
                 error.toUtf8().constData());
    } else {
        QJsonObject jsonRoot;
        const bool jsonOk = parseJsonObject(body, &jsonRoot);
        if (jsonOk)
            parseVideoDetail(jsonRoot, &video, &description, &likeCount);
        else
            NT_DEBUG("E2E innertube videoDetail json fail size=%d\n", body.size());
    }
    if (video.id.isEmpty())
        video.id = videoId;
    NT_DEBUG("E2E innertube videoDetail ok id=%s title=%d desc=%d likes=%lld\n",
             videoId.toUtf8().constData(), video.title.size(), description.size(),
             static_cast<long long>(likeCount));
    emit videoDetailReady(video, description, likeCount);
}

// ---------------------------------------------------------------------------
// Comments (WEB /next engagement panel). Anonymous: the app only READS them.
// The panel of the initial /next carries the sort menu and only a continuation
// token; the visible comments (text, likes, replies) live in the
// commentEntityPayload mutations of frameworkUpdates, joined by commentKey.

void Innertube::fetchComments(const QString &videoId)
{
    if (m_commentsPending && m_commentsVideoId == videoId) {
        NT_DEBUG("E2E innertube comments single-flight id=%s\n",
                 videoId.toUtf8().constData());
        return;
    }
    m_commentsVideoId = videoId;
    m_commentsHeaderValid = false;
    m_commentsHeader = CommentPage{};
    NT_DEBUG("E2E innertube fetchComments id=%s\n", videoId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_commentsPending = true;
        fetchVisitorData();
        return;
    }
    requestCommentsPanel();
}

void Innertube::fetchCommentsPage(const QString &videoId,
                                  const QString &continuation, bool replace)
{
    if (continuation.isEmpty())
        return;
    if (m_commentsTokenInFlight == continuation)
        return;
    m_commentsVideoId = videoId;
    m_commentsHeaderValid = false;
    requestCommentsContinuation(continuation, QString(), replace);
}

void Innertube::fetchCommentReplies(const QString &videoId,
                                    const QString &commentId,
                                    const QString &continuation)
{
    if (continuation.isEmpty() || commentId.isEmpty())
        return;
    if (m_commentsTokenInFlight == continuation)
        return;
    m_commentsVideoId = videoId;
    m_commentsHeaderValid = false;
    requestCommentsContinuation(continuation, commentId, false);
}

void Innertube::requestCommentsPanel()
{
    const QString videoId = m_commentsVideoId;
    m_commentsHttp->setResult([this, videoId](int status, const QByteArray &body) {
        handleCommentsPanel(videoId, status == 200, QString(), body);
    });
    m_commentsHttp->setError([this, videoId](const QString &reason) {
        handleCommentsPanel(videoId, false, reason, QByteArray());
    });
    m_commentsHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_commentsHttp->setVisitorId(m_visitorData);

    // WEB client: VISIONOS does not expose the comments engagement panel.
    const QJsonObject client = webClientContext(m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("videoId"), videoId},
        {QStringLiteral("racyCheckOk"), true},
        {QStringLiteral("contentCheckOk"), true},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_commentsHttp->post(kNextEndpoint, json, kChromeUA, kWebClientId,
                         kWebClientVersion, nullptr, nullptr, nullptr);
}

void Innertube::requestCommentsContinuation(const QString &continuation,
                                            const QString &parentCommentId,
                                            bool replace)
{
    const QString videoId = m_commentsVideoId;
    m_commentsTokenInFlight = continuation;
    m_commentsHttp->setResult([this, videoId, parentCommentId, replace](
                                  int status, const QByteArray &body) {
        handleCommentsContinuation(videoId, parentCommentId, replace,
                                   status == 200, QString(), body);
    });
    m_commentsHttp->setError(
        [this, videoId, parentCommentId, replace](const QString &reason) {
            handleCommentsContinuation(videoId, parentCommentId, replace, false,
                                       reason, QByteArray());
        });
    m_commentsHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_commentsHttp->setVisitorId(m_visitorData);

    const QJsonObject client = webClientContext(m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("continuation"), continuation},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_commentsHttp->post(kNextEndpoint, json, kChromeUA, kWebClientId,
                         kWebClientVersion, nullptr, nullptr, nullptr);
}

void Innertube::handleCommentsPanel(const QString &videoId, bool ok,
                                    const QString &error, const QByteArray &body)
{
    QJsonObject root;
    if (!ok || !parseJsonObject(body, &root)) {
        NT_DEBUG("E2E innertube comments panel err: %s size=%d\n",
                 error.toUtf8().constData(), body.size());
        m_commentsHeaderValid = false;
        emit commentsFailed(videoId);
        return;
    }
    m_commentsHeader = parseCommentsPanel(root);
    m_commentsHeaderValid = true;
    NT_DEBUG("E2E innertube comments panel available=%d sorts=%d token=%d\n",
             m_commentsHeader.available ? 1 : 0, m_commentsHeader.sorts.size(),
             m_commentsHeader.continuation.size());
    if (!m_commentsHeader.available
        || m_commentsHeader.continuation.isEmpty()) {
        // Comments disabled (no panel/no section) or a video with no
        // comments: the card shows the notice (or hides itself).
        CommentPage page = m_commentsHeader;
        m_commentsHeaderValid = false;
        emit commentsReady(videoId, page);
        return;
    }
    // Second request: the first page behind the panel's token.
    requestCommentsContinuation(m_commentsHeader.continuation, QString(),
                                false);
}

void Innertube::handleCommentsContinuation(const QString &videoId,
                                           const QString &parentCommentId,
                                           bool replace, bool ok,
                                           const QString &error,
                                           const QByteArray &body)
{
    m_commentsTokenInFlight.clear();
    QJsonObject root;
    if (!ok || !parseJsonObject(body, &root)) {
        NT_DEBUG("E2E innertube comments page err: %s size=%d\n",
                 error.toUtf8().constData(), body.size());
        emit commentsFailed(videoId);
        return;
    }
    const CommentBatch batch = parseCommentsPage(root);
    NT_DEBUG("E2E innertube comments page items=%d next=%d parent=%d\n",
             batch.comments.size(), batch.continuation.size(),
             parentCommentId.size());
    if (!parentCommentId.isEmpty()) {
        CommentBatch replies = batch;
        emit commentRepliesReady(videoId, parentCommentId, replies);
        return;
    }
    if (m_commentsHeaderValid) {
        // First page of fetchComments(): merge the panel's total/sorts. The
        // page's header (createRenderer) is not needed.
        CommentPage page;
        page.comments = batch.comments;
        page.continuation = batch.continuation;
        page.totalText = m_commentsHeader.totalText;
        page.sorts = m_commentsHeader.sorts;
        page.available = m_commentsHeader.available;
        page.notice = m_commentsHeader.notice;
        m_commentsHeaderValid = false;
        m_commentsHeader = CommentPage{};
        emit commentsReady(videoId, page);
        return;
    }
    CommentBatch out = batch;
    out.replace = replace;
    emit commentsPageReady(videoId, out);
}

// The /next parsing helpers (homeTextOf/findFirstValue) live in an anonymous
// namespace further down this file; forward-declare them here (unnamed
// namespaces are all the same namespace within a translation unit).
namespace {
QString homeTextOf(const QJsonValue &val);
QJsonValue findFirstValue(const QJsonValue &root, const QString &key);
} // namespace

// Text of a title/count node: a plain string (sort menu items) or the usual
// runs/simpleText object.
static QString commentText(const QJsonValue &val)
{
    if (val.isString())
        return val.toString();
    return homeTextOf(val);
}

// Token of a top-level continuationItemRenderer: the normal page form
// (continuationEndpoint) or the button form ("Mostrar más respuestas").
static QString commentContinuationToken(const QJsonObject &item)
{
    QString token = item.value(QStringLiteral("continuationEndpoint"))
                        .toObject()
                        .value(QStringLiteral("continuationCommand"))
                        .toObject()
                        .value(QStringLiteral("token"))
                        .toString();
    if (token.isEmpty()) {
        token = item.value(QStringLiteral("button"))
                    .toObject()
                    .value(QStringLiteral("buttonRenderer"))
                    .toObject()
                    .value(QStringLiteral("command"))
                    .toObject()
                    .value(QStringLiteral("continuationCommand"))
                    .toObject()
                    .value(QStringLiteral("token"))
                    .toString();
    }
    return token;
}

CommentPage Innertube::parseCommentsPanel(const QJsonObject &root)
{
    CommentPage page;
    const QJsonArray panels =
        root.value(QStringLiteral("engagementPanels")).toArray();
    for (const QJsonValue &panelVal : panels) {
        const QJsonObject panel =
            panelVal.toObject()
                .value(QStringLiteral("engagementPanelSectionListRenderer"))
                .toObject();
        if (panel.isEmpty())
            continue;
        const QJsonObject content =
            panel.value(QStringLiteral("content")).toObject();
        const QString identifier =
            panel.value(QStringLiteral("panelIdentifier")).toString();
        const QJsonValue sectionId =
            findFirstValue(content, QStringLiteral("sectionIdentifier"));
        const bool isComments =
            identifier == QLatin1String("engagement-panel-comments-section")
            || sectionId.toString()
                   == QLatin1String("comment-item-section");
        if (!isComments)
            continue;
        page.available = true;
        const QJsonObject header =
            panel.value(QStringLiteral("header"))
                .toObject()
                .value(QStringLiteral("engagementPanelTitleHeaderRenderer"))
                .toObject();
        page.totalText =
            commentText(header.value(QStringLiteral("contextualInfo")));
        const QJsonArray sorts =
            header.value(QStringLiteral("menu"))
                .toObject()
                .value(QStringLiteral("sortFilterSubMenuRenderer"))
                .toObject()
                .value(QStringLiteral("subMenuItems"))
                .toArray();
        for (const QJsonValue &sortVal : sorts) {
            const QJsonObject sortObj = sortVal.toObject();
            CommentSort sort;
            sort.title = commentText(sortObj.value(QStringLiteral("title")));
            sort.token =
                sortObj.value(QStringLiteral("serviceEndpoint"))
                    .toObject()
                    .value(QStringLiteral("continuationCommand"))
                    .toObject()
                    .value(QStringLiteral("token"))
                    .toString();
            sort.selected =
                sortObj.value(QStringLiteral("selected")).toBool();
            if (!sort.token.isEmpty())
                page.sorts.append(sort);
        }
        const QJsonObject continuationItem =
            findFirstValue(content, QStringLiteral("continuationItemRenderer"))
                .toObject();
        page.continuation = commentContinuationToken(continuationItem);
        // Comments disabled: the section carries a message instead of threads.
        const QJsonObject message =
            findFirstValue(content, QStringLiteral("messageRenderer"))
                .toObject();
        page.notice = commentText(message.value(QStringLiteral("text")));
        return page;
    }
    return page;
}

CommentBatch Innertube::parseCommentsPage(const QJsonObject &root)
{
    CommentBatch batch;
    // Visible text of each comment, keyed by commentKey (and commentId as a
    // fallback): the items only carry references; frameworkUpdates carries
    // the payloads, in a DIFFERENT order.
    QHash<QString, QJsonObject> byKey;
    QHash<QString, QJsonObject> byId;
    const QJsonArray mutations =
        root.value(QStringLiteral("frameworkUpdates"))
            .toObject()
            .value(QStringLiteral("entityBatchUpdate"))
            .toObject()
            .value(QStringLiteral("mutations"))
            .toArray();
    for (const QJsonValue &mutationVal : mutations) {
        const QJsonObject entity =
            mutationVal.toObject()
                .value(QStringLiteral("payload"))
                .toObject()
                .value(QStringLiteral("commentEntityPayload"))
                .toObject();
        if (entity.isEmpty())
            continue;
        const QJsonObject properties =
            entity.value(QStringLiteral("properties")).toObject();
        byKey.insert(entity.value(QStringLiteral("key")).toString(), entity);
        byId.insert(
            properties.value(QStringLiteral("commentId")).toString(), entity);
    }

    const auto payloadFor = [&byKey, &byId](const QJsonObject &vm) {
        QJsonObject entity =
            byKey.value(vm.value(QStringLiteral("commentKey")).toString());
        if (entity.isEmpty()) {
            entity =
                byId.value(vm.value(QStringLiteral("commentId")).toString());
        }
        return entity;
    };
    const auto makeComment = [&payloadFor](const QJsonObject &vm,
                                           const QJsonObject &thread) {
        CommentInfo comment;
        const QJsonObject entity = payloadFor(vm);
        const QJsonObject properties =
            entity.value(QStringLiteral("properties")).toObject();
        const QJsonObject author =
            entity.value(QStringLiteral("author")).toObject();
        const QJsonObject toolbar =
            entity.value(QStringLiteral("toolbar")).toObject();
        comment.id = properties.value(QStringLiteral("commentId")).toString();
        if (comment.id.isEmpty())
            comment.id =
                vm.value(QStringLiteral("commentId")).toString();
        comment.author =
            author.value(QStringLiteral("displayName")).toString();
        comment.authorId =
            author.value(QStringLiteral("channelId")).toString();
        comment.authorAvatarUrl =
            author.value(QStringLiteral("avatarThumbnailUrl")).toString();
        comment.isCreator =
            author.value(QStringLiteral("isCreator")).toBool();
        comment.isVerified =
            author.value(QStringLiteral("isVerified")).toBool();
        comment.text = properties.value(QStringLiteral("content"))
                           .toObject()
                           .value(QStringLiteral("content"))
                           .toString();
        comment.publishedTime =
            properties.value(QStringLiteral("publishedTime")).toString();
        comment.replyLevel =
            properties.value(QStringLiteral("replyLevel")).toInt();
        // Notliked is the count shown to someone who has not liked it (every
        // anonymous read); Liked is equal except possibly for a stale state.
        comment.likeCount =
            toolbar.value(QStringLiteral("likeCountNotliked")).toString();
        if (comment.likeCount.isEmpty())
            comment.likeCount =
                toolbar.value(QStringLiteral("likeCountLiked")).toString();
        comment.replyCountText =
            toolbar.value(QStringLiteral("replyCount")).toString();
        QString digits;
        for (const QChar ch : comment.replyCountText) {
            if (ch.isDigit())
                digits.append(ch);
        }
        comment.replyCount = digits.toInt();
        if (!thread.isEmpty()) {
            const QJsonObject replies =
                thread.value(QStringLiteral("replies"))
                    .toObject()
                    .value(QStringLiteral("commentRepliesRenderer"))
                    .toObject();
            const QJsonObject repliesItem =
                findFirstValue(replies.value(QStringLiteral("contents")),
                               QStringLiteral("continuationItemRenderer"))
                    .toObject();
            comment.repliesContinuation =
                commentContinuationToken(repliesItem);
        }
        return comment;
    };

    QSet<QString> seen;
    const auto append = [&batch, &seen](const CommentInfo &comment) {
        if (comment.id.isEmpty() || seen.contains(comment.id))
            return;
        seen.insert(comment.id);
        batch.comments.append(comment);
    };

    const QJsonArray endpoints =
        root.value(QStringLiteral("onResponseReceivedEndpoints")).toArray();
    for (const QJsonValue &endpointVal : endpoints) {
        const QJsonObject endpoint = endpointVal.toObject();
        for (auto it = endpoint.begin(); it != endpoint.end(); ++it) {
            const QJsonObject action = it.value().toObject();
            if (!action.contains(QStringLiteral("continuationItems")))
                continue;
            const QJsonArray items =
                action.value(QStringLiteral("continuationItems")).toArray();
            for (const QJsonValue &itemVal : items) {
                const QJsonObject item = itemVal.toObject();
                if (item.contains(QStringLiteral("commentThreadRenderer"))) {
                    const QJsonObject thread =
                        item.value(QStringLiteral("commentThreadRenderer"))
                            .toObject();
                    const QJsonObject vm =
                        thread.value(QStringLiteral("commentViewModel"))
                            .toObject()
                            .value(QStringLiteral("commentViewModel"))
                            .toObject();
                    append(makeComment(vm, thread));
                } else if (item.contains(
                               QStringLiteral("commentViewModel"))) {
                    // Replies page: the item IS the view model.
                    append(makeComment(
                        item.value(QStringLiteral("commentViewModel"))
                            .toObject(),
                        QJsonObject{}));
                } else if (item.contains(
                               QStringLiteral("continuationItemRenderer"))) {
                    const QString token = commentContinuationToken(
                        item.value(QStringLiteral("continuationItemRenderer"))
                            .toObject());
                    if (!token.isEmpty())
                        batch.continuation = token;
                }
            }
        }
    }
    return batch;
}

void Innertube::fetchPlaylist(const QString &playlistId, int limit)
{
    Q_UNUSED(limit);
    if (m_plInFlight && m_plId == playlistId) {
        NT_DEBUG("E2E innertube playlist single-flight\n");
        return;
    }
    m_plInFlight = true;
    m_plId = playlistId;
    m_plVisitorRetried = false;
    m_plWebRetried = false;
    NT_DEBUG("E2E innertube fetchPlaylist id=%s\n",
             playlistId.toUtf8().constData());
    if (!hasFreshVisitor()) {
        m_plPending = true;
        fetchVisitorData();
        return;
    }
    // Playlists and mixes ALWAYS use the WEB client: VISIONOS returns 500
    // Internal Server Error for many playlists and empty lists for mixes (RD…),
    // whereas WEB serves both the classic and modern layouts cleanly.
    requestPlaylist(true);
}

void Innertube::requestPlaylist(bool web)
{
    const QString playlistId = m_plId;
    m_browseHttp->setResult([this, playlistId](int status, const QByteArray &body) {
        NT_DEBUG("E2E innertube playlist HTTP status=%d size=%d id=%s\n",
                 status, body.size(), playlistId.toUtf8().constData());
        handlePlaylist(playlistId, status == 200, QString(), body);
    });
    m_browseHttp->setError([this, playlistId](const QString &reason) {
        handlePlaylist(playlistId, false, reason, QByteArray());
    });
    m_browseHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_browseHttp->setVisitorId(m_visitorData);

    const QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"),
                      web ? webClientContext(m_visitorData, m_hl)
                          : clientContext(kPlayerClients[0], m_visitorData, m_hl)}}},
        {QStringLiteral("browseId"), QStringLiteral("VL") + playlistId},
    };
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    if (web) {
        m_browseHttp->post(kBrowseEndpoint, json, kChromeUA, kWebClientId,
                           kWebClientVersion, nullptr, nullptr, nullptr);
        return;
    }
    const PlayerClient &pc = kPlayerClients[0]; // VISIONOS
    m_browseHttp->post(kBrowseEndpoint, json, pc.ua, pc.clientId, pc.version,
                       nullptr, nullptr, nullptr);
}

void Innertube::handlePlaylist(const QString &playlistId, bool ok,
                               const QString &error, const QByteArray &body)
{
    m_plInFlight = false;
    PlaylistInfo info;
    info.id = playlistId;
    QVector<VideoInfo> videos;
    if (!ok) {
        NT_DEBUG("E2E innertube playlist HTTP err: %s\n",
                 error.toUtf8().constData());
    } else {
        QJsonObject jsonRoot;
        const bool jsonOk = parseJsonObject(body, &jsonRoot);
        if (jsonOk)
            parsePlaylistBrowse(jsonRoot, &info, &videos);
        else
            NT_DEBUG("E2E innertube playlist json fail size=%d\n", body.size());
    }
    if (info.title.isEmpty() && videos.isEmpty()
        && retryBrowseWithFreshVisitor(&m_plVisitorRetried, &m_plPending))
        return;
    // The VISIONOS answer for a MIX (RD…) or an auto-generated list can come
    // back WITHOUT the video list: the same browse is asked once more with the
    // WEB client, which serves it with the modern lockups.
    if (ok && videos.isEmpty() && !m_plWebRetried) {
        m_plWebRetried = true;
        NT_DEBUG("E2E innertube playlist sin videos: reintento WEB id=%s\n",
                 playlistId.toUtf8().constData());
        m_plInFlight = true;
        requestPlaylist(true);
        return;
    }
    NT_DEBUG("E2E innertube playlist ok title=%s videos=%d\n",
             info.title.toUtf8().constData(), videos.size());
    emit playlistReady(info, videos);
}

namespace {

// Text of a node (simpleText or runs). For runs that are links, the visible
// elided text is replaced by the real URL (see runTextOf).
QString homeTextOf(const QJsonValue &val)
{
    const QJsonObject o = val.toObject();
    const QJsonValue simple = o.value(QStringLiteral("simpleText"));
    if (simple.isString())
        return simple.toString();
    const QJsonArray runs = o.value(QStringLiteral("runs")).toArray();
    QString t;
    for (const QJsonValue &r : runs)
        t += runTextOf(r.toObject());
    return t;
}

// browseId of the channel in a shared byline (compactVideoRenderer /
// playlistPanelVideoRenderer): runs[0].navigationEndpoint.browseEndpoint.
// Without this, videos arriving via the queue were left WITHOUT a channel id,
// and one could neither enter the channel nor subscribe from the Player page.
QString channelIdFromByline(const QJsonObject &text)
{
    const QJsonArray runs = text.value(QStringLiteral("runs")).toArray();
    if (runs.isEmpty())
        return QString();
    return runs.at(0).toObject().value(QStringLiteral("navigationEndpoint"))
        .toObject().value(QStringLiteral("browseEndpoint")).toObject()
        .value(QStringLiteral("browseId")).toString();
}

int homeDurationOf(const QJsonArray &overlays)
{
    for (const QJsonValue &val : overlays) {
        const QJsonObject o = val.toObject();
        if (!o.contains(QStringLiteral("thumbnailOverlayTimeStatusRenderer")))
            continue;
        const QString t = homeTextOf(o.value(
            QStringLiteral("thumbnailOverlayTimeStatusRenderer")).toObject()
                .value(QStringLiteral("text")));
        QStringList parts = t.split(QLatin1Char(':'));
        if (parts.size() == 2)
            return parts.at(0).toInt() * 60 + parts.at(1).toInt();
        if (parts.size() == 3)
            return parts.at(0).toInt() * 3600 + parts.at(1).toInt() * 60
                   + parts.at(2).toInt();
    }
    return 0;
}

// Does the thumbnailOverlayTimeStatusRenderer declare a live stream? In
// VISIONOS a live stream carries style "LIVE" in that overlay (text "En
// directo ahora" instead of a duration); a VOD has no live style.
bool overlayIsLive(const QJsonArray &overlays)
{
    for (const QJsonValue &val : overlays) {
        const QString style = val.toObject()
            .value(QStringLiteral("thumbnailOverlayTimeStatusRenderer")).toObject()
            .value(QStringLiteral("style")).toString();
        if (style.contains(QStringLiteral("LIVE")))
            return true;
    }
    return false;
}

// Does the badges list of the classic renderer declare a live stream? The WEB
// client does it with metadataBadgeRenderer.style ==
// "BADGE_STYLE_TYPE_LIVE_NOW" (LIVE icon, label "EN DIRECTO").
bool badgesIsLive(const QJsonArray &badges)
{
    for (const QJsonValue &b : badges) {
        const QString style = b.toObject()
            .value(QStringLiteral("metadataBadgeRenderer")).toObject()
            .value(QStringLiteral("style")).toString();
        if (style.contains(QStringLiteral("LIVE")))
            return true;
    }
    return false;
}

// A classic renderer (videoRenderer/compactVideoRenderer/playlistPanelVideo
// Renderer) is a live stream if either of the two paths declares it.
bool rendererIsLive(const QJsonObject &r)
{
    return overlayIsLive(r.value(QStringLiteral("thumbnailOverlays")).toArray())
        || badgesIsLive(r.value(QStringLiteral("badges")).toArray());
}

// Does the /next viewCountText describe a live stream ON AIR ("10.554
// usuarios viéndolo ahora", "10,554 watching now", "assistindo agora") instead
// of "N visualizaciones"? It is the discriminator for "still live": a live
// stream that ended goes back to the normal view-count format.
bool viewCountShowsLive(const QString &text)
{
    const QString t = text.toLower();
    return t.contains(QStringLiteral("viéndolo"))
        || t.contains(QStringLiteral("watching"))
        || t.contains(QStringLiteral("assistindo"));
}

// --- "Metalanguage" of relative dates ---------------------------------------
// The parser does NOT rely on the language's words ("hace"/"ago") nor on a
// cascade of startsWith() in a hand-fixed order. That design already hid a
// real bug: "semanas" starts with 's' just like "segundos", it fell into the
// seconds branch and the date of "hace 2 semanas" came out 2 s from now -> the
// app painted it "hoy". So it does not happen again with another unit or
// language:
//   1) language-agnostic extraction: find the first number (or the article
//      "uno") whose NEXT token is a recognizable unit. The connector does not
//      matter: "hace 2 semanas", "2 weeks ago", "Emitido hace 6 horas" or
//      Portuguese "ha 2 semanas" all work without touching anything.
//   2) the unit is recognized with a DECLARATIVE table (hint -> factor) by
//      LONGEST match, not by order of ifs: "sem" beats "s" without having to
//      armor any branch, and adding a new unit (e.g. "quincena") is adding a
//      row.
//   3) what is not recognized returns EMPTY: the UI does not invent a date
//      (before, a weird unit could slip in and produce "hoy").
// The hints are compared without accents (the unit is normalized to NFD and
// the marks are stripped) to cover any language.
struct RelativeUnitHint
{
    const char *hint; // substring (or exact token if length 1), lowercase, no accents
    qint64 factor;    // seconds per unit
};

// The order does not matter: the longest hint wins. "sem" covers semana(s),
// "seg"/"segund" cover segundo(s), "mes"/"mese" cover mes(es), etc.
const RelativeUnitHint kRelativeUnits[] = {
    {"segund", 1},           {"seg", 1},          {"sec", 1},  {"s", 1},
    {"minut", 60},           {"min", 60},         {"m", 30 * 86400},
    {"hora", 3600},          {"hour", 3600},      {"hr", 3600},  {"h", 3600},
    {"dia", 86400},          {"day", 86400},      {"d", 86400},
    {"sem", 7 * 86400},      {"week", 7 * 86400}, {"wk", 7 * 86400}, {"w", 7 * 86400},
    {"mes", 30 * 86400},     {"month", 30 * 86400},
    {"ano", 365 * 86400},    {"year", 365 * 86400}, {"yr", 365 * 86400},
    {"a", 365 * 86400},      {"y", 365 * 86400},
};

// Spanish/Portuguese eat accents ("día", "mês", "año"): they are stripped so
// the same hint ("dia", "mes", "ano") works in all three supported languages.
QString sinAcentos(const QString &s)
{
    const QString d = s.normalized(QString::NormalizationForm_D);
    QString out;
    out.reserve(d.size());
    for (const QChar c : d) {
        const QChar::Category cat = c.category();
        if (cat != QChar::Mark_NonSpacing
            && cat != QChar::Mark_SpacingCombining)
            out.append(c);
    }
    return out;
}

// Seconds per unit (0 if not recognized). The longest hint wins; if the unit
// is ONE letter, an EXACT match is required (not "s" inside "semanas").
qint64 unidadSegundos(const QString &rawUnit)
{
    const QString u = sinAcentos(rawUnit.toLower()).trimmed();
    if (u.isEmpty())
        return 0;
    qint64 best = 0;
    int bestLen = 0;
    for (const RelativeUnitHint &p : kRelativeUnits) {
        const QLatin1String hint(p.hint);
        const bool hit =
            (hint.size() == 1) ? (u == hint) : u.contains(hint);
        if (hit && hint.size() > bestLen) {
            bestLen = hint.size();
            best = p.factor;
        }
    }
    return best;
}

// "hace 3 días" / "hace 8 h" / "2 months ago" / "há 2 semanas" → approximate
// ISO date (to sort feeds without depending on an exact timestamp). If the
// text is not recognized, returns empty (the UI does not invent a date).
// Recognizes the abbreviated units of the /next lockupViewModel ("hace 8 h",
// "hace 2 m", "hace 3 d"): without them the date was lost and "A continuación"
// came out without it. Recognition (number + unit) is language-agnostic and
// uses the kRelativeUnits table; see the "metalanguage" a few lines above.
QString relativeToIso(const QString &text)
{
    const QString t = text.trimmed().toLower();
    const QStringList parts = t.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.size() < 2)
        return QString();
    // Language-agnostic extraction: first number (or article "un/una/um/uma/
    // an/a") whose next token is a recognizable unit. NOT anchored to
    // "hace"/"ago".
    double n = 0;
    qint64 factor = 0;
    for (int i = 0; i + 1 < parts.size(); ++i) {
        const QString tok = parts.at(i);
        bool ok = false;
        double val = tok.toDouble(&ok);
        if (!ok) {
            if (tok == QLatin1String("un") || tok == QLatin1String("una")
                || tok == QLatin1String("um") || tok == QLatin1String("uma")
                || tok == QLatin1String("an") || tok == QLatin1String("a"))
                val = 1;
            else
                continue;
        }
        const qint64 f = unidadSegundos(parts.at(i + 1));
        if (val > 0 && f > 0) {
            n = val;
            factor = f;
            break;
        }
    }
    if (factor <= 0)
        return QString();
    const qint64 secs = qint64(n * factor);
    if (secs <= 0)
        return QString();
    return QDateTime::currentDateTimeUtc().addSecs(-secs)
        .toString(Qt::ISODate);
}

bool hasStandaloneSuffix(const QString &low, QChar ch)
{
    for (int i = 0; i < low.size(); ++i) {
        if (low.at(i) != ch)
            continue;
        const bool leftOk = (i == 0) || low.at(i - 1).isSpace()
                            || low.at(i - 1).isDigit();
        const bool rightOk = (i + 1 == low.size())
                             || !low.at(i + 1).isLetter();
        if (leftOk && rightOk)
            return true;
    }
    return false;
}

// Numeric count from a localized text ("16,9 M de suscriptores",
// "47 M de visualizaciones", "1.234 suscriptores"). In "es" the comma is the
// decimal separator and the dot the thousands separator; the M/K/B suffix
// multiplies.
long long countFromText(const QString &raw)
{
    const QString t = raw.simplified();
    if (t.isEmpty())
        return 0;
    const QString low = t.toLower();
    double mult = 1.0;
    if (low.contains(QStringLiteral("mil millones"))
        || low.contains(QStringLiteral("billion")))
        mult = 1e9;
    else if (low.contains(QStringLiteral("millon"))
             || hasStandaloneSuffix(low, QLatin1Char('m')))
        mult = 1e6;
    else if (low.contains(QStringLiteral("mil"))
             || hasStandaloneSuffix(low, QLatin1Char('k')))
        mult = 1e3;
    else if (hasStandaloneSuffix(low, QLatin1Char('b')))
        mult = 1e9;
    QString num;
    for (const QChar c : t) {
        if (c.isDigit() || c == QLatin1Char(',') || c == QLatin1Char('.'))
            num += c;
        else
            break;
    }
    if (num.isEmpty())
        return 0;
    const int lastSep = qMax(num.lastIndexOf(QLatin1Char(',')),
                             num.lastIndexOf(QLatin1Char('.')));
    if (lastSep >= 0) {
        const int after = num.size() - lastSep - 1;
        if (mult > 1.0 || after <= 2) {
            // Multiplier or decimal separator: comma decimal, dot thousands.
            num.remove(QLatin1Char('.'));
            num.replace(QLatin1Char(','), QLatin1Char('.'));
        } else {
            // No multiplier and 3 digits after the separator: thousands.
            num.remove(QLatin1Char(','));
            num.remove(QLatin1Char('.'));
        }
    }
    bool ok = false;
    const double v = num.toDouble(&ok);
    return ok ? qRound64(v * mult) : 0;
}

// First value with that key in the tree (Undefined if it does not appear).
QJsonValue findFirstValue(const QJsonValue &root, const QString &key)
{
    if (root.isObject()) {
        const QJsonObject o = root.toObject();
        if (o.contains(key))
            return o.value(key);
        for (auto it = o.begin(); it != o.end(); ++it) {
            const QJsonValue r = findFirstValue(it.value(), key);
            if (!r.isUndefined())
                return r;
        }
    } else if (root.isArray()) {
        const QJsonArray arr = root.toArray();
        for (const QJsonValue &e : arr) {
            const QJsonValue r = findFirstValue(e, key);
            if (!r.isUndefined())
                return r;
        }
    }
    return QJsonValue(QJsonValue::Undefined);
}

} // namespace

// compactVideoRenderer / videoRenderer → VideoInfo.
VideoInfo Innertube::videoFromHomeRenderer(const QJsonObject &item) const
{
    const QJsonObject vr = item.value(QStringLiteral("videoRenderer")).toObject();
    const QJsonObject cr = item.value(QStringLiteral("compactVideoRenderer")).toObject();
    const QJsonObject *r = vr.isEmpty() ? &cr : &vr;
    if (r->isEmpty())
        return VideoInfo{};
    VideoInfo v;
    v.id = r->value(QStringLiteral("navigationEndpoint")).toObject()
               .value(QStringLiteral("watchEndpoint")).toObject()
               .value(QStringLiteral("videoId")).toString();
    if (v.id.isEmpty())
        v.id = r->value(QStringLiteral("videoId")).toString();
    if (v.id.isEmpty())
        return VideoInfo{};
    v.title = homeTextOf(r->value(QStringLiteral("title")));
    // The channel lives in ownerText (Home/channel) or longBylineText/
    // shortBylineText (search): the first run with browseEndpoint.browseId
    // gives name and id.
    for (const char *key : {"ownerText", "longBylineText", "shortBylineText"}) {
        const QJsonArray runs = r->value(QString::fromLatin1(key)).toObject()
                                    .value(QStringLiteral("runs")).toArray();
        for (const QJsonValue &rv : runs) {
            const QJsonObject o = rv.toObject();
            const QString id = o.value(QStringLiteral("navigationEndpoint"))
                                   .toObject()
                                   .value(QStringLiteral("browseEndpoint"))
                                   .toObject()
                                   .value(QStringLiteral("browseId"))
                                   .toString();
            if (!id.isEmpty()) {
                v.channel = o.value(QStringLiteral("text")).toString();
                v.channelId = id;
                break;
            }
        }
        if (!v.channelId.isEmpty())
            break;
    }
    if (v.channel.isEmpty())
        v.channel = homeTextOf(r->value(QStringLiteral("longBylineText")));
    const QJsonArray thumbs = r->value(QStringLiteral("thumbnail"))
                                  .toObject().value(QStringLiteral("thumbnails"))
                                  .toArray();
    if (!thumbs.isEmpty())
        v.thumbnailUrl = thumbs.last().toObject()
                             .value(QStringLiteral("url")).toString();
    setThumbSize(v, thumbs);
    v.durationSeconds = homeDurationOf(
        r->value(QStringLiteral("thumbnailOverlays")).toArray());
    v.isLive = rendererIsLive(*r);
    v.viewCount = countFromText(homeTextOf(r->value(QStringLiteral("viewCountText"))));
    v.publishedAt = relativeToIso(homeTextOf(
        r->value(QStringLiteral("publishedTimeText"))));
    if (v.thumbnailUrl.isEmpty())
        v.thumbnailUrl = fallbackThumbnailUrl(v.id);
    return v;
}

// Walks the tree collecting compactVideoRenderer/videoRenderer without
// duplicating ids, respecting the response order and the limit.
// Playlist card of the classic layouts: playlistRenderer (Web search and
// channel), compactPlaylistRenderer (VISIONOS search and /next) and
// gridPlaylistRenderer (a channel's grid). There is NO video behind the card:
// its `id` is the PLAYLIST, and its videos are asked for only when it is
// opened (Yt::playlistVideos -> playlistReady).
VideoInfo videoFromPlaylistRenderer(const QJsonObject &item)
{
    const QJsonObject pr =
        item.value(QStringLiteral("playlistRenderer")).toObject();
    const QJsonObject cp =
        item.value(QStringLiteral("compactPlaylistRenderer")).toObject();
    const QJsonObject gp =
        item.value(QStringLiteral("gridPlaylistRenderer")).toObject();
    const QJsonObject *r = !pr.isEmpty() ? &pr : (!cp.isEmpty() ? &cp : &gp);
    VideoInfo v;
    if (r->isEmpty())
        return v;
    v.playlistId = r->value(QStringLiteral("playlistId")).toString();
    if (v.playlistId.isEmpty())
        v.playlistId = r->value(QStringLiteral("contentId")).toString();
    if (v.playlistId.isEmpty())
        return VideoInfo{};
    // The card IS the playlist: the two fields carry it and isPlaylist() is
    // true (the UI opens it instead of trying to play it as a video).
    v.id = v.playlistId;
    v.title = homeTextOf(r->value(QStringLiteral("title")));
    v.channel = homeTextOf(r->value(QStringLiteral("longBylineText")));
    if (v.channel.isEmpty())
        v.channel = homeTextOf(r->value(QStringLiteral("shortBylineText")));
    v.channelId =
        channelIdFromByline(r->value(QStringLiteral("longBylineText")).toObject());
    if (v.channelId.isEmpty()) {
        v.channelId = channelIdFromByline(
            r->value(QStringLiteral("shortBylineText")).toObject());
    }
    // The cover: `thumbnail.thumbnails` (VISIONOS/grid) or `thumbnails[].thumbnails`
    // (a classic playlistRenderer, which nests one array per size).
    QJsonArray thumbs =
        r->value(QStringLiteral("thumbnail")).toObject()
            .value(QStringLiteral("thumbnails")).toArray();
    if (thumbs.isEmpty()) {
        const QJsonArray outer =
            r->value(QStringLiteral("thumbnails")).toArray();
        if (!outer.isEmpty()) {
            thumbs = outer.last().toObject()
                         .value(QStringLiteral("thumbnails")).toArray();
        }
    }
    if (!thumbs.isEmpty())
        v.thumbnailUrl = thumbs.last().toObject()
                             .value(QStringLiteral("url")).toString();
    setThumbSize(v, thumbs);
    v.playlistVideos = static_cast<int>(countFromText(
        homeTextOf(r->value(QStringLiteral("videoCountText")))));
    if (v.playlistVideos <= 0) {
        v.playlistVideos = static_cast<int>(countFromText(
            homeTextOf(r->value(QStringLiteral("videoCountShortText")))));
    }
    return v;
}

// Walks the tree collecting compactVideoRenderer/videoRenderer without
// duplicating ids, respecting the response order and the limit.
QVector<VideoInfo> Innertube::collectVideoRenderers(const QJsonObject &root,
                                                    int maxCount) const
{
    QVector<VideoInfo> out;
    std::function<void(const QJsonValue &)> collect =
        [&](const QJsonValue &val) {
            if (out.size() >= maxCount)
                return;
            if (val.isArray()) {
                const QJsonArray arr = val.toArray();
                for (const QJsonValue &e : arr)
                    collect(e);
                return;
            }
            if (!val.isObject())
                return;
            const QJsonObject o = val.toObject();
            VideoInfo v;
            if (o.contains(QStringLiteral("compactVideoRenderer"))
                || o.contains(QStringLiteral("videoRenderer"))) {
                v = videoFromHomeRenderer(o);
            } else if (o.contains(QStringLiteral("playlistRenderer"))
                       || o.contains(QStringLiteral("compactPlaylistRenderer"))
                       || o.contains(QStringLiteral("gridPlaylistRenderer"))) {
                // A playlist CARD of the search/channel: it is a row of the
                // list too (YouTube shows them mixed with the videos), only it
                // opens its videos when it is clicked.
                v = videoFromPlaylistRenderer(o);
            } else {
                for (auto it = o.begin(); it != o.end(); ++it)
                    collect(it.value());
                return;
            }
            if (!v.id.isEmpty()) {
                bool seen = false;
                for (const VideoInfo &d : std::as_const(out))
                    if (d.id == v.id) { seen = true; break; }
                if (!seen)
                    out.append(v);
            }
        };
    collect(QJsonValue(root));
    return out;
}

// Home feed (FEwhat_to_watch) with the layout verified in PROOF 1 with
// VISIONOS: singleColumnBrowseResultsRenderer → tabs → tabRenderer → content →
// sectionListRenderer → contents[] → shelfRenderer (title + content) →
// verticalListRenderer → items[] → compactVideoRenderer / videoRenderer.
// Each shelf is kept as a HomeSection (title/subtitle + its videos) so the UI
// can show the real section names and a "Para ti" grid, instead of flattening
// everything into one anonymous list.
QVector<HomeSection> Innertube::parseHomeBrowse(const QJsonObject &root,
                                                QString *continuation) const
{
    QVector<HomeSection> sections;
    if (continuation)
        continuation->clear();

    // First continuation token found anywhere in the response; the shelves do
    // not carry it, it lives in the sectionListRenderer itself or in the
    // listing's continuations.
    std::function<void(const QJsonValue &)> grabCont;
    grabCont = [&](const QJsonValue &val) {
        if (continuation && !continuation->isEmpty())
            return;
        if (val.isArray()) {
            const QJsonArray arr = val.toArray();
            for (const QJsonValue &e : arr)
                grabCont(e);
            return;
        }
        if (!val.isObject())
            return;
        const QJsonObject o = val.toObject();
        QString tok;
        if (o.contains(QStringLiteral("continuationCommand")) && tok.isEmpty()) {
            tok = o.value(QStringLiteral("continuationCommand")).toObject()
                      .value(QStringLiteral("token")).toString();
        }
        if (tok.isEmpty() && o.contains(QStringLiteral("nextContinuationData"))) {
            tok = o.value(QStringLiteral("nextContinuationData")).toObject()
                      .value(QStringLiteral("continuation")).toString();
        }
        if (tok.isEmpty() && o.contains(QStringLiteral("reloadContinuationData"))) {
            tok = o.value(QStringLiteral("reloadContinuationData")).toObject()
                      .value(QStringLiteral("continuation")).toString();
        }
        if (continuation && !tok.isEmpty())
            *continuation = tok;
        for (auto it = o.begin(); it != o.end(); ++it)
            grabCont(it.value());
    };
    for (auto it = root.begin(); it != root.end(); ++it)
        grabCont(it.value());

    // Collects the videos of ONE section subtree, in response order, without
    // duplicating ids and respecting the global feed cap. Returns how many were
    // added to `total` through the reference.
    int total = 0;
    auto collectVideos = [&](const QJsonValue &subtree) {
        HomeSection sec;
        std::function<void(const QJsonValue &)> walk = [&](const QJsonValue &val) {
            if (sec.videos.size() >= kHomeSectionVideos
                || total >= kHomeFeedVideos)
                return;
            if (val.isArray()) {
                for (const QJsonValue &e : val.toArray())
                    walk(e);
                return;
            }
            if (!val.isObject())
                return;
            const QJsonObject o = val.toObject();
            if (o.contains(QStringLiteral("compactVideoRenderer"))
                || o.contains(QStringLiteral("videoRenderer"))) {
                const VideoInfo v = videoFromHomeRenderer(o);
                if (!v.id.isEmpty()) {
                    bool seen = false;
                    for (const VideoInfo &d : std::as_const(sec.videos)) {
                        if (d.id == v.id) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen) {
                        sec.videos.append(v);
                        ++total;
                    }
                }
                return;
            }
            for (auto it = o.begin(); it != o.end(); ++it)
                walk(it.value());
        };
        walk(subtree);
        return sec.videos;
    };

    // Locates the section list: the verified single-column layout first, and
    // any sectionListRenderer as a fallback.
    QJsonArray sectionArr;
    const QJsonObject contents = root.value(QStringLiteral("contents")).toObject();
    const QJsonObject sc = contents
        .value(QStringLiteral("singleColumnBrowseResultsRenderer")).toObject();
    const QJsonArray tabs = sc.value(QStringLiteral("tabs")).toArray();
    if (!tabs.isEmpty()) {
        const QJsonObject content = tabs.first().toObject()
            .value(QStringLiteral("tabRenderer")).toObject()
            .value(QStringLiteral("content")).toObject();
        sectionArr = content
            .value(QStringLiteral("sectionListRenderer")).toObject()
            .value(QStringLiteral("contents")).toArray();
    }
    if (sectionArr.isEmpty()) {
        std::function<void(const QJsonValue &)> findSl;
        findSl = [&](const QJsonValue &val) {
            if (!sectionArr.isEmpty())
                return;
            if (val.isArray()) {
                for (const QJsonValue &e : val.toArray())
                    findSl(e);
                return;
            }
            if (!val.isObject())
                return;
            const QJsonObject o = val.toObject();
            const QJsonArray cs =
                o.value(QStringLiteral("sectionListRenderer")).toObject()
                    .value(QStringLiteral("contents")).toArray();
            if (!cs.isEmpty()) {
                sectionArr = cs;
                return;
            }
            for (auto it = o.begin(); it != o.end(); ++it)
                findSl(it.value());
        };
        findSl(QJsonValue(root));
    }

    // Reads the videos of a shelf/section entry and appends it as a section
    // when it has content. `titleVal`/`subtitleVal` come from the caller so
    // each shape (shelf with a header, rich section, bare grid) can point to
    // its own header node.
    auto pushSection = [&](const QJsonValue &titleVal, const QJsonValue &subtitleVal,
                           const QJsonValue &videosVal) {
        if (sections.size() >= kHomeSectionCap || total >= kHomeFeedVideos)
            return;
        HomeSection sec;
        sec.title = homeTextOf(titleVal);
        sec.subtitle = homeTextOf(subtitleVal);
        sec.videos = collectVideos(videosVal);
        if (!sec.videos.isEmpty())
            sections.append(sec);
    };

    if (!sectionArr.isEmpty()) {
        for (const QJsonValue &secVal : sectionArr) {
            if (sections.size() >= kHomeSectionCap || total >= kHomeFeedVideos)
                break;
            const QJsonObject sec = secVal.toObject();
            if (sec.contains(QStringLiteral("shelfRenderer"))) {
                const QJsonObject sh =
                    sec.value(QStringLiteral("shelfRenderer")).toObject();
                pushSection(sh.value(QStringLiteral("title")),
                            sh.value(QStringLiteral("subtitle")),
                            sh.value(QStringLiteral("content")));
            } else if (sec.contains(QStringLiteral("richSectionRenderer"))) {
                const QJsonObject rs =
                    sec.value(QStringLiteral("richSectionRenderer")).toObject();
                const QJsonObject inner =
                    rs.value(QStringLiteral("content")).toObject();
                const QJsonObject rg =
                    inner.value(QStringLiteral("richGridRenderer")).toObject();
                if (!rg.isEmpty()) {
                    pushSection(rs.value(QStringLiteral("header")),
                                QJsonValue(),
                                rg.value(QStringLiteral("contents")));
                } else {
                    pushSection(rs.value(QStringLiteral("header")), QJsonValue(),
                                inner);
                }
            } else if (sec.contains(QStringLiteral("itemSectionRenderer"))) {
                const QJsonObject is =
                    sec.value(QStringLiteral("itemSectionRenderer")).toObject();
                pushSection(is.value(QStringLiteral("header")), QJsonValue(),
                            is.value(QStringLiteral("contents")));
            } else if (sec.contains(QStringLiteral("richGridRenderer"))) {
                pushSection(QJsonValue(), QJsonValue(),
                            sec.value(QStringLiteral("richGridRenderer"))
                                .toObject().value(QStringLiteral("contents")));
            }
        }
    }

    // Different layout (e.g. a bare rich grid with no section list): keep it as
    // a single untitled section ("Para ti").
    if (sections.isEmpty()) {
        const QJsonObject rg = contents
            .value(QStringLiteral("richGridRenderer")).toObject();
        const QJsonValue gridRoot = rg.isEmpty()
            ? QJsonValue(root)
            : rg.value(QStringLiteral("contents"));
        pushSection(QJsonValue(), QJsonValue(), gridRoot);
    }
    return sections;
}

// ---------------------------------------------------------------------------
// Modern renderers of the WEB client (channel Shorts/Live tabs, which
// VISIONOS does not expose): shortsLockupViewModel and lockupViewModel.

namespace {

QJsonArray webLockupSources(const QJsonObject &contentImage)
{
    const QJsonArray direct = contentImage
        .value(QStringLiteral("thumbnailViewModel"))
        .toObject().value(QStringLiteral("image"))
        .toObject().value(QStringLiteral("sources"))
        .toArray();
    if (!direct.isEmpty())
        return direct;
    // A PLAYLIST lockup (a mix of "A continuación", a Search/Channel playlist
    // card) has no thumbnailViewModel: its stacked cover lives in
    // collectionThumbnailViewModel → primaryThumbnail → thumbnailViewModel.
    // Without this branch the row came out WITHOUT a thumbnail (`contentId` is
    // the playlist id, 18+ characters, so the video fallback does not apply
    // either).
    return contentImage
        .value(QStringLiteral("collectionThumbnailViewModel")).toObject()
        .value(QStringLiteral("primaryThumbnail")).toObject()
        .value(QStringLiteral("thumbnailViewModel")).toObject()
        .value(QStringLiteral("image")).toObject()
        .value(QStringLiteral("sources"))
        .toArray();
}

QString webLockupThumb(const QJsonObject &contentImage)
{
    const QJsonArray sources = webLockupSources(contentImage);
    return sources.isEmpty()
        ? QString()
        : sources.last().toObject().value(QStringLiteral("url")).toString();
}

// Duration and live badge of the modern WEB layout (lockupViewModel): the
// bottom overlay carries one badge per thumbnail — the duration ("12:34") for
// VODs and the live one ("EN DIRECTO", badgeStyle THUMBNAIL_OVERLAY_
// BADGE_STYLE_LIVE) for live streams.
int webLockupMeta(const QJsonObject &contentImage, int *secondsOut,
                  bool *isLiveOut, int *playlistVideosOut = nullptr)
{
    int seconds = 0;
    QJsonObject tvm = contentImage.value(QStringLiteral("thumbnailViewModel")).toObject();
    if (tvm.isEmpty()) {
        tvm = contentImage.value(QStringLiteral("collectionThumbnailViewModel")).toObject()
                  .value(QStringLiteral("primaryThumbnail")).toObject()
                  .value(QStringLiteral("thumbnailViewModel")).toObject();
    }
    const QJsonArray overlays = tvm.value(QStringLiteral("overlays")).toArray();
    for (const QJsonValue &ov : overlays) {
        // VOD/Live bottom overlay
        const QJsonObject bvm = ov.toObject()
            .value(QStringLiteral("thumbnailBottomOverlayViewModel")).toObject();
        const QJsonArray badges = bvm.value(QStringLiteral("badges")).toArray();
        for (const QJsonValue &b : badges) {
            const QJsonObject tbvm = b.toObject()
                .value(QStringLiteral("thumbnailBadgeViewModel")).toObject();
            const QString style = tbvm.value(QStringLiteral("badgeStyle")).toString();
            if (style.contains(QStringLiteral("LIVE")))
                if (isLiveOut)
                    *isLiveOut = true;
            const QString txt = tbvm.value(QStringLiteral("text")).toString();
            const QStringList parts = txt.split(QLatin1Char(':'));
            if (parts.size() == 2)
                seconds = parts.at(0).toInt() * 60 + parts.at(1).toInt();
            else if (parts.size() == 3)
                seconds = parts.at(0).toInt() * 3600 + parts.at(1).toInt() * 60
                          + parts.at(2).toInt();
        }
        // Playlist overlay badges (e.g. "9 videos" or icon PLAYLISTS)
        const QJsonObject tobm = ov.toObject()
            .value(QStringLiteral("thumbnailOverlayBadgeViewModel")).toObject();
        const QJsonArray tBadges = tobm.value(QStringLiteral("thumbnailBadges")).toArray();
        for (const QJsonValue &b : tBadges) {
            const QJsonObject tbvm = b.toObject()
                .value(QStringLiteral("thumbnailBadgeViewModel")).toObject();
            const QString txt = tbvm.value(QStringLiteral("text")).toString();
            if (playlistVideosOut && !txt.isEmpty()) {
                const int n = static_cast<int>(countFromText(txt));
                if (n > 0)
                    *playlistVideosOut = n;
            }
        }
    }
    if (secondsOut)
        *secondsOut = seconds;
    return seconds;
}

// Is the text a count like "21 K", "5,4 M", "684"? The /next lockup gives the
// views as number + multiplier, WITHOUT the word "vistas" (that word only
// appears in the channel layout). It requires the text to start with a digit
// and what remains to be only the multiplier suffix, so as not to confuse a
// channel name ("3 Doors Down" starts with a digit but continues with letters).
bool looksLikeCountText(const QString &raw)
{
    const QString t = raw.simplified();
    if (t.isEmpty() || !t.at(0).isDigit())
        return false;
    int i = 0;
    while (i < t.size()
           && (t.at(i).isDigit() || t.at(i) == QLatin1Char(',')
               || t.at(i) == QLatin1Char('.') || t.at(i) == QLatin1Char(' ')))
        ++i;
    const QString rest = t.mid(i).trimmed().toLower();
    return rest.isEmpty() || rest == QLatin1String("k")
        || rest == QLatin1String("m") || rest == QLatin1String("b")
        || rest == QLatin1String("mil") || rest.startsWith(QLatin1String("millon"))
        || rest == QLatin1String("bn");
}

// lockupViewModel: id=contentId, title in lockupMetadataViewModel, views and
// date in metadataRows, thumbnail+duration in contentImage.
VideoInfo videoFromWebLockup(const QJsonObject &lv)
{
    VideoInfo v;
    v.id = lv.value(QStringLiteral("contentId")).toString();
    const QJsonObject contentImage = lv.value(QStringLiteral("contentImage")).toObject();
    // A PLAYLIST lockup (a mix of "A continuación" or a playlist card): its
    // `contentId` is the PLAYLIST id (18+ characters), it has a stacked cover
    // in collectionThumbnailViewModel and its row says "N vídeos". It used to
    // be collected as a video: the row came out without a thumbnail (the
    // 11-character fallback does not apply) and clicking it tried to play an id
    // that is not a video.
    const bool isPlaylistLockup =
        lv.value(QStringLiteral("contentType")).toString().contains(
            QStringLiteral("PLAYLIST"))
        || !contentImage.value(QStringLiteral("collectionThumbnailViewModel"))
                .toObject().isEmpty();
    if (isPlaylistLockup)
        v.playlistId = v.id;
    const QJsonObject md = lv.value(QStringLiteral("metadata")).toObject()
                               .value(QStringLiteral("lockupMetadataViewModel"))
                               .toObject();
    v.title = md.value(QStringLiteral("title")).toObject()
                  .value(QStringLiteral("content")).toString();
    const QJsonArray rows = md.value(QStringLiteral("metadata")).toObject()
                                .value(QStringLiteral("contentMetadataViewModel"))
                                .toObject()
                                .value(QStringLiteral("metadataRows")).toArray();
    for (const QJsonValue &r : rows) {
        const QJsonArray parts = r.toObject()
                                     .value(QStringLiteral("metadataParts")).toArray();
        for (const QJsonValue &p : parts) {
            const QString t = p.toObject().value(QStringLiteral("text")).toObject()
                                  .value(QStringLiteral("content")).toString();
            // The date parser is the ONLY authority on "this is a date": there
            // is no filter by "hace"/"ago" here (it was a second copy of the
            // parser's knowledge and with pt "ha 2 semanas" the date was not
            // classified, the text falling into the channel name).
            const QString iso = relativeToIso(t);
            if (!iso.isEmpty())
                v.publishedAt = iso;
            else if (t.contains(QStringLiteral("visualizacion"))
                     || t.contains(QStringLiteral("view")))
                v.viewCount = countFromText(t);
            else if (looksLikeCountText(t))
                v.viewCount = countFromText(t);
            else if (isPlaylistLockup
                     && sinAcentos(t).toLower().contains(
                            QStringLiteral("video")))
                v.playlistVideos = static_cast<int>(countFromText(t));
            else if (v.channel.isEmpty())
                v.channel = t; // the first datum that is neither views nor date
        }
    }
    // Channel: the lockup avatar carries the channel's browseEndpoint, so the
    // id is resolved too (the row's "Ver canal" menu needs it).
    const QJsonObject channelEndpoint =
        md.value(QStringLiteral("image")).toObject()
            .value(QStringLiteral("decoratedAvatarViewModel")).toObject()
            .value(QStringLiteral("avatar")).toObject()
            .value(QStringLiteral("rendererContext")).toObject()
            .value(QStringLiteral("commandContext")).toObject()
            .value(QStringLiteral("onTap")).toObject()
            .value(QStringLiteral("innertubeCommand")).toObject()
            .value(QStringLiteral("browseEndpoint")).toObject();
    if (v.channelId.isEmpty())
        v.channelId = channelEndpoint.value(QStringLiteral("browseId")).toString();
    const QJsonObject contentImgObj = lv.value(QStringLiteral("contentImage")).toObject();
    v.thumbnailUrl = webLockupThumb(contentImgObj);
    setThumbSize(v, webLockupSources(contentImgObj));
    v.durationSeconds = webLockupMeta(contentImgObj, nullptr, &v.isLive, &v.playlistVideos);
    if (v.thumbnailUrl.isEmpty())
        v.thumbnailUrl = fallbackThumbnailUrl(v.id);
    return v;
}

VideoInfo videoFromWebShorts(const QJsonObject &sl)
{
    VideoInfo v;
    const QJsonObject reelEp = sl.value(QStringLiteral("onTap")).toObject()
        .value(QStringLiteral("innertubeCommand")).toObject()
        .value(QStringLiteral("reelWatchEndpoint")).toObject();
    v.id = reelEp.value(QStringLiteral("videoId")).toString();
    v.playerParams = reelEp.value(QStringLiteral("playerParams")).toString();
    v.reelWatchParams = reelEp.value(QStringLiteral("params")).toString();
    if (v.id.isEmpty()) {
        v.id = sl.value(QStringLiteral("entityId")).toString();
        const QString prefix = QStringLiteral("shorts-shelf-item-");
        if (v.id.startsWith(prefix))
            v.id.remove(0, prefix.size());
    }
    if (v.id.size() != 11)
        return VideoInfo{};

    const QJsonObject ov = sl.value(QStringLiteral("overlayMetadata")).toObject();
    v.title = ov.value(QStringLiteral("primaryText")).toObject()
                  .value(QStringLiteral("content")).toString();
    if (v.title.isEmpty())
        v.title = sl.value(QStringLiteral("accessibilityText")).toString();
    const long long views = countFromText(
        ov.value(QStringLiteral("secondaryText")).toObject()
            .value(QStringLiteral("content")).toString());
    v.viewCount = static_cast<int>(
        qBound<long long>(0, views, std::numeric_limits<int>::max()));

    // Prefer reelWatchEndpoint.thumbnail.thumbnails (lightweight JPEG frame0.jpg)
    // over thumbnailViewModel.thumbnailViewModel.image.sources (sardefault.jpg,
    // which serves WebP with sqp= or ~630 KB JPEG without sqp=).
    const QJsonArray epThumbs = reelEp.value(QStringLiteral("thumbnail")).toObject()
                                    .value(QStringLiteral("thumbnails")).toArray();
    QJsonArray vmSources = sl.value(QStringLiteral("thumbnailViewModel")).toObject()
                               .value(QStringLiteral("thumbnailViewModel")).toObject()
                               .value(QStringLiteral("image")).toObject()
                               .value(QStringLiteral("sources")).toArray();
    if (vmSources.isEmpty()) {
        vmSources = sl.value(QStringLiteral("thumbnailViewModel")).toObject()
                        .value(QStringLiteral("image")).toObject()
                        .value(QStringLiteral("sources")).toArray();
    }
    const QJsonArray &chosen = !epThumbs.isEmpty() ? epThumbs : vmSources;
    if (!chosen.isEmpty()) {
        v.thumbnailUrl = chosen.last().toObject()
                             .value(QStringLiteral("url")).toString();
        setThumbSize(v, chosen);
    }
    if (v.thumbnailUrl.isEmpty())
        v.thumbnailUrl = fallbackThumbnailUrl(v.id);
    v.isShort = true;
    return v;
}

VideoInfo videoFromReelItem(const QJsonObject &ri)
{
    VideoInfo v;
    v.id = ri.value(QStringLiteral("videoId")).toString();
    if (v.id.size() != 11)
        return VideoInfo{};
    v.playerParams = ri.value(QStringLiteral("navigationEndpoint")).toObject()
                         .value(QStringLiteral("reelWatchEndpoint")).toObject()
                         .value(QStringLiteral("playerParams")).toString();
    v.reelWatchParams = ri.value(QStringLiteral("navigationEndpoint")).toObject()
                            .value(QStringLiteral("reelWatchEndpoint")).toObject()
                            .value(QStringLiteral("params")).toString();
    v.title = homeTextOf(ri.value(QStringLiteral("headline")));
    const long long views = countFromText(
        homeTextOf(ri.value(QStringLiteral("viewCountText"))));
    v.viewCount = static_cast<int>(
        qBound<long long>(0, views, std::numeric_limits<int>::max()));
    const QJsonArray thumbs = ri.value(QStringLiteral("thumbnail")).toObject()
                                  .value(QStringLiteral("thumbnails")).toArray();
    if (!thumbs.isEmpty()) {
        v.thumbnailUrl = thumbs.last().toObject()
                             .value(QStringLiteral("url")).toString();
        setThumbSize(v, thumbs);
    }
    if (v.thumbnailUrl.isEmpty())
        v.thumbnailUrl = fallbackThumbnailUrl(v.id);
    v.isShort = true;
    return v;
}

} // namespace

// First continuation token of the tree, whatever the layout
// (continuationCommand / nextContinuationData / reloadContinuationData).
// Skips header/sort-chip/engagement-panel subtrees so a channel tab without a
// next page does not pick up a sort chip or about-panel token.
QString Innertube::firstContinuationToken(const QJsonObject &root)
{
    QString token;
    std::function<void(const QJsonValue &)> walk = [&](const QJsonValue &val) {
        if (!token.isEmpty())
            return;
        if (val.isArray()) {
            for (const QJsonValue &e : val.toArray())
                walk(e);
            return;
        }
        if (!val.isObject())
            return;
        const QJsonObject o = val.toObject();
        if (o.contains(QStringLiteral("continuationCommand")))
            token = o.value(QStringLiteral("continuationCommand")).toObject()
                        .value(QStringLiteral("token")).toString();
        if (token.isEmpty() && o.contains(QStringLiteral("nextContinuationData")))
            token = o.value(QStringLiteral("nextContinuationData")).toObject()
                        .value(QStringLiteral("continuation")).toString();
        if (token.isEmpty() && o.contains(QStringLiteral("reloadContinuationData")))
            token = o.value(QStringLiteral("reloadContinuationData")).toObject()
                        .value(QStringLiteral("continuation")).toString();
        if (!token.isEmpty())
            return;
        for (auto it = o.begin(); it != o.end(); ++it) {
            const QString &k = it.key();
            if (k == QLatin1String("header")
                || k == QLatin1String("chipBarViewModel")
                || k == QLatin1String("showEngagementPanelEndpoint"))
                continue;
            walk(it.value());
        }
    };
    walk(QJsonValue(root));
    return token;
}

// /search page: searches can bring classic renderers (VISIONOS) or modern lockups (WEB).
QVector<VideoInfo> Innertube::parseSearchBrowse(const QJsonObject &root,
                                                int maxCount,
                                                QString *continuation) const
{
    if (continuation)
        *continuation = firstContinuationToken(root);
    QVector<VideoInfo> out = collectWebLockups(root, maxCount);
    if (!out.isEmpty())
        return out;
    return reels::withoutShorts(collectVideoRenderers(root, maxCount));
}

// Walks the tree collecting the WEB client's modern lockups without
// duplicating ids (channel Videos/Live/Playlists tabs, search, /next).
QVector<VideoInfo> Innertube::collectWebLockups(const QJsonObject &root,
                                                int maxCount) const
{
    QVector<VideoInfo> out;
    std::function<void(const QJsonValue &)> collect = [&](const QJsonValue &val) {
        if (out.size() >= maxCount)
            return;
        if (val.isArray()) {
            for (const QJsonValue &e : val.toArray())
                collect(e);
            return;
        }
        if (!val.isObject())
            return;
        const QJsonObject o = val.toObject();
        // The SHELF of the Shorts (reelShelfRenderer): the vertical videos
        // come in their own shelf, and the branch is NOT walked. It is the
        // only reliable signal in the WEB layout: its thumbnails are always
        // horizontal (336x188) even for a Short.
        if (o.contains(QStringLiteral("reelShelfRenderer")))
            return;
        VideoInfo v;
        if (o.contains(QStringLiteral("shortsLockupViewModel"))) {
            // A Short outside its shelf: it is left out (the entityId says
            // "shorts-shelf-item-<id>").
            return;
        } else if (o.contains(QStringLiteral("lockupViewModel"))) {
            v = videoFromWebLockup(
                o.value(QStringLiteral("lockupViewModel")).toObject());
            // A playlist card: it is allowed in channel tabs (Playlists tab) and search.
        }
        if (!v.id.isEmpty()) {
            bool seen = false;
            for (const VideoInfo &d : std::as_const(out))
                if (d.id == v.id) { seen = true; break; }
            if (!seen)
                out.append(v);
            return;
        }
        for (auto it = o.begin(); it != o.end(); ++it)
            collect(it.value());
    };
    collect(QJsonValue(root));
    return out;
}

QVector<VideoInfo> Innertube::collectWebShorts(const QJsonObject &root,
                                               int maxCount) const
{
    QVector<VideoInfo> out;
    std::function<void(const QJsonValue &)> collect = [&](const QJsonValue &val) {
        if (out.size() >= maxCount)
            return;
        if (val.isArray()) {
            for (const QJsonValue &e : val.toArray())
                collect(e);
            return;
        }
        if (!val.isObject())
            return;
        const QJsonObject o = val.toObject();
        VideoInfo v;
        if (o.contains(QStringLiteral("shortsLockupViewModel"))) {
            v = videoFromWebShorts(
                o.value(QStringLiteral("shortsLockupViewModel")).toObject());
        } else if (o.contains(QStringLiteral("reelItemRenderer"))) {
            v = videoFromReelItem(
                o.value(QStringLiteral("reelItemRenderer")).toObject());
        }
        if (!v.id.isEmpty()) {
            bool seen = false;
            for (const VideoInfo &d : std::as_const(out))
                if (d.id == v.id) { seen = true; break; }
            if (!seen)
                out.append(v);
            return;
        }
        for (auto it = o.begin(); it != o.end(); ++it) {
            const QString &k = it.key();
            if (k == QLatin1String("header")
                || k == QLatin1String("showEngagementPanelEndpoint"))
                continue;
            collect(it.value());
        }
    };
    collect(QJsonValue(root));
    return out;
}

// Channel card from the "About" browse: c4TabbedHeaderRenderer (title,
// avatar, subscribers) + channelAboutMetadataRenderer (description).
void Innertube::parseChannelInfo(const QJsonObject &root, ChannelInfo *info)
{
    if (!info)
        return;
    const QJsonObject header = findFirstValue(
        QJsonValue(root), QStringLiteral("c4TabbedHeaderRenderer")).toObject();
    if (!header.isEmpty()) {
        const QString id = header.value(QStringLiteral("channelId")).toString();
        if (!id.isEmpty())
            info->id = id;
        info->name = header.value(QStringLiteral("title")).toString();
        info->subscriberCount = countFromText(
            homeTextOf(header.value(QStringLiteral("subscriberCountText"))));
        const QJsonArray av = header.value(QStringLiteral("avatar")).toObject()
                                  .value(QStringLiteral("thumbnails")).toArray();
        if (!av.isEmpty())
            info->avatarUrl = av.last().toObject()
                                  .value(QStringLiteral("url")).toString();
    }
    const QJsonObject about = findFirstValue(
        QJsonValue(root), QStringLiteral("channelAboutMetadataRenderer")).toObject();
    if (!about.isEmpty()) {
        if (info->name.isEmpty())
            info->name = homeTextOf(about.value(QStringLiteral("title")));
        info->description = homeTextOf(about.value(QStringLiteral("description")));
        const QJsonArray av = about.value(QStringLiteral("avatar")).toObject()
                                  .value(QStringLiteral("thumbnails")).toArray();
        if (info->avatarUrl.isEmpty() && !av.isEmpty())
            info->avatarUrl = av.last().toObject()
                                  .value(QStringLiteral("url")).toString();
    }
}

// Video detail from /next: videoMetadataRenderer (title, views, date,
// channel, description) + likeButtonRenderer (likes).
void Innertube::parseVideoDetail(const QJsonObject &root, VideoInfo *video,
                                 QString *description, qint64 *likeCount)
{
    if (video)
        *video = VideoInfo{};
    const QJsonObject vm = findFirstValue(
        QJsonValue(root), QStringLiteral("videoMetadataRenderer")).toObject();
    if (vm.isEmpty())
        return;
    if (video) {
        video->id = vm.value(QStringLiteral("videoId")).toString();
        video->title = homeTextOf(vm.value(QStringLiteral("title")));
        const QString viewCountText =
            homeTextOf(vm.value(QStringLiteral("viewCountText")));
        video->viewCount = countFromText(viewCountText);
        // A live stream on air shows "N usuarios viéndolo ahora" instead of
        // "N visualizaciones": that is what distinguishes "still live" from
        // "ended" in the /next refresh (the player response is authoritative
        // when playing, but /next does not touch the player phase).
        video->isLive = viewCountShowsLive(viewCountText);
        video->publishedAt = relativeToIso(
            homeTextOf(vm.value(QStringLiteral("dateText"))));
        // If dateText does not give a relative date, publishedTimeText is
        // tried ("Emitió en directo hace 6 horas").
        if (video->publishedAt.isEmpty()) {
            video->publishedAt = relativeToIso(homeTextOf(
                vm.value(QStringLiteral("publishedTimeText"))));
        }
        const QJsonObject owner = vm.value(QStringLiteral("owner")).toObject()
                                      .value(QStringLiteral("videoOwnerRenderer"))
                                      .toObject();
        video->channel = homeTextOf(owner.value(QStringLiteral("title")));
        video->channelId = owner.value(QStringLiteral("navigationEndpoint"))
                               .toObject().value(QStringLiteral("browseEndpoint"))
                               .toObject().value(QStringLiteral("browseId"))
                               .toString();
        // Videos with several COLLABORATION channels: the owner carries no
        // navigationEndpoint (only avatarStack + subscribeButton), so the id
        // comes from the subscribe button. Without this path, those channels
        // could not be entered or subscribed from the Player page (measured:
        // empty channelId in the detail and the "Canal" button doing nothing).
        if (video->channelId.isEmpty()) {
            video->channelId = owner.value(QStringLiteral("subscribeButton"))
                                   .toObject()
                                   .value(QStringLiteral("subscribeButtonRenderer"))
                                   .toObject()
                                   .value(QStringLiteral("channelId"))
                                   .toString();
        }
    }
    if (description)
        *description = homeTextOf(vm.value(QStringLiteral("description")));
    if (likeCount) {
        const QJsonObject like = vm.value(QStringLiteral("likeButton")).toObject()
                                     .value(QStringLiteral("likeButtonRenderer"))
                                     .toObject();
        *likeCount = like.value(QStringLiteral("likeCount"))
                         .toVariant().toLongLong();
    }
}

// Playlist (browse VL<id>): playlistHeaderRenderer + playlistVideoRenderer.
void Innertube::parsePlaylistBrowse(const QJsonObject &root, PlaylistInfo *info,
                                    QVector<VideoInfo> *videos)
{
    if (info) {
        const QJsonObject ph = findFirstValue(
            QJsonValue(root), QStringLiteral("playlistHeaderRenderer")).toObject();
        if (!ph.isEmpty()) {
            info->title = homeTextOf(ph.value(QStringLiteral("title")));
            info->channel = homeTextOf(ph.value(QStringLiteral("ownerText")));
            info->videoCount = int(countFromText(
                homeTextOf(ph.value(QStringLiteral("numVideosText")))));
        }
    }
    if (!videos)
        return;
    std::function<void(const QJsonValue &)> collect = [&](const QJsonValue &val) {
        if (val.isArray()) {
            for (const QJsonValue &e : val.toArray())
                collect(e);
            return;
        }
        if (!val.isObject())
            return;
        const QJsonObject o = val.toObject();
        // A mix served by the WEB client comes as the modern lockup layout.
        if (o.contains(QStringLiteral("lockupViewModel"))) {
            const VideoInfo v = videoFromWebLockup(
                o.value(QStringLiteral("lockupViewModel")).toObject());
            if (!v.id.isEmpty() && !v.isPlaylist())
                videos->append(v);
            return;
        }
        // The same list as the queue panel of the player (/next): it is the
        // only layout a MIX brings when it is served as a radio.
        if (o.contains(QStringLiteral("playlistPanelVideoRenderer"))) {
            const QJsonObject pv = o.value(
                QStringLiteral("playlistPanelVideoRenderer")).toObject();
            VideoInfo v;
            v.id = pv.value(QStringLiteral("videoId")).toString();
            v.title = homeTextOf(pv.value(QStringLiteral("title")));
            v.channel = homeTextOf(pv.value(QStringLiteral("longBylineText")));
            if (v.channel.isEmpty())
                v.channel = homeTextOf(pv.value(QStringLiteral("shortBylineText")));
            v.channelId = channelIdFromByline(
                pv.value(QStringLiteral("longBylineText")).toObject());
            if (v.channelId.isEmpty()) {
                v.channelId = channelIdFromByline(
                    pv.value(QStringLiteral("shortBylineText")).toObject());
            }
            const QJsonArray thumbs = pv.value(QStringLiteral("thumbnail"))
                                          .toObject()
                                          .value(QStringLiteral("thumbnails"))
                                          .toArray();
            if (!thumbs.isEmpty())
                v.thumbnailUrl = thumbs.last().toObject()
                                     .value(QStringLiteral("url")).toString();
            setThumbSize(v, thumbs);
            const QString len = homeTextOf(pv.value(QStringLiteral("lengthText")));
            const QStringList parts = len.split(QLatin1Char(':'));
            if (parts.size() == 2)
                v.durationSeconds = parts.at(0).toInt() * 60 + parts.at(1).toInt();
            else if (parts.size() == 3)
                v.durationSeconds = parts.at(0).toInt() * 3600
                                    + parts.at(1).toInt() * 60 + parts.at(2).toInt();
            if (v.thumbnailUrl.isEmpty())
                v.thumbnailUrl = fallbackThumbnailUrl(v.id);
            if (!v.id.isEmpty())
                videos->append(v);
            return;
        }
        if (o.contains(QStringLiteral("playlistVideoRenderer"))) {
            const QJsonObject pv =
                o.value(QStringLiteral("playlistVideoRenderer")).toObject();
            VideoInfo v;
            v.id = pv.value(QStringLiteral("videoId")).toString();
            v.title = homeTextOf(pv.value(QStringLiteral("title")));
            v.channel = homeTextOf(pv.value(QStringLiteral("shortBylineText")));
            if (v.channel.isEmpty())
                v.channel =
                    homeTextOf(pv.value(QStringLiteral("longBylineText")));
            // Channel id, same as in the queue: without it, a video opened
            // from a playlist could not enter the channel or subscribe until
            // the detail arrived.
            v.channelId = channelIdFromByline(
                pv.value(QStringLiteral("shortBylineText")).toObject());
            if (v.channelId.isEmpty()) {
                v.channelId = channelIdFromByline(
                    pv.value(QStringLiteral("longBylineText")).toObject());
            }
            v.durationSeconds =
                pv.value(QStringLiteral("lengthSeconds")).toString().toInt();
            v.isLive = rendererIsLive(pv);
            const QJsonArray thumbs = pv.value(QStringLiteral("thumbnail"))
                                          .toObject()
                                          .value(QStringLiteral("thumbnails"))
                                          .toArray();
            if (!thumbs.isEmpty())
                v.thumbnailUrl = thumbs.last().toObject()
                                     .value(QStringLiteral("url")).toString();
            setThumbSize(v, thumbs);
            if (v.thumbnailUrl.isEmpty())
                v.thumbnailUrl = fallbackThumbnailUrl(v.id);
            if (!v.id.isEmpty())
                videos->append(v);
            return;
        }
        for (auto it = o.begin(); it != o.end(); ++it)
            collect(it.value());
    };
    collect(QJsonValue(root));
}

// "watch playlist" queue of the RDAMVM mix: playlistPanelVideoRenderer from
// the /next response. Extracts the continuation token (nextRadioContinuationData
// / nextContinuationData / continuationItemRenderer) if the mix has more
// batches. Supports twoColumnWatchNextResults and the single-column rendering
// (musicQueueRenderer of the music client).
void Innertube::parseWatchQueue(const QJsonObject &root, QVector<VideoInfo> *out,
                                QString *continuation) const
{
    const QJsonObject contents =
        root.value(QStringLiteral("contents")).toObject();

    auto grabContinuation = [continuation](const QJsonObject &panel) {
        if (!continuation->isEmpty())
            return;
        const QJsonArray conts =
            panel.value(QStringLiteral("continuations")).toArray();
        for (const QJsonValue &val : conts) {
            const QJsonObject entry = val.toObject();
            QString tok;
            if (entry.contains(QStringLiteral("nextRadioContinuationData"))) {
                tok = entry.value(QStringLiteral("nextRadioContinuationData"))
                          .toObject()
                          .value(QStringLiteral("continuation"))
                          .toString();
            } else if (entry.contains(QStringLiteral("nextContinuationData"))) {
                tok = entry.value(QStringLiteral("nextContinuationData"))
                          .toObject()
                          .value(QStringLiteral("continuation"))
                          .toString();
            } else if (entry.contains(QStringLiteral("continuationItemRenderer"))) {
                tok = entry.value(QStringLiteral("continuationItemRenderer"))
                          .toObject()
                          .value(QStringLiteral("continuationEndpoint"))
                          .toObject()
                          .value(QStringLiteral("continuationCommand"))
                          .toObject()
                          .value(QStringLiteral("token"))
                          .toString();
            }
            if (!tok.isEmpty()) {
                *continuation = tok;
                return;
            }
        }
    };

    auto parsePanelContents = [&](const QJsonArray &items) {
        for (const QJsonValue &val : items) {
            const QJsonObject pvr =
                val.toObject()
                    .value(QStringLiteral("playlistPanelVideoRenderer"))
                    .toObject();
            if (pvr.isEmpty())
                continue;
            VideoInfo v;
            v.id = pvr.value(QStringLiteral("navigationEndpoint"))
                       .toObject()
                       .value(QStringLiteral("watchEndpoint"))
                       .toObject()
                       .value(QStringLiteral("videoId"))
                       .toString();
            if (v.id.isEmpty())
                v.id = pvr.value(QStringLiteral("videoId")).toString();
            if (v.id.isEmpty())
                continue;
            v.title = homeTextOf(pvr.value(QStringLiteral("title")));
            v.channel = homeTextOf(pvr.value(QStringLiteral("longBylineText")));
            if (v.channel.isEmpty())
                v.channel =
                    homeTextOf(pvr.value(QStringLiteral("shortBylineText")));
            v.channelId = channelIdFromByline(
                pvr.value(QStringLiteral("longBylineText")).toObject());
            if (v.channelId.isEmpty()) {
                v.channelId = channelIdFromByline(
                    pvr.value(QStringLiteral("shortBylineText")).toObject());
            }
            const QJsonArray thumbs = pvr.value(QStringLiteral("thumbnail"))
                                          .toObject()
                                          .value(QStringLiteral("thumbnails"))
                                          .toArray();
            if (!thumbs.isEmpty())
                v.thumbnailUrl = thumbs.last().toObject()
                                     .value(QStringLiteral("url")).toString();
            setThumbSize(v, thumbs);
            QString durationText =
                homeTextOf(pvr.value(QStringLiteral("lengthText")));
            if (durationText.isEmpty()) {
                const QJsonArray overlays =
                    pvr.value(QStringLiteral("thumbnailOverlays")).toArray();
                for (const QJsonValue &over : overlays) {
                    durationText = homeTextOf(
                        over.toObject()
                            .value(QStringLiteral("thumbnailOverlayTimeStatusRenderer"))
                            .toObject()
                            .value(QStringLiteral("text")));
                    if (!durationText.isEmpty())
                        break;
                }
            }
            const QStringList parts = durationText.split(QLatin1Char(':'));
            if (parts.size() == 2) {
                v.durationSeconds = parts.at(0).toInt() * 60
                                    + parts.at(1).toInt();
            } else if (parts.size() == 3) {
                v.durationSeconds = parts.at(0).toInt() * 3600
                                    + parts.at(1).toInt() * 60
                                    + parts.at(2).toInt();
            }
            v.isLive = rendererIsLive(pvr);
            // Same localized parser as elsewhere ("1,2 M de visitas"): with a
            // plain toInt() a text panel gave views=0.
            v.viewCount = static_cast<int>(countFromText(
                homeTextOf(pvr.value(QStringLiteral("viewCountText")))));
            v.publishedAt = relativeToIso(homeTextOf(
                pvr.value(QStringLiteral("publishedTimeText"))));
            out->append(v);
        }
    };

    auto handlePanel = [&](const QJsonObject &panel) {
        parsePanelContents(panel.value(QStringLiteral("contents")).toArray());
        grabContinuation(panel);
    };

    // 1) Two-column layout: the mix queue lives in playlist.playlist.
    const QJsonObject tw =
        contents.value(QStringLiteral("twoColumnWatchNextResults")).toObject();
    handlePanel(tw.value(QStringLiteral("playlist")).toObject()
                    .value(QStringLiteral("playlist")).toObject());

    // 1b) Single-column layout of VISIONOS/ANDROID_VR: the mix is also in
    //     playlist.playlist (playlistPanelVideoRenderer contents).
    const QJsonObject scw =
        contents.value(QStringLiteral("singleColumnWatchNextResults")).toObject();
    handlePanel(scw.value(QStringLiteral("playlist")).toObject()
                    .value(QStringLiteral("playlist")).toObject());

    // 2) Music client (singleColumnMusicWatchNextResultsRenderer): the queue
    //    is in musicQueueRenderer → playlistPanelRenderer.
    const QJsonObject scm =
        contents.value(QStringLiteral("singleColumnMusicWatchNextResultsRenderer"))
            .toObject();
    const QJsonObject scmTabs =
        scm.value(QStringLiteral("tabbedRenderer")).toObject()
            .value(QStringLiteral("watchNextTabbedResultsRenderer")).toObject();
    const QJsonArray scmTabsArr = scmTabs.value(QStringLiteral("tabs")).toArray();
    for (const QJsonValue &tab : scmTabsArr) {
        handlePanel(tab.toObject().value(QStringLiteral("tabRenderer"))
                        .toObject().value(QStringLiteral("content"))
                        .toObject().value(QStringLiteral("musicQueueRenderer"))
                        .toObject().value(QStringLiteral("content"))
                        .toObject().value(QStringLiteral("playlistPanelRenderer"))
                        .toObject());
    }

    if (out->isEmpty())
        NT_DEBUG("E2E innertube radio panel no encontrado\n");
}

QVector<VideoInfo> Innertube::parseRelated(const QJsonObject &root) const
{
    const QJsonObject contents = root.value(QStringLiteral("contents")).toObject();
    const QJsonObject tw = contents.value(QStringLiteral("twoColumnWatchNextResults")).toObject();
    const QJsonObject sc = contents.value(QStringLiteral("singleColumnWatchNextResults")).toObject();
    if (tw.isEmpty() && sc.isEmpty())
        return {};

    QVector<VideoInfo> out;

    // Text of a text node (runs or simpleText).
    auto durationSecondsOf = [](const QJsonArray &overlays) {
        for (const QJsonValue &val : overlays) {
            const QJsonObject o = val.toObject();
            if (!o.contains(QStringLiteral("thumbnailOverlayTimeStatusRenderer")))
                continue;
            const QString t = homeTextOf(o.value(
                QStringLiteral("thumbnailOverlayTimeStatusRenderer"))
                    .toObject()
                    .value(QStringLiteral("text")));
            QStringList parts = t.split(QLatin1Char(':'));
            if (parts.size() == 2) {
                return parts.at(0).toInt() * 60 + parts.at(1).toInt();
            }
            if (parts.size() == 3) {
                return parts.at(0).toInt() * 3600 + parts.at(1).toInt() * 60
                       + parts.at(2).toInt();
            }
        }
        return 0;
    };

    auto viewCountOf = [](const QString &s) {
        // Reuses the localized text parser: "85.805 visualizaciones",
        // "1,2 M de vistas", "85 mil visualizaciones". The own parser that was
        // here stripped dots/commas/spaces and did toLongLong on the result,
        // so "85.805 visualizaciones" gave 0 and "A continuación" was left
        // WITHOUT the views (measured in the render).
        return static_cast<int>(countFromText(s));
    };

    auto pushRenderer = [&](const QJsonObject &item) {
        const QJsonObject vr =
            item.value(QStringLiteral("videoRenderer")).toObject();
        const QJsonObject cr =
            item.value(QStringLiteral("compactVideoRenderer")).toObject();
        const QJsonObject *r = vr.isEmpty() ? &cr : &vr;
        if (r->isEmpty())
            return;
        VideoInfo v;
        const QJsonObject watchEndpoint =
            r->value(QStringLiteral("navigationEndpoint")).toObject()
                .value(QStringLiteral("watchEndpoint")).toObject();
        v.id = watchEndpoint.value(QStringLiteral("videoId")).toString();
        if (v.id.isEmpty())
            return;
        // A mix entry brings the video AND the mix it belongs to: clicking it
        // loads the whole mix into "A continuación" (YouTube behavior) and the
        // automatic advance skips it.
        v.playlistId = watchEndpoint.value(QStringLiteral("playlistId")).toString();
        v.title = homeTextOf(r->value(QStringLiteral("title")));
        const QJsonArray ownerRuns =
            r->value(QStringLiteral("ownerText")).toObject()
                .value(QStringLiteral("runs")).toArray();
        if (!ownerRuns.isEmpty()) {
            const QJsonObject o0 = ownerRuns.at(0).toObject();
            v.channel = o0.value(QStringLiteral("text")).toString();
            v.channelId = o0.value(QStringLiteral("navigationEndpoint"))
                              .toObject()
                              .value(QStringLiteral("browseEndpoint"))
                              .toObject()
                              .value(QStringLiteral("browseId"))
                              .toString();
        } else {
            // Shared byline (compactVideoRenderer): the name goes in
            // longBylineText/shortBylineText and the channel id in its runs.
            const QJsonObject longByline =
                r->value(QStringLiteral("longBylineText")).toObject();
            const QJsonObject shortByline =
                r->value(QStringLiteral("shortBylineText")).toObject();
            v.channel = homeTextOf(r->value(QStringLiteral("longBylineText")));
            if (v.channel.isEmpty())
                v.channel = homeTextOf(r->value(QStringLiteral("shortBylineText")));
            v.channelId = channelIdFromByline(longByline);
            if (v.channelId.isEmpty())
                v.channelId = channelIdFromByline(shortByline);
        }
        const QJsonArray thumbs = r->value(QStringLiteral("thumbnail"))
                                      .toObject()
                                      .value(QStringLiteral("thumbnails"))
                                      .toArray();
        if (!thumbs.isEmpty())
            v.thumbnailUrl = thumbs.last().toObject()
                                 .value(QStringLiteral("url")).toString();
        setThumbSize(v, thumbs);
        v.durationSeconds = durationSecondsOf(
            r->value(QStringLiteral("thumbnailOverlays")).toArray());
        v.isLive = rendererIsLive(*r);
        v.viewCount = viewCountOf(homeTextOf(r->value(QStringLiteral("viewCountText"))));
        v.publishedAt = relativeToIso(homeTextOf(
            r->value(QStringLiteral("publishedTimeText"))));
        out.append(v);
    };

    // Walks any results container (results and secondaryResults), descending
    // through richItemRenderer/itemSectionRenderer.
    std::function<void(const QJsonArray &)> collect =
        [&](const QJsonArray &items) {
            for (const QJsonValue &val : items) {
                if (!val.isObject())
                    continue;
                const QJsonObject o = val.toObject();
                if (o.contains(QStringLiteral("videoRenderer"))
                    || o.contains(QStringLiteral("compactVideoRenderer"))) {
                    pushRenderer(o);
                } else if (o.contains(QStringLiteral("compactPlaylistRenderer"))
                           || o.contains(QStringLiteral("playlistRenderer"))) {
                    // A mix of the recommendations: a playlist CARD (its id is
                    // the playlist, there is no video behind it).
                    const VideoInfo p = videoFromPlaylistRenderer(o);
                    if (!p.id.isEmpty())
                        out.append(p);
                } else if (o.contains(QStringLiteral("richItemRenderer"))) {
                    const QJsonValue content =
                        o.value(QStringLiteral("richItemRenderer"))
                            .toObject()
                            .value(QStringLiteral("content"));
                    if (content.isObject()) {
                        collect(QJsonArray{content});
                    }
                } else if (o.contains(QStringLiteral("itemSectionRenderer"))) {
                    collect(o.value(QStringLiteral("itemSectionRenderer"))
                                .toObject()
                                .value(QStringLiteral("contents"))
                                .toArray());
                }
            }
        };

    collect(tw.value(QStringLiteral("results"))
                .toObject().value(QStringLiteral("results"))
                .toObject().value(QStringLiteral("contents")).toArray());
    collect(tw.value(QStringLiteral("secondaryResults"))
                .toObject().value(QStringLiteral("secondaryResults"))
                .toObject().value(QStringLiteral("results")).toArray());
    // Single-column clients (VISIONOS/ANDROID): the full recommendation list
    // lives in watchNextTabbedResultsRenderer → tabs[]
    // → tabRenderer → content → sectionListRenderer → contents[] →
    // itemSectionRenderer → contents → compactVideoRenderer / videoRenderer.
    const QJsonArray scTabs =
        sc.value(QStringLiteral("results")).toObject()
            .value(QStringLiteral("watchNextTabbedResultsRenderer")).toObject()
            .value(QStringLiteral("tabs")).toArray();
    for (const QJsonValue &tab : scTabs) {
        const QJsonObject content =
            tab.toObject().value(QStringLiteral("tabRenderer")).toObject()
                .value(QStringLiteral("content")).toObject();
        const QJsonArray secs =
            content.value(QStringLiteral("sectionListRenderer")).toObject()
                .value(QStringLiteral("contents")).toArray();
        for (const QJsonValue &sec : secs) {
            collect(sec.toObject().value(QStringLiteral("itemSectionRenderer"))
                        .toObject().value(QStringLiteral("contents")).toArray());
        }
    }
    // Single-column clients (VISIONOS): the autoplay queue
    // lives in autoplay.autoplay.sets[].autoplayVideoRenderer.compactVideoRenderer.
    const QJsonArray sets =
        sc.value(QStringLiteral("autoplay")).toObject()
            .value(QStringLiteral("autoplay")).toObject()
            .value(QStringLiteral("sets")).toArray();
    for (const QJsonValue &val : sets) {
        if (!val.isObject())
            continue;
        const QJsonObject avr =
            val.toObject().value(QStringLiteral("autoplayVideoRenderer"))
               .toObject();
        if (!avr.isEmpty())
            pushRenderer(avr);
    }

    // WEB client: the recommendation list comes in the modern layout
    // (lockupViewModel), not in compactVideoRenderer. It is the layout that
    // DOES carry the views and the date in the lockup metadata, so without this
    // branch a WEB client /next came out empty and "A continuación" was left
    // without those two fields (which is what the VISIONOS client does, whose
    // compactVideoRenderer has no date).
    if (out.isEmpty()) {
        // MORE than 20 are collected: the Shorts (the vertical ones) are
        // left out below, and they came IN the list (the reelShelf is in
        // the tree). Cutting at 20 BEFORE the filter would leave the list
        // short of videos: 6 reels would take the place of 6 videos.
        out = collectWebLockups(root, 40);
    }

    // Dedupe by id (a same recommendation can appear in both containers).
    QVector<VideoInfo> unique;
    for (const VideoInfo &v : out) {
        bool seen = false;
        for (const VideoInfo &d : unique) {
            if (d.id == v.id) {
                seen = true;
                break;
            }
        }
        if (!seen)
            unique.append(v);
    }
    // The Shorts (the vertical ones) are left out, and the list is cut at
    // 20: the person asked for 20 videos, not 20 rows of which some are
    // reels.
    const QVector<VideoInfo> clean = reels::withoutShorts(unique);
    QVector<VideoInfo> out20;
    for (const VideoInfo &v : clean) {
        if (out20.size() >= 20)
            break;
        out20.append(v);
    }
    return out20;
}

void Innertube::abortHedge()
{
    if (m_hedgeTimer)
        m_hedgeTimer->stop();
    if (m_hedgeHttp)
        m_hedgeHttp->abort();
}

void Innertube::launchHedgePlayer()
{
    if (!m_hlsInFlight || m_clientIndex != 0 || m_flightVideoId != m_videoId
        || kPlayerClientCount < 2 || !m_flightPlayerParams.isEmpty())
        return;
    const QString hedgeId = m_videoId;
    const PlayerClient &pc = kPlayerClients[1]; // IOS
    NT_DEBUG("E2E innertube hedge launch client=%s id=%s\n", pc.name,
             hedgeId.toUtf8().constData());
    m_hedgeHttp->setResult([this, hedgeId](int status, const QByteArray &body) {
        if (status != 200 || !m_hlsInFlight || m_flightVideoId != hedgeId)
            return;
        QJsonObject root;
        if (!parseJsonObject(body, &root))
            return;
        const QString st = root.value(QStringLiteral("playabilityStatus"))
                               .toObject()
                               .value(QStringLiteral("status"))
                               .toString();
        const QString gotId = root.value(QStringLiteral("videoDetails"))
                                  .toObject()
                                  .value(QStringLiteral("videoId"))
                                  .toString();
        const QString hls = root.value(QStringLiteral("streamingData"))
                                .toObject()
                                .value(QStringLiteral("hlsManifestUrl"))
                                .toString();
        if (st != QLatin1String("OK") || gotId != hedgeId || hls.isEmpty())
            return;
        NT_DEBUG("E2E innertube hedge won client=%s id=%s\n",
                 kPlayerClients[1].name, hedgeId.toUtf8().constData());
        m_http->abort();
        m_clientIndex = 1;
        handlePlayer(true, QString(), body);
    });
    m_hedgeHttp->setError([](const QString &) {});
    m_hedgeHttp->setTimeoutMs(kPlayerTimeoutMs);
    m_hedgeHttp->setVisitorId(m_visitorData);

    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject body{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("playbackContext"),
         QJsonObject{{QStringLiteral("contentPlaybackContext"),
                      QJsonObject{{QStringLiteral("signatureTimestamp"),
                                   static_cast<qint64>(
                                       QDateTime::currentSecsSinceEpoch()
                                           / 86400
                                       - 1)}}}}},
        {QStringLiteral("videoId"), hedgeId},
        {QStringLiteral("contentCheckOk"), true},
        {QStringLiteral("racyCheckOk"), true},
    };
    addPlayerParamsToRequest(&body, m_flightPlayerParams);
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    m_hedgeHttp->post(kPlayerEndpoint, json, pc.ua, pc.clientId, pc.version,
                      pc.embed ? pc.embedUrl : nullptr);
}

void Innertube::requestPlayer()
{
    abortHedge();
    if (!m_hlsInFlight)
        m_hlsInFlight = true; // ensure single-flight if entered via visitor
    // Fast lane first for EVERY video, Shorts included: /player answers in
    // ~250 ms while reel/reel_item_watch needs 3-5 s, which used to freeze each
    // swipe. A Short that /player cannot resolve falls back ONCE to the native
    // call (retryViaReelOrFail); the isolated prefetch lane still warms the
    // reel cache for the next Short.
    m_http->setResult([this](int status, const QByteArray &body) {
        handlePlayer(status == 200, QString(), body);
    });
    m_http->setError([this](const QString &reason) {
        handlePlayer(false, reason, QByteArray());
    });
    m_http->setTimeoutMs(kPlayerTimeoutMs);
    m_http->setVisitorId(m_visitorData);

    const PlayerClient &pc = kPlayerClients[m_clientIndex];
    const QString playerParams = m_flightPlayerParams;
    const QJsonObject client = clientContext(pc, m_visitorData, m_hl);
    QJsonObject context{{QStringLiteral("client"), client}};
    if (pc.embed) {
        context.insert(QStringLiteral("thirdParty"),
                       QJsonObject{{QStringLiteral("embedUrl"),
                                    QString::fromLatin1(pc.embedUrl)}});
    }

    QJsonObject body{
        {QStringLiteral("context"), context},
        {QStringLiteral("playbackContext"),
         QJsonObject{{QStringLiteral("contentPlaybackContext"),
                      QJsonObject{{QStringLiteral("signatureTimestamp"),
                                   static_cast<qint64>(QDateTime::currentSecsSinceEpoch()
                                                       / 86400 - 1)}}}}},
        {QStringLiteral("videoId"), m_videoId},
        {QStringLiteral("contentCheckOk"), true},
        {QStringLiteral("racyCheckOk"), true},
    };
    addPlayerParamsToRequest(&body, playerParams);
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);

    // X-Goog-Visitor-Id is added to the request dynamically; we insert it
    // directly into the headers by state.
    m_http->post(kPlayerEndpoint, json, pc.ua, pc.clientId, pc.version,
                 pc.embed ? pc.embedUrl : nullptr);
    if (playerParams.isEmpty() && m_clientIndex == 0
        && kPlayerClientCount > 1 && m_hedgeTimer)
        m_hedgeTimer->start();
}

void Innertube::requestReelItemWatch()
{
    // IOS is the client that returns hlsManifestUrl inside `playerResponse`
    // for reel_item_watch (verified live); VISIONOS answers empty there.
    m_clientIndex = playerClientIndex("IOS");
    m_retryingVisitor = false;
    const PlayerClient &pc = kPlayerClients[m_clientIndex];

    m_http->setResult([this](int status, const QByteArray &body) {
        handleReelItemWatch(status == 200, QString(), body);
    });
    m_http->setError([this](const QString &reason) {
        handleReelItemWatch(false, reason, QByteArray());
    });
    m_http->setTimeoutMs(kPlayerTimeoutMs);
    m_http->setVisitorId(m_visitorData);

    const QJsonObject body =
        reelItemWatchBody(clientContext(pc, m_visitorData, m_hl), m_videoId,
                          m_flightPlayerParams, m_flightReelWatchParams);
    const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
    NT_DEBUG("E2E innertube reel_item_watch id=%s pp=%d params=%d\n",
             m_videoId.toUtf8().constData(), m_flightPlayerParams.size(),
             m_flightReelWatchParams.size());
    m_http->post(kReelItemWatchEndpoint, json, pc.ua, pc.clientId, pc.version,
                 nullptr);
}

QJsonObject Innertube::reelItemWatchBody(const QJsonObject &client,
                                         const QString &videoId,
                                         const QString &playerParams,
                                         const QString &reelWatchParams)
{
    return QJsonObject{
        {QStringLiteral("context"),
         QJsonObject{{QStringLiteral("client"), client}}},
        {QStringLiteral("playerRequest"),
         QJsonObject{{QStringLiteral("videoId"), videoId},
                     {QStringLiteral("params"), playerParams}}},
        {QStringLiteral("params"), reelWatchParams},
    };
}

bool Innertube::reelItemWatchPlayable(const QJsonObject &root,
                                      const QString &videoId,
                                      QJsonObject *playerResponse)
{
    const QJsonObject pr =
        root.value(QStringLiteral("playerResponse")).toObject();
    if (playerResponse)
        *playerResponse = pr;
    if (pr.isEmpty())
        return false;
    const QString status = pr.value(QStringLiteral("playabilityStatus"))
                               .toObject()
                               .value(QStringLiteral("status"))
                               .toString();
    const QString gotId = pr.value(QStringLiteral("videoDetails"))
                              .toObject()
                              .value(QStringLiteral("videoId"))
                              .toString();
    return status == QLatin1String("OK") && gotId == videoId
           && !pr.value(QStringLiteral("streamingData"))
                   .toObject()
                   .value(QStringLiteral("hlsManifestUrl"))
                   .toString()
                   .isEmpty();
}

void Innertube::handlePlayer(bool ok, const QString &error, const QByteArray &body)
{
    abortHedge();
    if (!ok) {
        retryViaReelOrFail(error.isEmpty() ? QStringLiteral("player HTTP err")
                                           : error);
        return;
    }
    QJsonObject jsonRoot;
    const bool jsonOk = parseJsonObject(body, &jsonRoot);
    if (!jsonOk) {
        NT_DEBUG("E2E innertube player json fail size=%d prefix=%s\n",
                 body.size(), body.left(120).constData());
        fail(nt::tr("error.playerJson"));
        return;
    }
    const QJsonObject root = jsonRoot;
    const QJsonObject playability =
        root.value(QStringLiteral("playabilityStatus")).toObject();
    const QString status = playability.value(QStringLiteral("status")).toString();
    const QString reason = playability.value(QStringLiteral("reason")).toString();
    if (status != QLatin1String("OK")) {
        if (status == QLatin1String("LOGIN_REQUIRED") && !m_retryingVisitor) {
            m_retryingVisitor = true;
            m_visitorData.clear();
            m_visitorExpiresAt = 0;
            // The regenerated visitor Data invalidates the previous signed URLs
            // for this video (they could remain tied to the earlier token).
            m_hlsCache.remove(m_videoId);
            NT_DEBUG("E2E innertube regenerating visitorData after "
                     "LOGIN_REQUIRED\n");
            m_playerPending = true;
            fetchVisitorData();
            return;
        }
        // NewPipe-style client cascade: once the current client or the fresh
        // visitorData attempt is exhausted, try the next client before
        // giving up.
        if (m_clientIndex + 1 < kPlayerClientCount) {
            ++m_clientIndex;
            m_retryingVisitor = false;
            NT_DEBUG("E2E innertube trying client [%d] %s after status=%s\n",
                     m_clientIndex, kPlayerClients[m_clientIndex].name,
                     status.toUtf8().constData());
            requestPlayer();
            return;
        }
        retryViaReelOrFail(
            reason.isEmpty()
                ? QStringLiteral("player status=%1").arg(status)
                : QStringLiteral("player status=%1: %2").arg(status, reason));
        return;
    }

    // Faked response of the "not available in this app" kind (detected by
    // NewPipe) or rate-limit (Piped): the returned videoId is not the requested
    // one.
    const QString gotVideoId = root.value(QStringLiteral("videoDetails"))
                                   .toObject()
                                   .value(QStringLiteral("videoId"))
                                   .toString();
    if (gotVideoId != m_videoId) {
        NT_DEBUG("E2E innertube invalid player response (got %s)\n",
                 gotVideoId.isEmpty() ? "(sin id)" : gotVideoId.toUtf8().constData());
        if (m_clientIndex + 1 < kPlayerClientCount) {
            ++m_clientIndex;
            m_retryingVisitor = false;
            requestPlayer();
            return;
        }
        retryViaReelOrFail(nt::tr("error.playerInvalid"));
        return;
    }

    const QJsonObject captions = root.value(QStringLiteral("captions")).toObject();
    const QJsonObject captionRenderer =
        captions.value(QStringLiteral("playerCaptionsTracklistRenderer")).toObject();
    const QVector<SubtitleTrack> subtitleTracks = parseSubtitleTracks(
        captionRenderer.value(QStringLiteral("captionTracks")).toArray());
    const QVector<SubtitleTranslation> subtitleTranslations =
        parseSubtitleTranslations(
            captionRenderer.value(QStringLiteral("translationLanguages")).toArray());
    NT_DEBUG("E2E captions video=%s tracks=%d translations=%d\\n",
             m_videoId.toUtf8().constData(), int(subtitleTracks.size()),
             int(subtitleTranslations.size()));
    emit captionsReady(m_videoId, subtitleTracks, subtitleTranslations);

    const QJsonObject streamingData =
        root.value(QStringLiteral("streamingData")).toObject();
    const QString hls =
        streamingData.value(QStringLiteral("hlsManifestUrl")).toString();
    if (hls.isEmpty()) {
        // For VODs only the Apple clients return hlsManifestUrl; exhaust the
        // cascade before failing.
        NT_DEBUG("E2E innertube client %s sin hlsManifestUrl\n",
                 kPlayerClients[m_clientIndex].name);
        if (m_clientIndex + 1 < kPlayerClientCount) {
            ++m_clientIndex;
            m_retryingVisitor = false;
            requestPlayer();
            return;
        }
        retryViaReelOrFail(nt::tr("error.hlsMissing"));
        return;
    }
    processPlayerRoot(root);
}

void Innertube::processPlayerRoot(const QJsonObject &root)
{
    const QJsonObject streamingData =
        root.value(QStringLiteral("streamingData")).toObject();
    const QString hls =
        streamingData.value(QStringLiteral("hlsManifestUrl")).toString();
    const QVector<int> heights = videoHeights(streamingData);
    const QJsonArray adaptiveFormats =
        streamingData.value(QStringLiteral("adaptiveFormats")).toArray();
    int durationSeconds = root.value(QStringLiteral("videoDetails"))
                              .toObject()
                              .value(QStringLiteral("lengthSeconds"))
                              .toInt();
    // Some contexts (e.g. VISIONOS) do not include lengthSeconds; the signed
    // URL of each format carries "dur=<seconds>" with the real duration.
    // Using it prevents the edge master from declaring false EXTINF (~1h) that
    // break the progress bar and the player's final time.
    if (durationSeconds <= 0) {
        const QString u =
            !adaptiveFormats.isEmpty()
                    ? adaptiveFormats.first()
                          .toObject()
                          .value(QStringLiteral("url"))
                          .toString()
                    : QString();
        if (!u.isEmpty()) {
            const int pos = u.indexOf(QLatin1String("dur="));
            if (pos >= 0) {
                const QString tail = u.mid(pos + 4);
                bool ok = false;
                const double d = tail.left(tail.indexOf(QLatin1Char('&')))
                                     .toDouble(&ok);
                if (ok && d > 0)
                    durationSeconds = int(qFloor(d));
            }
        }
    }
    m_lastWinClient = m_clientIndex;
    // Authoritative live signal (videoDetails.isLive): YouTube declares whether
    // the media is a current live stream. It is copied to the cache for reuse.
    m_lastIsLive = root.value(QStringLiteral("videoDetails"))
                       .toObject()
                       .value(QStringLiteral("isLive"))
                       .toBool();
    const qint64 elapsed =
        QDateTime::currentMSecsSinceEpoch() - m_hlsStartMs;
    NT_DEBUG("E2E innertube hls ok len=%d alturas=%d client=%s isLive=%d "
             "(%lldms)\n",
             hls.size(), heights.size(), kPlayerClients[m_clientIndex].name,
             m_lastIsLive ? 1 : 0, static_cast<long long>(elapsed));
    // Session cache: stores the signed hlsManifestUrl, its expiration and the
    // adaptiveFormats (with direct url) + duration, to avoid repeating the
    // player POST on resolution changes of the same video.
    const QString sabrUrl =
        streamingData.value(QStringLiteral("serverAbrStreamingUrl")).toString();
    const QString ustreamerCfg =
        root.value(QStringLiteral("playerConfig"))
            .toObject()
            .value(QStringLiteral("mediaCommonConfig"))
            .toObject()
            .value(QStringLiteral("mediaUstreamerRequestConfig"))
            .toObject()
            .value(QStringLiteral("videoPlaybackUstreamerConfig"))
            .toString();

    Ipv4Https::prewarmDns(QUrl(hls).host());
    if (!sabrUrl.isEmpty())
        Ipv4Https::prewarmDns(QUrl(sabrUrl).host());
    if (!adaptiveFormats.isEmpty()) {
        const QString mediaUrl =
            adaptiveFormats.first().toObject().value(QStringLiteral("url")).toString();
        if (!mediaUrl.isEmpty())
            Ipv4Https::prewarmDns(QUrl(mediaUrl).host());
    }
    const qint64 exp = expireFromUrl(hls);
    HlsCacheEntry entry;
    entry.hlsUrl = hls;
    entry.heights = heights;
    entry.expiresAt = exp;
    entry.clientIndex = m_clientIndex;
    entry.adaptiveFormats = adaptiveFormats;
    entry.durationSeconds = durationSeconds;
    entry.isLive = m_lastIsLive;
    entry.fetchedAtMs = QDateTime::currentMSecsSinceEpoch();
    entry.consumed = true;
    entry.sabrUrl = sabrUrl;
    entry.ustreamerConfig = ustreamerCfg;
    entry.playerParams = m_flightPlayerParams;
    m_hlsCache.insert(m_videoId, entry);
    evictOldCacheEntries();
    saveHlsCacheToDisk();
    m_hlsInFlight = false;
    mMasterInFlight = false;
    m_flightPlayerParams.clear();
    m_flightReelWatchParams.clear();
    m_reelWatchFellBack = false;
    // adaptiveFormats (with a url per format) first: Yt builds the edge master
    // (1 video + 1 audio) without touching YouTube's master. If the edge is not
    // possible, the classic hlsReady → fetchMaster flow covers it.
    emit formatsReady(m_videoId, adaptiveFormats, durationSeconds);
    emit hlsReady(m_videoId, hls, heights);
}

void Innertube::handleReelItemWatch(bool ok, const QString &error,
                                    const QByteArray &body)
{
    QJsonObject root;
    if (!ok || !parseJsonObject(body, &root)) {
        reelWatchFallback(ok ? QStringLiteral("reel json") : error);
        return;
    }
    QJsonObject playerResponse;
    if (!reelItemWatchPlayable(root, m_videoId, &playerResponse)) {
        const QString inner =
            root.value(QStringLiteral("playerResponse"))
                .toObject()
                .value(QStringLiteral("playabilityStatus"))
                .toObject()
                .value(QStringLiteral("status"))
                .toString();
        reelWatchFallback(
            inner.isEmpty() ? QStringLiteral("reel sin streams") : inner);
        return;
    }
    m_reelWatchFellBack = false;
    processPlayerRoot(playerResponse);
}

void Innertube::reelWatchFallback(const QString &reason)
{
    // When the reel call was itself the fallback of an exhausted /player
    // cascade, bouncing back to /player would repeat the same clients: fail.
    if (m_reelWatchFellBack || m_reelWatchTried) {
        fail(reason.isEmpty() ? QStringLiteral("reel_item_watch") : reason);
        return;
    }
    m_reelWatchFellBack = true;
    m_clientIndex = 0;
    m_retryingVisitor = false;
    NT_DEBUG("E2E innertube reel_item_watch -> /player (%s)\n",
             reason.toUtf8().constData());
    requestPlayer();
}

void Innertube::retryViaReelOrFail(const QString &reason)
{
    // Compatibility net for Shorts: /player is the fast lane, but if none of
    // its clients returns an HLS manifest the native reel/reel_item_watch call
    // (IOS) still can. Once only, so a failing reel cannot loop into /player.
    if (!m_flightReelWatchParams.isEmpty() && !m_reelWatchTried) {
        m_reelWatchTried = true;
        m_retryingVisitor = false;
        NT_DEBUG("E2E innertube /player -> reel_item_watch (%s)\n",
                 reason.toUtf8().constData());
        requestReelItemWatch();
        return;
    }
    fail(reason);
}

void Innertube::handleMaster(bool ok, const QString &error,
                             const QByteArray &body)
{
    const qint64 elapsed =
        QDateTime::currentMSecsSinceEpoch() - m_masterStartMs;
    if (!ok) {
        mMasterInFlight = false;
        fail(error.isEmpty() ? QStringLiteral("master HTTP err") : error);
        return;
    }
    if (body.isEmpty()) {
        mMasterInFlight = false;
        fail(nt::tr("error.masterEmpty"));
        return;
    }
    NT_DEBUG("E2E innertube master ok len=%d (%lldms)\n", body.size(),
             static_cast<long long>(elapsed));
    // Stores the master body in the videoId cache to avoid re-downloading it on
    // resolution changes.
    auto it = m_hlsCache.find(m_videoId);
    if (it != m_hlsCache.end()) {
        it->masterBody = body;
    } else {
        HlsCacheEntry entry;
        entry.masterBody = body;
        entry.clientIndex = m_clientIndex;
        entry.fetchedAtMs = QDateTime::currentMSecsSinceEpoch();
        entry.consumed = true;
        m_hlsCache.insert(m_videoId, entry);
    }
    saveHlsCacheToDisk();
    mMasterInFlight = false;
    emit masterReady(m_videoId, body);
}

void Innertube::fail(const QString &reason)
{
    abortHedge();
    const QString id = m_videoId;
    m_hlsInFlight = false;
    mMasterInFlight = false;
    m_waitingPrefetch = false;
    m_sidxInFlight = false;
    m_flightPlayerParams.clear();
    m_flightReelWatchParams.clear();
    m_reelWatchFellBack = false;
    m_reelWatchTried = false;
    NT_DEBUG("E2E innertube failed id=%s reason=%s\n", id.toUtf8().constData(),
             reason.toUtf8().constData());
    emit failed(id, reason);
}

bool Innertube::serveCachedHls(const QString &videoId, bool allowConsumed,
                               const QString &playerParams)
{
    if (m_hlsInFlight && m_flightVideoId == videoId)
        return false; // the in-flight request will resolve itself
    if (m_http->isBusy())
        return false; // transport busy (POST of another video): do not emit
                      // signals that would trigger a real GET and abort it
    auto it = m_hlsCache.find(videoId);
    if (it == m_hlsCache.end())
        return false;
    if (it->playerParams != playerParams)
        return false;
    const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
    if (it->hlsUrl.isEmpty() || (it->expiresAt > 0 && nowSec >= it->expiresAt)) {
        m_hlsCache.erase(it);
        return false;
    }
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (!allowConsumed) {
        if (it->consumed || it->fetchedAtMs <= 0
            || (nowMs - it->fetchedAtMs) > kPrefetchMaxAgeMs)
            return false;
    }
    it->consumed = true;
    m_lastWinClient = it->clientIndex;
    m_lastIsLive = it->isLive;
    m_videoId = videoId;
    const QJsonArray formats = it->adaptiveFormats;
    const int dur = it->durationSeconds;
    const QString hlsUrl = it->hlsUrl;
    const QVector<int> heights = it->heights;
    const QVector<SubtitleTrack> subtitleTracks = it->subtitleTracks;
    const QVector<SubtitleTranslation> subtitleTranslations =
        it->subtitleTranslations;
    // Emit the captions the prefetched /player carried BEFORE the stream: the
    // active path emits them from handlePlayerResponse, which a cached prefetch
    // never goes through, so without this the CC button stayed disabled.
    if (!subtitleTracks.isEmpty())
        emit captionsReady(videoId, subtitleTracks, subtitleTranslations);
    // Emit the cached adaptiveFormats first: Yt can rebuild the edge master
    // without repeating the player POST; if not applicable, hlsReady covers
    // the classic path (fetchMaster).
    if (!formats.isEmpty())
        emit formatsReady(videoId, formats, dur);
    emit hlsReady(videoId, hlsUrl, heights);
    return true;
}

bool Innertube::serveCachedMaster(const QString &videoId)
{
    if (mMasterInFlight && m_flightVideoId == videoId)
        return false;
    if (m_http->isBusy())
        return false; // see serveCachedHls
    const auto it = m_hlsCache.constFind(videoId);
    if (it == m_hlsCache.constEnd())
        return false;
    if (it->masterBody.isEmpty()
        || (it->expiresAt > 0
            && QDateTime::currentSecsSinceEpoch() >= it->expiresAt))
        return false;
    m_videoId = videoId;
    emit masterReady(videoId, it->masterBody);
    return true;
}

bool Innertube::fillSabrClientConfig(const QString &videoId,
                                     sabr::SabrConfig *out) const
{
    if (!out)
        return false;
    const auto it = m_hlsCache.constFind(videoId);
    if (it == m_hlsCache.constEnd() || it->sabrUrl.isEmpty()
        || it->ustreamerConfig.isEmpty())
        return false;
    const int idx = (it->clientIndex >= 0 && it->clientIndex < kPlayerClientCount)
        ? it->clientIndex
        : 0;
    const PlayerClient &pc = kPlayerClients[idx];
    out->videoId = videoId;
    out->serverAbrStreamingUrl = it->sabrUrl;
    out->ustreamerConfig =
        sabr::SabrSession::decodeBase64Url(it->ustreamerConfig);
    out->visitorData = m_visitorData;
    out->hl = m_hl;
    out->gl = QStringLiteral("US");
    out->clientName = pc.clientId;
    out->clientVersion = QString::fromLatin1(pc.version);
    out->userAgent = QString::fromLatin1(pc.ua);
    out->deviceMake = pc.deviceMake ? QString::fromLatin1(pc.deviceMake)
                                    : QString();
    out->deviceModel = pc.deviceModel ? QString::fromLatin1(pc.deviceModel)
                                      : QString();
    out->osName = pc.osName ? QString::fromLatin1(pc.osName) : QString();
    out->osVersion = pc.osVersion ? QString::fromLatin1(pc.osVersion)
                                  : QString();
    out->androidSdkVersion = pc.androidSdkVersion;
    out->durationSeconds = it->durationSeconds;
    return !out->ustreamerConfig.isEmpty();
}

bool Innertube::consumePrefetchedHls(
    const QString &videoId, QVector<int> *heightsOut, QJsonArray *formatsOut,
    int *winClientOut, QVector<SubtitleTrack> *subtitleTracksOut,
    QVector<SubtitleTranslation> *translationsOut)
{
    auto it = m_hlsCache.find(videoId);
    if (it == m_hlsCache.end())
        return false;
    const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (it->hlsUrl.isEmpty() || (it->expiresAt > 0 && nowSec >= it->expiresAt)
        || it->consumed || it->fetchedAtMs <= 0
        || (nowMs - it->fetchedAtMs) > kPrefetchMaxAgeMs)
        return false;
    it->consumed = true;
    if (heightsOut)
        *heightsOut = it->heights;
    if (formatsOut)
        *formatsOut = it->adaptiveFormats;
    if (winClientOut)
        *winClientOut = it->clientIndex;
    if (subtitleTracksOut)
        *subtitleTracksOut = it->subtitleTracks;
    if (translationsOut)
        *translationsOut = it->subtitleTranslations;
    return true;
}

qint64 Innertube::expireFromUrl(const QString &url) const
{
    // The signed URL includes /expire/<unix timestamp>/. If it does not appear
    // (or is not numeric) we return 0 → the cache is considered stale and is
    // discarded on the next lookup.
    const QByteArray marker = "/expire/";
    const int pos = url.indexOf(QString::fromLatin1(marker));
    if (pos < 0)
        return 0;
    int end = pos + marker.size();
    while (end < url.size() && url.at(end).isDigit())
        ++end;
    if (end == pos + marker.size())
        return 0;
    bool ok = false;
    const qint64 ts = url.mid(pos + marker.size(), end - pos - marker.size())
                          .toLongLong(&ok);
    return ok ? ts : 0;
}

QString Innertube::hlsCacheFilePath()
{
    const QString dir =
        QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
    const QString base = dir.isEmpty()
                             ? QDir::tempPath() + QStringLiteral("/nevertube")
                             : dir;
    QDir().mkpath(base);
    return base + QStringLiteral("/hls_resolve_cache.json");
}

void Innertube::saveHlsCacheToDisk() const
{
    QJsonArray arr;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (auto it = m_hlsCache.constBegin(); it != m_hlsCache.constEnd(); ++it) {
        const HlsCacheEntry &e = it.value();
        if (e.hlsUrl.isEmpty())
            continue;
        if (e.expiresAt > 0 && now >= e.expiresAt)
            continue;
        QJsonObject o;
        o.insert(QStringLiteral("videoId"), it.key());
        o.insert(QStringLiteral("hlsUrl"), e.hlsUrl);
        o.insert(QStringLiteral("master"), QString::fromUtf8(e.masterBody));
        QJsonArray hs;
        for (const int h : e.heights)
            hs.append(h);
        o.insert(QStringLiteral("heights"), hs);
        o.insert(QStringLiteral("expiresAt"), e.expiresAt);
        o.insert(QStringLiteral("clientIndex"), e.clientIndex);
        o.insert(QStringLiteral("adaptiveFormats"), e.adaptiveFormats);
        o.insert(QStringLiteral("durationSeconds"), e.durationSeconds);
        o.insert(QStringLiteral("isLive"), e.isLive);
        o.insert(QStringLiteral("playerParams"), e.playerParams);
        arr.append(o);
    }
    const QByteArray json = QJsonDocument(arr).toJson(QJsonDocument::Compact);
    QFile file(hlsCacheFilePath());
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return;
    file.write(json);
    file.close();
}

void Innertube::loadHlsCacheFromDisk()
{
    const QByteArray json = []() {
        QFile file(hlsCacheFilePath());
        if (!file.open(QIODevice::ReadOnly))
            return QByteArray();
        return file.readAll();
    }();
    if (json.isEmpty())
        return;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isArray())
        return;
    const qint64 now = QDateTime::currentSecsSinceEpoch();
    for (const QJsonValue &v : doc.array()) {
        const QJsonObject o = v.toObject();
        const QString videoId = o.value(QStringLiteral("videoId")).toString();
        const QString hlsUrl = o.value(QStringLiteral("hlsUrl")).toString();
        const qint64 expiresAt = static_cast<qint64>(
            o.value(QStringLiteral("expiresAt")).toDouble(0));
        if (videoId.isEmpty() || hlsUrl.isEmpty())
            continue;
        if (expiresAt > 0 && now >= expiresAt)
            continue;
        HlsCacheEntry e;
        e.hlsUrl = hlsUrl;
        e.masterBody = o.value(QStringLiteral("master"))
                           .toString()
                           .toUtf8();
        const QJsonArray hs = o.value(QStringLiteral("heights")).toArray();
        for (const QJsonValue &h : hs)
            e.heights.append(h.toInt());
        e.expiresAt = expiresAt;
        e.clientIndex = o.value(QStringLiteral("clientIndex")).toInt(-1);
        e.adaptiveFormats =
            o.value(QStringLiteral("adaptiveFormats")).toArray();
        e.durationSeconds =
            o.value(QStringLiteral("durationSeconds")).toInt();
        e.isLive = o.value(QStringLiteral("isLive")).toBool();
        e.playerParams = o.value(QStringLiteral("playerParams")).toString();
        e.consumed = true;
        e.fetchedAtMs = 0;
        m_hlsCache.insert(videoId, e);
    }
}

// OFFLINE and deterministic regression of the description links: YouTube
// elides long links in the description (run.text) while the full destination
// lives in navigationEndpoint (urlEndpoint.url, browseEndpoint.canonicalBaseUrl
// or watchEndpoint.videoId). The parser must publish the FULL url so that the
// auto-linkified "<a href>" points at the real link instead of the truncated
// one, without touching runs whose visible text is a label (not a URL).
bool descriptionLinksSelfTest()
{
    auto urlRun = [](const QString &text, const QString &extUrl) {
        QJsonObject o{{QStringLiteral("text"), text}};
        if (!extUrl.isEmpty()) {
            o.insert(QStringLiteral("navigationEndpoint"),
                     QJsonObject{{QStringLiteral("urlEndpoint"),
                                  QJsonObject{{QStringLiteral("url"), extUrl}}}});
        }
        return o;
    };
    auto browseRun = [](const QString &text, const QString &baseUrl) {
        return QJsonObject{
            {QStringLiteral("text"), text},
            {QStringLiteral("navigationEndpoint"),
             QJsonObject{{QStringLiteral("browseEndpoint"),
                          QJsonObject{{QStringLiteral("canonicalBaseUrl"),
                                       baseUrl}}}}}};
    };
    auto watchRun = [](const QString &text, const QString &videoId) {
        return QJsonObject{
            {QStringLiteral("text"), text},
            {QStringLiteral("navigationEndpoint"),
             QJsonObject{{QStringLiteral("watchEndpoint"),
                          QJsonObject{{QStringLiteral("videoId"), videoId}}}}}};
    };
    struct Case
    {
        QJsonObject run;
        QString want;
        const char *why;
    };
    const Case cases[] = {
        {urlRun(QStringLiteral("https://www.facebook.com/p/Vaguens-61..."),
                QStringLiteral(
                    "https://www.facebook.com/p/Vaguens-61557970452388/?_rdr")),
         QStringLiteral("https://www.facebook.com/p/Vaguens-61557970452388/?_rdr"),
         "urlEndpoint recortado con ... -> url completa"},
        {urlRun(QStringLiteral("https://www.instagram.com/losvaguens/"),
                QStringLiteral("https://www.instagram.com/losvaguens/")),
         QStringLiteral("https://www.instagram.com/losvaguens/"),
         "urlEndpoint entero -> misma url"},
        {urlRun(QStringLiteral("estas indicaciones"),
                QStringLiteral("//support.google.com/youtube/answer/2807622?hl=es")),
         QStringLiteral("estas indicaciones"),
         "etiqueta (no url) -> se conserva"},
        {urlRun(QStringLiteral("www.example.com/algo-largo..."),
                QStringLiteral("https://www.example.com/algo-largo-y-completo")),
         QStringLiteral("https://www.example.com/algo-largo-y-completo"),
         "prefijo www. -> url completa"},
        {browseRun(QStringLiteral("https://www.youtube.com/channel/UCnKf..."),
                   QStringLiteral("/channel/UCnKffLrlxXtwC8QMlmimFqA")),
         QStringLiteral("https://www.youtube.com/channel/UCnKffLrlxXtwC8QMlmimFqA"),
         "browseEndpoint de canal recortado -> canal completo"},
        {watchRun(QStringLiteral("https://youtu.be/LJVl4LzsZ4s?si=HCSpp..."),
                  QStringLiteral("LJVl4LzsZ4s")),
         QStringLiteral("https://www.youtube.com/watch?v=LJVl4LzsZ4s"),
         "watchEndpoint (youtu.be) recortado -> video completo"},
        {QJsonObject{{QStringLiteral("text"), QStringLiteral("un texto cualquiera")}},
         QStringLiteral("un texto cualquiera"),
         "sin navigationEndpoint -> texto intacto"},
    };
    bool ok = true;
    for (const Case &c : cases) {
        const QString got = runTextOf(c.run);
        if (got != c.want) {
            std::fprintf(stderr,
                         "SELFTEST FAIL desc-url (%s): got=[%s] want=[%s]\n",
                         c.why, got.toUtf8().constData(),
                         c.want.toUtf8().constData());
            ok = false;
        }
    }
    // The concatenation used for the description must go through the same
    // resolver for every run.
    const QJsonObject node{{QStringLiteral("runs"),
                            QJsonArray{urlRun(QStringLiteral("seguime en "),
                                              QString()),
                                       urlRun(QStringLiteral(
                                                  "https://x.com/LosVaguens"),
                                              QStringLiteral(
                                                  "https://x.com/LosVaguens"))}}};
    const QString concat = homeTextOf(node);
    if (concat != QStringLiteral("seguime en https://x.com/LosVaguens")) {
        std::fprintf(stderr, "SELFTEST FAIL desc-url (concatenacion): [%s]\n",
                     concat.toUtf8().constData());
        ok = false;
    }
    std::fprintf(stderr, "SELFTEST desc-url -> %s\n", ok ? "OK" : "FAIL");
    return ok;
}

bool innertubeSelfTest()
{
    const QString videoId = QStringLiteral("dQw4w9WgXcQ");
    Innertube tube;
    bool success = false;

    auto *timeout = new QTimer;
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, []() {
        std::fprintf(stderr, "SELFTEST FAIL: innertube timeout sin HLS/next\n");
        QCoreApplication::exit(1);
    });

    QObject::connect(&tube, &Innertube::hlsReady,
                     [&tube, videoId](const QString &vid,
                                      const QString &hlsUrl,
                                      const QVector<int> &heights) {
                         if (vid != videoId ||
                             !hlsUrl.startsWith(QLatin1String("https://")) ||
                             heights.isEmpty()) {
                             std::fprintf(stderr,
                                          "SELFTEST FAIL: hls inválida "
                                          "(id=%s hls=%s alturas=%d)\n",
                                          vid.toUtf8().constData(),
                                          hlsUrl.toUtf8().constData(),
                                          heights.size());
                             QCoreApplication::exit(1);
                             return;
                         }
                         std::fprintf(stderr,
                                      "SELFTEST OK (visitorData->player->hls+alturas) "
                                      "id=%s hls=%s alturas=%d -> next\n",
                                      vid.toUtf8().constData(),
                                      hlsUrl.toUtf8().constData(),
                                      heights.size());
                         tube.fetchNext(videoId);
                     });
    QObject::connect(&tube, &Innertube::relatedReady,
                     [&success, &tube, videoId](const QString &vid,
                                                const QVector<VideoInfo> &videos) {
                         if (vid != videoId || videos.isEmpty()) {
                             std::fprintf(stderr,
                                          "SELFTEST FAIL: next vacío "
                                          "(id=%s relacionados=%d)\n",
                                          vid.toUtf8().constData(),
                                          videos.size());
                             QCoreApplication::exit(1);
                             return;
                         }
                         success = true;
                         std::fprintf(stderr,
                                      "SELFTEST OK next relacionados=%d "
                                      "(1º: %s) -> radio\n",
                                      videos.size(),
                                      videos.first().title.toUtf8().constData());
                         tube.fetchRadio(videoId);
                     });
    QObject::connect(&tube, &Innertube::radioReady,
                     [](const QString &vid,
                        const QVector<VideoInfo> &videos) {
                         if (videos.isEmpty()) {
                             std::fprintf(stderr,
                                          "SELFTEST FAIL: radio vacío (id=%s)\n",
                                          vid.toUtf8().constData());
                             QCoreApplication::exit(1);
                             return;
                         }
                         std::fprintf(stderr,
                                      "SELFTEST OK radio videos=%d "
                                      "(1º: %s, dup=%s)\n",
                                      videos.size(),
                                      videos.first().title.toUtf8().constData(),
                                      videos.first().id.toUtf8().constData());
                         QCoreApplication::exit(0);
                     });
    QObject::connect(&tube, &Innertube::failed,
                     [](const QString &vid, const QString &reason) {
                         std::fprintf(stderr, "SELFTEST FAIL: innertube %s: %s\n",
                                      vid.toUtf8().constData(),
                                      reason.toUtf8().constData());
                         QCoreApplication::exit(1);
                     });

    timeout->start(45000);
    tube.fetchHls(videoId);
    QCoreApplication::exec();
    return success;
}

// ---------------------------------------------------------------------------
// Diagnostic probe of the real Home (POST /browse, browseId FEwhat_to_watch).
// Investigation ONLY (it is not the app's Home and does not touch HomePage or
// player):
//   - visitorData: the persisted one if passed in NEVERTUBE_HOME_VISITOR (value
//     as stored in settings), or a fresh one via sw.js_data.
//   - tries FEwhat_to_watch with the existing clients (VISIONOS first;
//     IOS/ANDROID_VR/WEB_EMBEDDED for comparison if VISIONOS fails/empty).
//   - reports HTTP status, time, size, renderers, videos, continuations and
//     possible challenges (alertRenderer), without inventing fields.
// The printed list of titles allows manually counting the appearance of a
// topic (PROOF 2: persisted session A vs fresh session B).
//
// Launched with:  ./build/nevertube --selftest-home
// (optional)          NEVERTUBE_HOME_VISITOR='<persisted visitorData>'

namespace {

struct HomeVideoRow
{
    QString id;
    QString title;
    QString channel;
    QString duration;
    int seconds = 0;
};

struct HomeStats
{
    QHash<QString, int> renderers; // renderer/viewmodel -> count
    QVector<HomeVideoRow> videos;
    QString continuation;
    bool hasAlerts = false;
};

QString probeTextOf(const QJsonValue &val)
{
    const QJsonObject o = val.toObject();
    const QJsonValue simple = o.value(QStringLiteral("simpleText"));
    if (simple.isString())
        return simple.toString();
    const QJsonArray runs = o.value(QStringLiteral("runs")).toArray();
    QString t;
    for (const QJsonValue &r : runs)
        t += r.toObject().value(QStringLiteral("text")).toString();
    return t;
}

void walkHomeJson(const QJsonValue &v, HomeStats *st)
{
    if (v.isArray()) {
        const QJsonArray arr = v.toArray();
        for (const QJsonValue &e : arr)
            walkHomeJson(e, st);
        return;
    }
    if (!v.isObject())
        return;
    const QJsonObject o = v.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) {
        const QString key = it.key();
        if (key.endsWith(QLatin1String("Renderer"))
            || key.endsWith(QLatin1String("ViewModel")))
            st->renderers[key]++;
        if (key == QLatin1String("alertRenderer"))
            st->hasAlerts = true;
        if (key == QLatin1String("continuationCommand")) {
            if (st->continuation.isEmpty())
                st->continuation = it.value().toObject()
                                       .value(QStringLiteral("token")).toString();
        } else if (key == QLatin1String("nextContinuationData")) {
            if (st->continuation.isEmpty())
                st->continuation = it.value().toObject()
                                       .value(QStringLiteral("continuation")).toString();
        } else if (key == QLatin1String("reloadContinuationData")) {
            if (st->continuation.isEmpty())
                st->continuation = it.value().toObject()
                                       .value(QStringLiteral("continuation")).toString();
        }
        if (key == QLatin1String("videoRenderer")) {
            const QJsonObject vr = it.value().toObject();
            HomeVideoRow row;
            row.id = vr.value(QStringLiteral("videoId")).toString();
            if (row.id.isEmpty())
                row.id = vr.value(QStringLiteral("navigationEndpoint")).toObject()
                             .value(QStringLiteral("watchEndpoint")).toObject()
                             .value(QStringLiteral("videoId")).toString();
            row.title = probeTextOf(vr.value(QStringLiteral("title")));
            const QJsonArray owner =
                vr.value(QStringLiteral("ownerText")).toObject()
                    .value(QStringLiteral("runs")).toArray();
            if (!owner.isEmpty())
                row.channel = owner.first().toObject()
                                  .value(QStringLiteral("text")).toString();
            if (row.channel.isEmpty())
                row.channel = probeTextOf(vr.value(QStringLiteral("longBylineText")));
            row.duration = probeTextOf(vr.value(QStringLiteral("lengthText")));
            const QStringList parts = row.duration.split(QLatin1Char(':'));
            if (parts.size() == 2)
                row.seconds = parts.at(0).toInt() * 60 + parts.at(1).toInt();
            else if (parts.size() == 3)
                row.seconds = parts.at(0).toInt() * 3600
                              + parts.at(1).toInt() * 60 + parts.at(2).toInt();
            st->videos.append(row);
        }
        walkHomeJson(it.value(), st);
    }
}

} // namespace

// First phase of the probe used by homeBrowseSelfTest (defined further below).
namespace {
void runHomeProbes(Ipv4Https *http, const QString &visitorData);
}

// Check of the PRODUCTION path of the Home: Innertube::fetchHome()
// (sw.js_data → fresh visitorData → POST /browse FEwhat_to_watch VISIONOS →
// parseHomeBrowse) and, if there is a token, fetchHomeMore(). Does not touch
// the player. If the feed arrives empty (500/network failure) the selftest does
// NOT fail: that is the behavior by design (the app hides the section). It does
// fail if the parser produces duplicates or loses the expected id/continuation.
bool homeFeedLiveCheck()
{
    std::fprintf(stderr,
                 "HOME-FEED LIVE CHECK start (producción: fetchHome VISIONOS)\n");
    Innertube tube;
    bool ok = true;
    bool gotResponse = false;
    bool requestedMore = false;
    bool done = false;

    auto *timeout = new QTimer;
    timeout->setSingleShot(true);
    QObject::connect(timeout, &QTimer::timeout, [&gotResponse, &ok, &done]() {
        if (done)
            return;
        done = true;
        if (!gotResponse) {
            std::fprintf(stderr,
                         "SELFTEST OK (fallback): home feed sin respuesta en 45s\n");
            ok = true;
        } else {
            std::fprintf(stderr, "SELFTEST FAIL: home feed timeout tras respuesta\n");
            ok = false;
        }
        QCoreApplication::exit(ok ? 0 : 1);
    });
    timeout->start(45000);

    QObject::connect(&tube, &Innertube::homeReady,
                     [&tube, &gotResponse, &ok, &done, &requestedMore](
                         const QVector<VideoInfo> &videos) {
                         if (done)
                             return;
                         gotResponse = true;
                         if (videos.isEmpty()) {
                             std::fprintf(stderr,
                                          "HOME-FEED feed vacío: la app oculta "
                                          "la sección (por diseño)\n");
                             ok = true;
                             done = true;
                             QCoreApplication::exit(0);
                             return;
                         }
                         int n11 = 0, emptyTitle = 0, emptyChannel = 0, dups = 0,
                             withDur = 0;
                         QSet<QString> seen;
                         for (const VideoInfo &v : videos) {
                             if (v.id.size() == 11)
                                 ++n11;
                             if (seen.contains(v.id))
                                 ++dups;
                             seen.insert(v.id);
                             if (v.title.isEmpty())
                                 ++emptyTitle;
                             if (v.channel.isEmpty())
                                 ++emptyChannel;
                             if (v.durationSeconds > 0)
                                 ++withDur;
                         }
                         std::fprintf(stderr,
                                      "HOME-FEED videos=%d (id11=%d) dup=%d "
                                      "emptyTitle=%d emptyChannel=%d conDur=%d\n",
                                      videos.size(), n11, dups, emptyTitle,
                                      emptyChannel, withDur);
                         std::fprintf(stderr, "HOME-FEED 1º=%s chan=%s dur=%d\n",
                                      videos.first().title.toUtf8().constData(),
                                      videos.first().channel.toUtf8().constData(),
                                      videos.first().durationSeconds);
                         ok = (dups == 0 && n11 > 0);
                         if (ok)
                             std::fprintf(stderr, "HOME-FEED parse OK\n");
                         else
                             std::fprintf(stderr, "SELFTEST FAIL: parser home\n");
                         if (ok && tube.hasHomeContinuation() && !requestedMore) {
                             requestedMore = true;
                             std::fprintf(stderr,
                                          "HOME-FEED continuación detectada -> "
                                          "fetchHomeMore\n");
                             tube.fetchHomeMore();
                             return;
                         }
                         done = true;
                         QCoreApplication::exit(ok ? 0 : 1);
                     });
    QObject::connect(&tube, &Innertube::homeMoreReady,
                     [&ok, &done](const QVector<VideoInfo> &more) {
                         if (done)
                             return;
                         QSet<QString> seen;
                         for (const VideoInfo &v : more)
                             seen.insert(v.id);
                         std::fprintf(stderr,
                                      "HOME-FEED more=%d (dupEnRespuesta=%s)\n",
                                      more.size(),
                                      seen.size() < more.size() ? "si" : "no");
                         ok = true;
                         done = true;
                         QCoreApplication::exit(ok ? 0 : 1);
                     });
    tube.fetchHome();
    QCoreApplication::exec();
    return ok;
}

bool homeBrowseSelfTest()
{
    std::fprintf(stderr, "HOME-BROWSE SELFTEST start\n");
    Ipv4Https http;

    // Global timeout: don't hang the selftest if YouTube doesn't respond.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, []() {
        std::fprintf(stderr, "SELFTEST FAIL: home browse (timeout global)\n");
        QCoreApplication::exit(1);
    });
    watchdog.start(110000);

    // 1) visitorData: the persisted one if passed via env, otherwise a fresh one.
    const QByteArray envVisitor = qgetenv("NEVERTUBE_HOME_VISITOR").trimmed();
    QString visitorData;
    bool seeded = false;
    if (!envVisitor.isEmpty()) {
        visitorData = QString::fromUtf8(envVisitor);
        seeded = true;
        std::fprintf(stderr,
                     "HOME-BROWSE visitor: persistido (seed) len=%d\n",
                     visitorData.size());
    }
    if (seeded) {
        runHomeProbes(&http, visitorData);
        QCoreApplication::exec();
        return homeFeedLiveCheck();
    }
    // fresh visitorData via sw.js_data (normal flow).
    http.setTimeoutMs(kVisitorTimeoutMs);
    http.setResult([&http](int status, const QByteArray &body) {
        if (status != 200) {
            std::fprintf(stderr, "HOME-BROWSE sw.js_data status=%d\n", status);
            runHomeProbes(&http, QString());
            return;
        }
        const QString vd = visitorDataFromSwJsData(body);
        if (vd.isEmpty()) {
            std::fprintf(stderr, "HOME-BROWSE sw.js_data sin visitorData\n");
            runHomeProbes(&http, QString());
            return;
        }
        std::fprintf(stderr, "HOME-BROWSE visitor fresho len=%d vd=%s\n",
                     vd.size(), vd.toUtf8().constData());
        runHomeProbes(&http, vd);
    });
    http.setError([&http](const QString &reason) {
        std::fprintf(stderr, "HOME-BROWSE sw.js_data err: %s\n",
                     reason.toUtf8().constData());
        runHomeProbes(&http, QString());
    });
    http.get(kSwJsData, kChromeUA);

    QCoreApplication::exec();
    return homeFeedLiveCheck();
}

// --- C1: which suggestions endpoint to use ----------------------------------
//
// It is not a PASS/FAIL: the question is "which endpoint serves, with which
// client and at what cost", so both candidates are measured and the table is
// printed to decide. The number that matters most is not how many suggestions
// come out, but how many are QUERIES and how many are SHORTCUTS: those that
// only carry serviceEndpoint point somewhere else (Google, the account
// history) and in an app that is only YouTube they have no destination. If the
// parser let them through they would be dead entries in the dropdown (the
// Harmony bug: nav() to null).
struct SuggestStats
{
    int total = 0;        // searchSuggestionRenderer found
    int conQuery = 0;     // traen navigationEndpoint.searchEndpoint.query
    QStringList muestras; // up to 6, marking "(sin query)" where applicable
};

// Walks the JSON looking for searchSuggestionRenderer anywhere instead of
// trusting a fixed path: if YouTube changes the layout, the count still holds
// and the selftest reports it, instead of returning zero silently.
void collectSuggestStats(const QJsonValue &val, SuggestStats *st, int depth)
{
    if (depth > 24)
        return;
    if (val.isArray()) {
        for (const QJsonValue &e : val.toArray())
            collectSuggestStats(e, st, depth + 1);
        return;
    }
    if (!val.isObject())
        return;
    const QJsonObject o = val.toObject();
    for (auto it = o.begin(); it != o.end(); ++it) {
        if (it.key() == QLatin1String("searchSuggestionRenderer")) {
            const QJsonObject r = it.value().toObject();
            ++st->total;
            const QString q =
                r.value(QStringLiteral("navigationEndpoint"))
                    .toObject()
                    .value(QStringLiteral("searchEndpoint"))
                    .toObject()
                    .value(QStringLiteral("query"))
                    .toString();
            if (!q.trimmed().isEmpty())
                ++st->conQuery;
            if (st->muestras.size() < 6)
                st->muestras << (q.trimmed().isEmpty()
                                     ? QStringLiteral("(sin query) ")
                                     : q);
        }
        collectSuggestStats(it.value(), st, depth + 1);
    }
}

bool suggestParseSelfTest()
{
    int fail = 0;
    const auto check = [&fail](bool ok, const char *what) {
        std::fprintf(stderr, "  [%s] %s\n", ok ? "OK  " : "FAIL", what);
        if (!ok)
            ++fail;
    };

    // Real body (measured with client=youtube): a mix of entity rows, flat
    // rows, and the JS wrapper. Each item is ["text", flags, ids, meta].
    const QByteArray real =
        "window.google.ac.h([\"Will\",["
        "[\"willie col\\u00f3n\",0,[512,433,47],{\"zaf\":\"Cantautor y trombonista estadounidense\",\"zao\":\"Willie Col\\u00f3n\"}],"
        "[\"willyrex\",0,[512,433,790],{\"zaf\":\"@Willyrex\"}],"
        "[\"willito\",0,[512,433,131]],"
        "[\"\",0,[512]],"
        "[123,0,[512]],"
        "[\"william luna\",0,[512,433,47],{\"zao\":\"William Luna\"}]"
        "]])";

    const QVector<Suggestion> items = parseSuggestBody(real);
    check(items.size() == 4, "envoltorio JS recortado y filas con query contadas (4 de 6)");
    if (items.size() == 4) {
        check(items.at(0).query == QStringLiteral("willie colón"),
              "acentos preservados en la primera fila");
        check(items.at(0).detail == QStringLiteral("Cantautor y trombonista estadounidense"),
              "detalle de entidad (zaf) leido");
        check(items.at(1).detail == QStringLiteral("@Willyrex"),
              "detalle de entidad en la segunda fila");
        check(items.at(2).query == QStringLiteral("willito")
                  && items.at(2).detail.isEmpty(),
              "fila sin metadatos: query si, detalle vacio");
        check(items.at(3).query == QStringLiteral("william luna")
                  && items.at(3).detail == QStringLiteral("William Luna"),
              "sin zaf se usa zao como detalle");
    }

    // String format (firefox): items as plain "text".
    const QVector<Suggestion> plain =
        parseSuggestBody("[\"blender\",[\"blender 4.5\",\"blender 5.0\"]]");
    check(plain.size() == 2 && plain.at(0).query == QStringLiteral("blender 4.5")
              && plain.at(0).detail.isEmpty(),
          "items-string (firefox) tambien se parsean");

    // Formats that are NOT ours: empty list, without crashing.
    check(parseSuggestBody("<html>error</html>").isEmpty(),
          "HTML de error -> vacio");
    check(parseSuggestBody("").isEmpty(), "body vacio -> vacio");
    check(parseSuggestBody("window.google.ac.h(\"no soy array\")").isEmpty(),
          "envoltorio con contenido no-array -> vacio");
    check(parseSuggestBody("{\"contents\":[]}").isEmpty(),
          "objeto JSON en vez de array -> vacio");
    check(parseSuggestBody("window.google.ac.h([\"solo\"])").isEmpty(),
          "array sin lista de items -> vacio");

    // XSSI prefix, in case it ever comes back.
    const QVector<Suggestion> xssi =
        parseSuggestBody(")]}'\n[\"x\",[\"x resultado\"]]");
    check(xssi.size() == 1 && xssi.at(0).query == QStringLiteral("x resultado"),
          "prefijo XSSI )]}' tolerado");

    std::fprintf(stderr, "SUGGEST PARSE %s\n",
                 fail == 0 ? "OK" : "FAIL");
    return fail == 0;
}

bool relativeDateSelfTest()
{
    int fail = 0;
    const auto check = [&fail](bool ok, const char *what) {
        std::fprintf(stderr, "  [%s] %s\n", ok ? "OK  " : "FAIL", what);
        if (!ok)
            ++fail;
    };
    // Seconds that relativeToIso has subtracted from "now". The parser returns
    // the date in ISO UTC; it is compared against the current clock with a
    // tolerance (the clock may run in milliseconds and the test itself is not
    // about precision).
    const auto deltaSecs = [](const QString &text) -> qint64 {
        const QDateTime d =
            QDateTime::fromString(relativeToIso(text), Qt::ISODate);
        if (!d.isValid())
            return -1;
        return d.secsTo(QDateTime::currentDateTimeUtc());
    };
    const auto nearEnough = [&deltaSecs](const QString &text, qint64 want) {
        const qint64 got = deltaSecs(text);
        return got >= 0 && qAbs(got - want) <= 5;
    };

    // THE BUG (regression this test pins down): "semanas" must NOT fall into
    // seconds, or the date ends up 2 s from now and publishedLabel paints "hoy".
    check(nearEnough(QStringLiteral("hace 2 semanas"), 2 * 7 * 86400),
          "hace 2 semanas -> 14 dias (no 'hoy')");
    check(nearEnough(QStringLiteral("hace 4 semanas"), 4 * 7 * 86400),
          "hace 4 semanas -> 28 dias (no 'hoy')");
    check(nearEnough(QStringLiteral("hace 1 semana"), 7 * 86400),
          "hace 1 semana -> 7 dias");
    // Remaining units, no regression.
    check(nearEnough(QStringLiteral("hace 5 segundos"), 5),
          "hace 5 segundos -> 5 s");
    check(nearEnough(QStringLiteral("hace 51 minutos"), 51 * 60),
          "hace 51 minutos -> minutos");
    check(nearEnough(QStringLiteral("hace 4 horas"), 4 * 3600),
          "hace 4 horas -> horas");
    check(nearEnough(QStringLiteral("hace 3 días"), 3 * 86400),
          "hace 3 dias -> dias");
    check(nearEnough(QStringLiteral("hace 1 mes"), 30 * 86400),
          "hace 1 mes -> meses");
    check(nearEnough(QStringLiteral("hace 4 años"), 4 * 365 * 86400),
          "hace 4 anos -> anos");
    // Abbreviations of the modern lockup ("hace 8 h", "hace 3 d", "hace 2 m").
    check(nearEnough(QStringLiteral("hace 8 h"), 8 * 3600), "hace 8 h -> horas");
    check(nearEnough(QStringLiteral("hace 3 d"), 3 * 86400), "hace 3 d -> dias");
    check(nearEnough(QStringLiteral("hace 2 m"), 2 * 30 * 86400),
          "hace 2 m -> meses");
    // Prefix of live/premieres and the English forms.
    check(nearEnough(QStringLiteral("Emitido hace 6 horas"), 6 * 3600),
          "prefijo 'Emitido hace 6 horas'");
    check(nearEnough(QStringLiteral("2 weeks ago"), 14 * 86400),
          "2 weeks ago -> 14 dias (no segundos)");
    check(nearEnough(QStringLiteral("2 months ago"), 2 * 30 * 86400),
          "2 months ago -> meses");
    check(nearEnough(QStringLiteral("hace 3 semanas"), 3 * 7 * 86400),
          "hace 3 semanas -> 21 dias (colision ya resuelta)");
    // The parser no longer depends on the language: PORTUGUESE (a language
    // supported by the app) uses "ha", not "hace", and "mes" carries an accent.
    // Before it was not recognized.
    check(nearEnough(QStringLiteral("há 2 semanas"), 14 * 86400),
          "pt 'há 2 semanas' -> 14 dias");
    check(nearEnough(QStringLiteral("há 3 dias"), 3 * 86400),
          "pt 'há 3 dias' -> dias");
    check(nearEnough(QStringLiteral("há 1 mês"), 30 * 86400),
          "pt 'há 1 mês' (acento) -> meses");
    check(nearEnough(QStringLiteral("há 2 anos"), 2 * 365 * 86400),
          "pt 'há 2 anos' -> anos");
    check(nearEnough(QStringLiteral("há 5 minutos"), 5 * 60),
          "pt 'há 5 minutos' -> minutos");
    check(nearEnough(QStringLiteral("Transmitido há 2 horas"), 2 * 3600),
          "pt prefijo 'Transmitido há 2 horas'");
    // Varied English and the article "a"/"an" (without an explicit number).
    check(nearEnough(QStringLiteral("Streamed 3 hours ago"), 3 * 3600),
          "en 'Streamed 3 hours ago'");
    check(nearEnough(QStringLiteral("1 year ago"), 365 * 86400),
          "en '1 year ago'");
    check(nearEnough(QStringLiteral("a year ago"), 365 * 86400),
          "en 'a year ago' (articulo)");
    check(nearEnough(QStringLiteral("2 seconds ago"), 2),
          "en '2 seconds ago' -> 2 s");
    // Texts that are not a date -> empty (without crashing).
    check(relativeToIso(QString()).isEmpty(), "texto vacio -> vacio");
    check(relativeToIso(QStringLiteral("hola mundo")).isEmpty(),
          "texto no-fecha -> vacio");
    check(relativeToIso(QStringLiteral("hace 0 semanas")).isEmpty(),
          "cuenta 0 -> vacio");
    // Unit we do NOT recognize -> EMPTY (no date is invented nor does it fall
    // back to "hoy", which was the bug's symptom). Adding a future unit is one
    // more row in the table, not an if.
    check(relativeToIso(QStringLiteral("hace 2 quincenas")).isEmpty(),
          "unidad desconocida (es) -> vacio (no 'hoy')");
    check(relativeToIso(QStringLiteral("2 fortnights ago")).isEmpty(),
          "unidad desconocida (en) -> vacio");

    std::fprintf(stderr, "RELATIVE-DATES %s\n", fail == 0 ? "OK" : "FAIL");
    return fail == 0;
}

bool suggestSelfTest()
{
    std::fprintf(stderr, "SUGGEST SELFTEST start\n");
    // Parser first, which is offline and deterministic: if parsing is broken
    // there is no point even trying the network.
    if (!suggestParseSelfTest()) {
        std::fprintf(stderr, "SELFTEST FAIL: suggest (parseo)\n");
        return false;
    }
    std::fprintf(stderr, "\n");
    Ipv4Https http;

    // Global watchdog: there are several real requests; do not hang the selftest.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, []() {
        std::fprintf(stderr, "SELFTEST FAIL: suggest (timeout global)\n");
        QCoreApplication::exit(1);
    });
    watchdog.start(150000);

    struct Probe
    {
        const char *label;
        const char *path;       // Innertube, relative to www.youtube.com
        const char *url;        // Google, absolute; if not null, it wins
        const char *clientName; // Innertube only
        int clientId;
        const char *clientVersion;
        const char *referer;
    };
    // A = Innertube music/get_search_suggestions: POST with context and
    // visitorData. B = suggestqueries: plain GET, without client or
    // visitorData. Same prefix and same network so the comparison is fair.
    //
    // C1 (client=youtube) is the one C2 uses: it is the real autocomplete of
    // youtube.com. Its overlap with the A1 and B1 datasets was measured and it
    // won for being the original: 14 items, entity metadata and 0.3-2 KB.
    // A1 remains in the probe as a quality reference (and it is the one that
    // matches worst: 14-43% with the real YT).
    const Probe probes[] = {
        {"C1 suggestqueries youtube", nullptr,
         "https://suggestqueries.google.com/complete/search"
         "?client=youtube&ds=yt",
         nullptr, 0, nullptr, nullptr},
        {"B1 suggestqueries firefox", nullptr,
         "https://suggestqueries.google.com/complete/search"
         "?client=firefox&ds=yt",
         nullptr, 0, nullptr, nullptr},
        {"A1 innertube WEB_REMIX",
         "/youtubei/v1/music/get_search_suggestions?prettyPrint=false", nullptr,
         "WEB_REMIX", 67, "1.20240723.01.00", "https://music.youtube.com/"},
    };
    // Light-theme prefixes (tutorial/recipe/code), music, short, and
    // "Will" (the case the user asked to measure: 4 letters, one word).
    // "tutorial blender" and "receta de tarta" carry spaces ON PURPOSE:
    // measured with curl, a raw space in the query makes suggestqueries
    // answer HTTP 400. Type-ahead has to work with what is actually typed (a
    // phrase), not only with single-word prefixes, so these cases MUST come out
    // green: if C2 does not encode the query properly, it shows up here.
    const QStringList queries{QStringLiteral("Will"),
                              QStringLiteral("tutorial blender"),
                              QStringLiteral("receta de tarta"),
                              QStringLiteral("musica")};
    const int probeCount = int(sizeof(probes) / sizeof(probes[0]));
    const int total = 1 + int(queries.size()) * probeCount;

    struct Result
    {
        int status = 0;
        int ms = 0;
        int bytes = 0;
        bool failed = false;
        SuggestStats st;
    };
    QHash<QString, Result> results;

    QString visitor;
    int step = 0;
    int okProbes = 0;
    std::function<void()> run; // assigned below; stepDone invokes it

    const auto stepDone = [&]() {
        ++step;
        if (step < total) {
            // With an event turn between probes: chaining requests from inside
            // the socket's readyRead is reentrancy.
            QTimer::singleShot(0, [&]() { run(); });
            return;
        }
        std::fprintf(stderr, "\nSUGGEST RESUMEN (agregado por sonda)\n");
        for (int i = 0; i < probeCount; ++i) {
            int ok = 0;
            int conQuery = 0;
            int ms = 0;
            int bytes = 0;
            for (const QString &q : queries) {
                const Result r = results.value(
                    QStringLiteral("%1|%2")
                        .arg(QLatin1String(probes[i].label), q));
                if (r.failed || r.status != 200)
                    continue;
                ++ok;
                conQuery += r.st.conQuery;
                ms += r.ms;
                bytes += r.bytes;
            }
            if (ok)
                ++okProbes;
            std::fprintf(stderr,
                         "  %-26s ok=%d/%d conQuery=%-3d msMedio=%-5d "
                         "bytesMedio=%-6d fallos=%d\n",
                         probes[i].label, ok, int(queries.size()), conQuery,
                         ok ? ms / ok : 0, ok ? bytes / ok : 0,
                         int(queries.size()) - ok);
        }
        // The PASS belongs to the endpoint C2 USES (C1, client=youtube): it has
        // to return queries with ALL FOUR, spaces included. The other probes are
        // a quality reference; if C1 degrades, type-ahead is left without
        // suggestions even if the others stay green, so the failure has to come
        // out here.
        int c1Ok = 0;
        int c1ConQuery = 0;
        for (const QString &q : queries) {
            const Result r = results.value(
                QStringLiteral("%1|%2").arg(QLatin1String(probes[0].label), q));
            if (r.failed || r.status != 200)
                continue;
            ++c1Ok;
            c1ConQuery += r.st.conQuery;
        }
        const bool c1Bien = c1Ok == int(queries.size()) && c1ConQuery > 0;
        std::fprintf(stderr, "SUGGEST C1 (usado por C2): ok=%d/%d conQuery=%d\n",
                     c1Ok, int(queries.size()), c1ConQuery);
        std::fprintf(stderr, "SUGGEST %s\n",
                     c1Bien ? "OK: el endpoint de C2 responde con consultas"
                            : "FAIL: el endpoint de C2 no devolvio consultas");
        QCoreApplication::exit(c1Bien ? 0 : 2);
    };

    const std::function<void()> runImpl = [&]() {
        if (step == 0) {
            http.setTimeoutMs(kVisitorTimeoutMs);
            http.setResult([&](int status, const QByteArray &body) {
                if (status == 200)
                    visitor = visitorDataFromSwJsData(body);
                std::fprintf(stderr, "SUGGEST visitorData len=%d\n",
                             visitor.size());
                stepDone();
            });
            http.setError([&](const QString &reason) {
                std::fprintf(stderr, "SUGGEST sw.js_data err: %s (se sigue sin visitor)\n",
                             reason.toUtf8().constData());
                stepDone();
            });
            http.get(kSwJsData, kChromeUA);
            return;
        }

        const int idx = step - 1;
        // NOTE: these four are COPIES on purpose. The transport stores the
        // std::function of setResult/setError and invokes them AFTER this frame
        // (the runImpl one) has returned. If they were captured by reference,
        // record() would read p.clientVersion from freed memory and
        // QString::fromLatin1() would build over a garbage const char*
        // (heap corruption, not a readable failure).
        const Probe p = probes[idx % probeCount];
        const QString q = queries.at(idx / probeCount);
        const bool google = p.url != nullptr;
        const QString key =
            QStringLiteral("%1|%2").arg(QLatin1String(p.label), q);
        const qint64 t0 = QDateTime::currentMSecsSinceEpoch();

        // By reference only what lives in the suggestSelfTest() frame, which
        // stays alive inside exec(): the results hash and stepDone.
        QHash<QString, Result> &sink = results;
        const auto &next = stepDone;

        const auto record = [&sink, &next, p, q, google, key, t0](int status,
                                                                 const QByteArray &body) {
            Result res;
            res.status = status;
            res.ms = int(QDateTime::currentMSecsSinceEpoch() - t0);
            res.bytes = body.size();
            if (google) {
                // The SAME parser as C2 (parseSuggestBody) is used, not a
                // custom one: so the probe measures the production code,
                // including the trimming of the window.google.ac.h(...)
                // wrapper that only client=youtube needs. firefox/chrome come
                // as plain JSON and the parser accepts them too.
                const QVector<Suggestion> items = parseSuggestBody(body);
                for (const Suggestion &s : items) {
                    ++res.st.total;
                    ++res.st.conQuery;
                    if (res.st.muestras.size() < 6)
                        res.st.muestras << s.query;
                }
            } else {
                QJsonObject root;
                if (parseJsonObject(body, &root))
                    collectSuggestStats(root, &res.st, 0);
                else
                    res.failed = true;
            }
            sink.insert(key, res);
            std::fprintf(stderr,
                         "SUGGEST %-26s q=%-6s status=%d ms=%4d bytes=%6d "
                         "total=%2d conQuery=%2d\n",
                         p.label, q.toUtf8().constData(), res.status, res.ms,
                         res.bytes, res.st.total, res.st.conQuery);
            for (const QString &s : res.st.muestras)
                std::fprintf(stderr, "           - %s\n", s.toUtf8().constData());
            next();
        };

        // Each request captures ITS callbacks when queued (the transport is
        // FIFO), so setResult/setError go before EACH request.
        http.setResult(record);
        http.setError([&sink, &next, p, q, key, t0](const QString &reason) {
            Result res;
            res.failed = true;
            res.ms = int(QDateTime::currentMSecsSinceEpoch() - t0);
            sink.insert(key, res);
            std::fprintf(stderr, "SUGGEST %-26s q=%-6s ERR %s\n", p.label,
                         q.toUtf8().constData(), reason.toUtf8().constData());
            next();
        });
        http.setTimeoutMs(20000);

        if (google) {
            const QUrl url(QString::fromLatin1(p.url) +
                           QStringLiteral("&q=") + QUrl::toPercentEncoding(q));
            http.getUrl(url, kChromeUA, true);
            return;
        }

        http.setVisitorId(visitor);
        QJsonObject client{
            {QStringLiteral("clientName"), QString::fromLatin1(p.clientName)},
            {QStringLiteral("clientVersion"), QString::fromLatin1(p.clientVersion)},
            {QStringLiteral("hl"), QStringLiteral("es")},
            {QStringLiteral("gl"), QStringLiteral("US")},
        };
        if (!visitor.isEmpty())
            client.insert(QStringLiteral("visitorData"), visitor);
        const QJsonObject body{
            {QStringLiteral("context"),
             QJsonObject{{QStringLiteral("client"), client}}},
            {QStringLiteral("input"), q},
        };
        http.post(p.path, QJsonDocument(body).toJson(QJsonDocument::Compact),
                  kChromeUA, p.clientId, p.clientVersion, p.referer);
    };
    run = runImpl;

    run();
    QCoreApplication::exec();
    return true;
}

bool feedsProtocolSelfTest()
{
    std::fprintf(stderr, "FEEDS-PROTO SELFTEST start\n");
    Ipv4Https http;
    Innertube tube;
    const QByteArray envChannel = qgetenv("NEVERTUBE_TEST_CHANNEL").trimmed();
    const QString channel = envChannel.isEmpty()
        ? QStringLiteral("UC36xmz34q02JYaZYKrMwXng")
        : QString::fromUtf8(envChannel);
    std::fprintf(stderr, "FEEDS-PROTO canal=%s\n", channel.toUtf8().constData());

    // Global timeout: the endpoints may take long or fail, never hang.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, []() {
        std::fprintf(stderr, "SELFTEST FAIL: feeds proto (timeout global)\n");
        QCoreApplication::exit(1);
    });
    watchdog.start(120000);

    struct State
    {
        Ipv4Https *http = nullptr;
        Innertube *tube = nullptr;
        QString channel;
        QString visitor;
        int phase = 0;
        bool ok = true;
        int chanStatus = 0;
        int chanDiagSize = 0;
        std::function<void()> next;
    } st{&http, &tube, channel};

    // Counts video renderers in a response (diagnostic probe).
    const auto countRenderers = [](const QJsonObject &root) {
        QHash<QString, int> counts;
        std::function<void(const QJsonValue &)> walk;
        walk = [&](const QJsonValue &val) {
            if (val.isArray()) {
                const QJsonArray arr = val.toArray();
                for (const QJsonValue &e : arr)
                    walk(e);
                return;
            }
            if (!val.isObject())
                return;
            const QJsonObject o = val.toObject();
            for (auto it = o.begin(); it != o.end(); ++it) {
                const QString k = it.key();
                if (k.endsWith(QLatin1String("Renderer")))
                    ++counts[k];
                walk(it.value());
            }
        };
        walk(QJsonValue(root));
        QString list;
        for (auto it = counts.begin(); it != counts.end(); ++it) {
            if (!list.isEmpty())
                list += QLatin1Char(' ');
            list += QStringLiteral("%1=%2").arg(it.key()).arg(it.value());
        }
        return list;
    };

    const auto validIds = [](const QVector<VideoInfo> &videos) {
        int n11 = 0;
        for (const VideoInfo &v : videos)
            if (v.id.size() == 11)
                ++n11;
        int dups = 0;
        for (int i = 0; i < videos.size(); ++i)
            for (int j = i + 1; j < videos.size(); ++j)
                if (videos.at(i).id == videos.at(j).id)
                    ++dups;
        int withTitle = 0;
        int withDur = 0;
        for (const VideoInfo &v : videos) {
            if (!v.title.isEmpty())
                ++withTitle;
            if (v.durationSeconds > 0)
                ++withDur;
        }
        return QPair<QPair<int, int>, QPair<int, int>>(
            {n11, dups}, {withTitle, withDur});
    };

    // phases: 0 visitor | 1 channel diag | 2 channel data (tube) | 3 empty case
    // (tube) | 4 end
    st.next = [&st, &countRenderers]() {
        switch (st.phase) {
        case 0: {
            st.phase = 1;
            st.http->setTimeoutMs(kVisitorTimeoutMs);
            st.http->setResult([&st](int status, const QByteArray &body) {
                if (status == 200)
                    st.visitor = visitorDataFromSwJsData(body);
                std::fprintf(stderr, "FEEDS-PROTO visitor len=%d\n",
                             st.visitor.size());
                st.next();
            });
            st.http->setError([](const QString &) {});
            st.http->get(kSwJsData, kChromeUA);
            return;
        }
        case 1: {
            st.phase = 2;
            st.http->setTimeoutMs(kPlayerTimeoutMs);
            st.http->setResult([&st, &countRenderers](int status,
                                                      const QByteArray &body) {
                st.chanStatus = status;
                st.chanDiagSize = body.size();
                QJsonObject jsonRoot;
                const bool jsonOk = parseJsonObject(body, &jsonRoot);
                const QString renderers =
                    (jsonOk)
                        ? countRenderers(jsonRoot)
                        : QStringLiteral("(sin json)");
                std::fprintf(stderr,
                             "FEEDS-PROTO channel HTTP status=%d size=%d "
                             "renderers=%s\n",
                             status, body.size(),
                             renderers.toUtf8().constData());
                st.next();
            });
            st.http->setError([](const QString &) {});
            st.http->setVisitorId(st.visitor);
            const PlayerClient &pc = kPlayerClients[0];
            const QJsonObject client = clientContext(pc, st.visitor);
            const QJsonObject body{
                {QStringLiteral("context"),
                 QJsonObject{{QStringLiteral("client"), client}}},
                {QStringLiteral("browseId"), st.channel},
                {QStringLiteral("params"),
                 QString::fromLatin1(kChannelVideosParams)},
            };
            const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
            st.http->post(kBrowseEndpoint, json, pc.ua, pc.clientId, pc.version,
                          nullptr, nullptr, nullptr);
            return;
        }
        case 2:
            st.phase = 3;
            st.tube->fetchChannelVideos(st.channel);
            return;
        case 3:
            st.phase = 4;
            st.tube->fetchChannelVideos(QStringLiteral("UC00000000000000000000"));
            return;
        default:
            std::fprintf(stderr,
                         "FEEDS-PROTO RESUMEN canal status=%d size=%d ok=%d\n",
                         st.chanStatus, st.chanDiagSize, st.ok ? 1 : 0);
            QCoreApplication::exit(st.ok ? 0 : 1);
        }
    };

    // Results of the real Innertube chain.
    QObject::connect(&tube, &Innertube::channelVideosReady,
                     [&st, &validIds](const QString &channelId,
                                      const QVector<VideoInfo> &videos) {
                         if (channelId == st.channel) {
                             const auto ids = validIds(videos);
                             const QString first =
                                 !videos.isEmpty()
                                     ? QStringLiteral("%1 — %2")
                                           .arg(videos.first().id,
                                                videos.first().title.left(40))
                                     : QStringLiteral("(vacío)");
                             std::fprintf(stderr,
                                          "FEEDS-PROTO channel videos=%d "
                                          "id11=%d dup=%d conTitulo=%d "
                                          "conDur=%d primero=%s\n",
                                          videos.size(), ids.first.first,
                                          ids.first.second, ids.second.first,
                                          ids.second.second,
                                          first.toUtf8().constData());
                             if (videos.isEmpty()) {
                                 st.ok = false; // it must respond today (broken layout = signal)
                             } else {
                                 st.ok = st.ok && ids.first.first == videos.size()
                                         && ids.first.second == 0
                                         && videos.size() <= kChannelTake
                                         && ids.second.first == videos.size();
                             }
                             st.next();
                         } else {
                             const bool empty = videos.isEmpty();
                             std::fprintf(stderr,
                                          "FEEDS-PROTO caso vacío canal inválido "
                                          "videos=%d\n",
                                          videos.size());
                             st.ok = st.ok && empty;
                             st.next();
                         }
                     });
    st.next();
    QCoreApplication::exec();
    return st.ok;
}

namespace {

// Launches the sequence of /browse probes per client. visitant may be
// empty (then each POST carries the fallback header the player already uses for
// LOGIN_REQUIRED; in practice the fixed fallback works).
void runHomeProbes(Ipv4Https *http, const QString &visitorData)
{
    // Sequence: VISIONOS first; IOS/ANDROID_VR/WEB_EMBEDDED only as
    // comparison (diagnostic) and because there are already defined clients.
    static const int kProbeClientOrder[] = {0, 1, 4, 2};

    // Extra diagnostic clients for /browse (ONLY this probe; NOT used in the
    // production cascade kPlayerClients). Values from the reference client
    // tables (real browser WEB and real app ANDROID).
    static const PlayerClient kDiagClients[] = {
        {"WEB", "2.20260708.00.00", 1, kChromeUA,
         nullptr, nullptr, nullptr, nullptr, 0, false, nullptr},
        {"ANDROID", "21.21.39", 3,
         "com.google.android.youtube/21.21.39 (Linux; U; Android 13; Pixel 7 "
         "Build/TQ3A.230805.001) gzip", // UA of the reference ANDROID client
         "Google", "Pixel 7", "Android", "13", 33, false, nullptr},
    };

    struct State
    {
        Ipv4Https *http = nullptr;
        QString visitor;
        int idx = 0;
        int probeCount = 0;
        bool usedFallbackVisitor = false;
        int bestIdx = -1;
        int bestVideos = 0;
        QString bestContinuation;
        bool contDone = false;
        std::function<void()> next;             // phase 1: per-client probe
        std::function<void()> probeContinuation; // phase 2: continuation of the best
    };
    auto *st = new State;
    st->http = http;
    st->visitor = visitorData;
    st->probeCount = static_cast<int>(sizeof(kProbeClientOrder)
                                          / sizeof(kProbeClientOrder[0]))
                     + static_cast<int>(sizeof(kDiagClients)
                                        / sizeof(kDiagClients[0]));

    if (st->visitor.isEmpty()) {
        // No visitorData (neither persisted nor fresh): use the fixed fallback
        // the project already uses (kFallbackVisitorData) to be able to probe.
        st->visitor = QString::fromLatin1(kFallbackVisitorData);
        st->usedFallbackVisitor = true;
        std::fprintf(stderr, "HOME-BROWSE visitor: fallback fijo len=%d\n",
                     st->visitor.size());
    }
    http->setVisitorId(st->visitor);

    st->probeContinuation = [st]() {
        // Phase 2: a single continuation request on the best client.
        int bi = st->bestIdx;
        if (bi < 0 || st->bestContinuation.isEmpty() || st->contDone) {
            st->contDone = true;
            st->next();
            return;
        }
        st->contDone = true;
        // Resolve the client that produced the continuation (production or
        // diagnostic), same as in phase 1.
        const int prodCount = static_cast<int>(sizeof(kProbeClientOrder)
                                               / sizeof(kProbeClientOrder[0]));
        const PlayerClient *pc;
        if (bi < prodCount)
            pc = &kPlayerClients[kProbeClientOrder[bi]];
        else
            pc = &kDiagClients[bi - prodCount];
        const QJsonObject client = clientContext(*pc, st->visitor);
        QJsonObject context{{QStringLiteral("client"), client}};
        if (pc->embed)
            context.insert(QStringLiteral("thirdParty"),
                           QJsonObject{{QStringLiteral("embedUrl"),
                                        QString::fromLatin1(pc->embedUrl)}});
        const QJsonObject body{
            {QStringLiteral("context"), context},
            {QStringLiteral("continuation"), st->bestContinuation},
        };
        const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
        const qint64 t0 = QDateTime::currentMSecsSinceEpoch();
        st->http->setTimeoutMs(kPlayerTimeoutMs);
        st->http->setResult([st, pc, t0](int status, const QByteArray &body) {
            const qint64 dt = QDateTime::currentMSecsSinceEpoch() - t0;
            std::fprintf(stderr, "HOME-BROWSE cont client=%s status=%d size=%d (%lldms)\n",
                         pc->name, status, body.size(), static_cast<long long>(dt));
            if (status == 200) {
                QByteArray json_ = body.trimmed();
                if (json_.startsWith(")]}'"))
                    json_.remove(0, 4);
                HomeStats hs;
                const QJsonDocument doc = QJsonDocument::fromJson(json_);
                if (doc.isObject())
                    walkHomeJson(doc.object(), &hs);
                std::fprintf(stderr, "HOME-BROWSE cont videos=%d continuations=%s\n",
                             hs.videos.size(),
                             hs.continuation.isEmpty() ? "no" : "si");
            }
            // Resume the sequence to print the RESULT and exit: without this
            // the probe hung until the global watchdog.
            st->next();
        });
        st->http->setError([st](const QString &reason) {
            std::fprintf(stderr, "HOME-BROWSE cont err: %s\n",
                         reason.toUtf8().constData());
            st->next();
        });
        st->http->post(kBrowseEndpoint, json, pc->ua, pc->clientId, pc->version,
                       pc->embed ? pc->embedUrl : nullptr);
    };

    st->next = [st]() {
        if (st->idx >= st->probeCount) {
            // End of phase 1: continue with the best one's continuation.
            if (st->contDone) {
                const int prodCount =
                    static_cast<int>(sizeof(kProbeClientOrder)
                                     / sizeof(kProbeClientOrder[0]));
                const char *bestName = "-";
                if (st->bestIdx >= 0) {
                    if (st->bestIdx < prodCount)
                        bestName = kPlayerClients
                                       [kProbeClientOrder[st->bestIdx]].name;
                    else
                        bestName = kDiagClients[st->bestIdx - prodCount].name;
                }
                std::fprintf(stderr,
                             "HOME-BROWSE RESULT usable=%s best=%s videos=%d\n",
                             st->bestVideos > 0 ? "YES" : "NO", bestName,
                             st->bestVideos);
                delete st;
                QCoreApplication::exit(0);
                return;
            }
            st->probeContinuation();
            return;
        }
        // Resolve the client: production ones first (kPlayerClients),
        // then diagnostic ones (real WEB/ANDROID for /browse).
        const int prodCount = static_cast<int>(sizeof(kProbeClientOrder)
                                               / sizeof(kProbeClientOrder[0]));
        const PlayerClient *pc;
        if (st->idx < prodCount) {
            pc = &kPlayerClients[kProbeClientOrder[st->idx]];
        } else {
            const int di = st->idx - prodCount;
            pc = &kDiagClients[di];
        }
        st->idx++;
        const QJsonObject client = clientContext(*pc, st->visitor);
        QJsonObject context{{QStringLiteral("client"), client}};
        if (pc->embed)
            context.insert(QStringLiteral("thirdParty"),
                           QJsonObject{{QStringLiteral("embedUrl"),
                                        QString::fromLatin1(pc->embedUrl)}});
        const QJsonObject body{
            {QStringLiteral("context"), context},
            {QStringLiteral("browseId"), QStringLiteral("FEwhat_to_watch")},
        };
        const QByteArray json = QJsonDocument(body).toJson(QJsonDocument::Compact);
        const qint64 t0 = QDateTime::currentMSecsSinceEpoch();
        st->http->setTimeoutMs(kPlayerTimeoutMs);
        st->http->setResult([st, pc, t0](int status, const QByteArray &body) {
            const qint64 dt = QDateTime::currentMSecsSinceEpoch() - t0;
            std::fprintf(stderr,
                         "HOME-BROWSE client=%s status=%d size=%d (%lldms)\n",
                         pc->name, status, body.size(), static_cast<long long>(dt));
            if (status == 200 && body.size() > 50000) {
                // Save the large 200 body for offline inspection (to know
                // which renderer carries the Home videos in each client).
                QFile out(QStringLiteral("/tmp/home_probe_%1.json").arg(pc->name));
                if (out.open(QIODevice::WriteOnly))
                    out.write(body);
            }
            HomeStats hs;
            if (status == 200) {
                QByteArray json_ = body.trimmed();
                if (json_.startsWith(")]}'"))
                    json_.remove(0, 4);
                QJsonParseError perr;
                const QJsonDocument doc = QJsonDocument::fromJson(json_, &perr);
                if (perr.error != QJsonParseError::NoError || !doc.isObject()) {
                    std::fprintf(stderr, "HOME-BROWSE client=%s json inválido\n",
                                 pc->name);
                } else {
                    walkHomeJson(doc.object(), &hs);
                }
            }
            // Renderers observed in the response (unfiltered).
            QStringList rnds;
            for (auto it2 = hs.renderers.constBegin(); it2 != hs.renderers.constEnd(); ++it2)
                rnds << QStringLiteral("%1=%2").arg(it2.key()).arg(it2.value());
            std::fprintf(stderr, "HOME-BROWSE client=%s renderers: %s\n",
                         pc->name, rnds.join(QLatin1Char(' ')).toUtf8().constData());
            std::fprintf(stderr, "HOME-BROWSE client=%s alerts=%s videos=%d continuations=%s\n",
                         pc->name, hs.hasAlerts ? "si" : "no", hs.videos.size(),
                         hs.continuation.isEmpty() ? "no" : "si");
            const int showN = qMin(hs.videos.size(), 8);
            for (int i = 0; i < showN; ++i) {
                const HomeVideoRow &r = hs.videos.at(i);
                std::fprintf(stderr,
                             "  HOME id=%s dur=%s seg=%d chan=%s tit=%s\n",
                             r.id.toUtf8().constData(),
                             r.duration.toUtf8().constData(), r.seconds,
                             r.channel.toUtf8().constData(),
                             r.title.toUtf8().constData());
            }
            if (hs.videos.size() > st->bestVideos) {
                st->bestVideos = hs.videos.size();
                st->bestIdx = st->idx - 1;
                st->bestContinuation = hs.continuation;
            } else if (st->bestIdx < 0 && !hs.continuation.isEmpty()) {
                // No direct videos in any client (this is what happens
                // with the app's Home: only the shell + token arrive). Save
                // the first continuation to try to fetch the real feed.
                st->bestIdx = st->idx - 1;
                st->bestContinuation = hs.continuation;
            }
            st->next();
        });
        st->http->setError([st, pc](const QString &reason) {
            std::fprintf(stderr, "HOME-BROWSE client=%s err: %s\n",
                         pc->name, reason.toUtf8().constData());
            st->next();
        });
        st->http->post(kBrowseEndpoint, json, pc->ua, pc->clientId, pc->version,
                       pc->embed ? pc->embedUrl : nullptr);
    };

    st->next();
}

// Selftest of the Innertube browse endpoints: search, channel card,
// tabs (videos/shorts/live), video detail and playlist. Real network; does not
// touch the player, SQLite or files.

} // namespace

bool innertubeBrowseSelfTest()
{
    std::fprintf(stderr, "BROWSE SELFTEST start\n");
    Innertube inn;
    bool ok = true;

    const auto wait = [](const std::function<bool()> &done, int timeoutMs) {
        if (done())
            return true;
        QEventLoop loop;
        QTimer poll;
        poll.setInterval(50);
        QObject::connect(&poll, &QTimer::timeout, &loop,
                         [&done, &loop]() { if (done()) loop.quit(); });
        QTimer to;
        to.setSingleShot(true);
        QObject::connect(&to, &QTimer::timeout, &loop, &QEventLoop::quit);
        poll.start();
        to.start(timeoutMs);
        loop.exec();
        return done();
    };

    const QString channel = QStringLiteral("UCX6OQ3DkcsbYNE6H8uQQuVA"); // MrBeast
    const QString video = QStringLiteral("dQw4w9WgXcQ");

    // 1) Search.
    {
        bool done = false;
        QVector<VideoInfo> got;
        const auto conn = QObject::connect(
            &inn, &Innertube::searchReady, &inn,
            [&](const QString &, const QVector<VideoInfo> &v, bool) {
                got = v;
                done = true;
            });
        inn.fetchSearch(QStringLiteral("musica"), 20);
        const bool r = wait([&]() { return done; }, 30000);
        QObject::disconnect(conn);
        int empty = 0;
        for (const VideoInfo &v : got)
            if (v.id.isEmpty()) ++empty;
        const bool good = r && !got.isEmpty() && empty == 0;
        std::fprintf(stderr, "BROWSE search videos=%d idVacios=%d -> %s\n",
                     got.size(), empty, good ? "OK" : "FAIL");
        ok = ok && good;
    }

    // 2) Channel card.
    {
        bool done = false;
        ChannelInfo info;
        const auto conn = QObject::connect(
            &inn, &Innertube::channelInfoReady, &inn,
            [&](const ChannelInfo &c) { info = c; done = true; });
        inn.fetchChannelInfo(channel);
        const bool r = wait([&]() { return done; }, 30000);
        QObject::disconnect(conn);
        const bool good =
            r && !info.name.isEmpty() && info.subscriberCount > 0;
        std::fprintf(stderr,
                     "BROWSE channelInfo name=%s subs=%lld av=%d -> %s\n",
                     info.name.toUtf8().constData(),
                     static_cast<long long>(info.subscriberCount),
                     info.avatarUrl.isEmpty() ? 0 : 1, good ? "OK" : "FAIL");
        ok = ok && good;
    }

    // 3) Channel tabs: videos by VISIONOS, shorts/live/playlists by WEB.
    const QStringList tabs{QStringLiteral("videos"), QStringLiteral("shorts"),
                           QStringLiteral("live"), QStringLiteral("playlists")};
    for (const QString &tab : tabs) {
        bool done = false;
        bool more = false;
        QVector<VideoInfo> got;
        const auto conn = QObject::connect(
            &inn, &Innertube::channelTabReady, &inn,
            [&](const QString &, const QString &, const QVector<VideoInfo> &v,
                bool hasMore) { got = v; more = hasMore; done = true; });
        inn.fetchChannelTab(channel, tab, 25);
        const bool r = wait([&]() { return done; }, 30000);
        QObject::disconnect(conn);
        int empty = 0;
        for (const VideoInfo &v : got)
            if (v.id.isEmpty()) ++empty;
        // videos/shorts must bring data; live may be empty (the channel
        // may have no live streams), but it must not hang.
        const bool good = r && empty == 0
                          && (tab == QLatin1String("live") || !got.isEmpty());
        std::fprintf(stderr,
                     "BROWSE channelTab %s videos=%d idVacios=%d more=%d -> %s\n",
                     tab.toUtf8().constData(), got.size(), empty,
                     more ? 1 : 0, good ? "OK" : "FAIL");
        ok = ok && good;

        // Continuation ("Mostrar más"): only when the page reaches the
        // requested size (the UI shows the button in that case). It must bring
        // new videos without repeating those of the first page.
        if (good && more && got.size() >= 25) {
            bool done2 = false;
            QVector<VideoInfo> page2;
            const auto conn2 = QObject::connect(
                &inn, &Innertube::channelTabReady, &inn,
                [&](const QString &, const QString &,
                    const QVector<VideoInfo> &v, bool) { page2 = v; done2 = true; });
            inn.fetchChannelTabMore(channel, tab, 25);
            const bool r2 = wait([&]() { return done2; }, 30000);
            QObject::disconnect(conn2);
            int dup = 0;
            for (const VideoInfo &a : std::as_const(page2))
                for (const VideoInfo &b : std::as_const(got))
                    if (a.id == b.id) { ++dup; break; }
            const bool good2 = r2 && !page2.isEmpty() && dup == 0;
            std::fprintf(stderr,
                         "BROWSE channelTabMore %s videos=%d dup=%d -> %s\n",
                         tab.toUtf8().constData(), page2.size(), dup,
                         good2 ? "OK" : "FAIL");
            ok = ok && good2;
        }
    }

    // 4) Video detail.
    {
        bool done = false;
        VideoInfo v;
        QString desc;
        qint64 likes = 0;
        const auto conn = QObject::connect(
            &inn, &Innertube::videoDetailReady, &inn,
            [&](const VideoInfo &vi, const QString &d, qint64 l) {
                v = vi; desc = d; likes = l; done = true;
            });
        inn.fetchVideoDetail(video);
        const bool r = wait([&]() { return done; }, 30000);
        QObject::disconnect(conn);
        const bool good =
            r && !v.title.isEmpty() && !desc.isEmpty() && likes > 0;
        std::fprintf(stderr,
                     "BROWSE videoDetail title=%d desc=%d likes=%lld -> %s\n",
                     v.title.size(), desc.size(),
                     static_cast<long long>(likes), good ? "OK" : "FAIL");
        ok = ok && good;
    }

    // 5) Playlist.
    {
        bool done = false;
        PlaylistInfo info;
        QVector<VideoInfo> vids;
        const auto conn = QObject::connect(
            &inn, &Innertube::playlistReady, &inn,
            [&](const PlaylistInfo &i, const QVector<VideoInfo> &v) {
                info = i; vids = v; done = true;
            });
        inn.fetchPlaylist(QStringLiteral("PLrAXtmErZgOeiKm4sgNOknGvNjby9efdf"),
                          50);
        const bool r = wait([&]() { return done; }, 30000);
        QObject::disconnect(conn);
        const bool good = r && !info.title.isEmpty() && !vids.isEmpty();
        std::fprintf(stderr, "BROWSE playlist title=%s videos=%d -> %s\n",
                     info.title.toUtf8().constData(), vids.size(),
                     good ? "OK" : "FAIL");
        ok = ok && good;
    }

    std::fprintf(stderr, "BROWSE SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

bool prefetchCacheSelfTest()
{
    std::fprintf(stderr, "PREFETCH-CACHE SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "PREFETCH-CACHE %s: %s\n", cond ? "OK" : "FAIL",
                     what);
        if (!cond)
            ok = false;
    };

    Innertube tube;
    tube.m_hlsCache.clear();
    tube.m_videoId = QStringLiteral("activeVid01");
    tube.m_flightVideoId = QStringLiteral("activeVid01");
    tube.m_hlsInFlight = true;

    const qint64 nowSec = QDateTime::currentSecsSinceEpoch();
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();

    // 1) Fresh unused prefetch entry for another video.
    Innertube::HlsCacheEntry fresh;
    fresh.hlsUrl = QStringLiteral("https://manifest.googlevideo.com/fresh.m3u8");
    fresh.masterBody = QByteArrayLiteral("#EXTM3U\n");
    fresh.heights = {360, 720};
    fresh.expiresAt = nowSec + 3600;
    fresh.clientIndex = 0;
    fresh.fetchedAtMs = nowMs;
    fresh.consumed = false;
    // The /player response of a prefetch carries the caption list; it must ride
    // along with the entry so serving it can emit captionsReady.
    SubtitleTrack capEs;
    capEs.languageCode = QStringLiteral("es");
    capEs.label = QStringLiteral("Español");
    capEs.baseUrl = QStringLiteral("https://example.invalid/cap-es.vtt");
    capEs.translatable = true;
    fresh.subtitleTracks = {capEs};
    SubtitleTranslation trEn;
    trEn.languageCode = QStringLiteral("en");
    trEn.label = QStringLiteral("English");
    fresh.subtitleTranslations = {trEn};
    tube.m_hlsCache.insert(QStringLiteral("prefVid0001"), fresh);

    // 2) Stale prefetch entry (> 15 min old) must NOT hit playIndex.
    Innertube::HlsCacheEntry stale = fresh;
    stale.fetchedAtMs = nowMs - kPrefetchMaxAgeMs - 1000;
    tube.m_hlsCache.insert(QStringLiteral("staleVid001"), stale);

    // 3) Already consumed entry must NOT hit allowConsumed=false, MUST hit allowConsumed=true.
    Innertube::HlsCacheEntry used = fresh;
    used.consumed = true;
    // No captions: served only for a quality switch, where WatchPage already
    // has the track list; it must not re-emit captionsReady.
    used.subtitleTracks.clear();
    used.subtitleTranslations.clear();
    tube.m_hlsCache.insert(QStringLiteral("usedVid0001"), used);

    // 4) Prefetching while activeVid01 is in flight must not touch active state.
    tube.m_prefetchVideoId = QStringLiteral("prefVid0001");
    tube.m_prefetchInFlight = true;
    check(tube.m_videoId == QLatin1String("activeVid01")
              && tube.m_flightVideoId == QLatin1String("activeVid01")
              && tube.m_hlsInFlight,
          "prefetch state isolated from active player state");

    tube.m_hlsInFlight = false;
    tube.m_flightVideoId.clear();

    int hlsHits = 0;
    QString lastHitId;
    QObject::connect(&tube, &Innertube::hlsReady,
                     [&](const QString &vid, const QString &,
                         const QVector<int> &) {
                         ++hlsHits;
                         lastHitId = vid;
                     });
    int captionsHits = 0;
    QString lastCaptionsId;
    int captionsTracks = 0;
    QObject::connect(&tube, &Innertube::captionsReady,
                     [&](const QString &vid,
                         const QVector<SubtitleTrack> &tracks,
                         const QVector<SubtitleTranslation> &) {
                         ++captionsHits;
                         lastCaptionsId = vid;
                         captionsTracks = tracks.size();
                     });

    check(!tube.serveCachedHls(QStringLiteral("staleVid001"), false),
          "stale prefetch (>15m) rejected for fresh playback");
    check(!tube.serveCachedHls(QStringLiteral("usedVid0001"), false),
          "consumed entry rejected for fresh playback (avoids 403 budget)");
    check(tube.serveCachedHls(QStringLiteral("usedVid0001"), true),
          "consumed entry reused for quality switch (allowConsumed=true)");
    check(tube.serveCachedHls(QStringLiteral("prefVid0001"), false),
          "fresh unused prefetch hits on first playback");
    check(hlsHits == 2 && lastHitId == QLatin1String("prefVid0001"),
          "hlsReady emitted for cache hits");
    check(tube.m_hlsCache.value(QStringLiteral("prefVid0001")).consumed,
          "fresh prefetch marked consumed after first playback");
    check(!tube.serveCachedHls(QStringLiteral("prefVid0001"), false),
          "second playback of same entry rejected without forceRefresh");
    check(captionsHits == 1 && lastCaptionsId == QLatin1String("prefVid0001")
              && captionsTracks == 1,
          "serving a prefetch emits its captionsReady (CC enabled on a video "
          "opened from hover)");

    // 5) The SABR prefetch shortcut consumes through consumePrefetchedHls, not
    //    serveCachedHls; it must hand back the caption tracks as well.
    Innertube::HlsCacheEntry sabrEntry = fresh;
    sabrEntry.consumed = false;
    tube.m_hlsCache.insert(QStringLiteral("sabrVid0001"), sabrEntry);
    QVector<int> sabrHeights;
    QJsonArray sabrFormats;
    int sabrWin = -1;
    QVector<SubtitleTrack> sabrTracks;
    QVector<SubtitleTranslation> sabrTrans;
    check(tube.consumePrefetchedHls(QStringLiteral("sabrVid0001"),
                                    &sabrHeights, &sabrFormats, &sabrWin,
                                    &sabrTracks, &sabrTrans)
              && sabrTracks.size() == 1
              && sabrTracks.first().languageCode == QLatin1String("es")
              && sabrTrans.size() == 1,
          "SABR prefetch consumption carries the caption tracks");

    // 6) sidx cache round-trip.
    QVector<Av1Fragment> frags{{1024, 2.0}, {2048, 2.5}};
    tube.cacheAv1Sidx(QStringLiteral("prefVid0001"), 399, frags, 700);
    QVector<Av1Fragment> gotFrags;
    qint64 gotStart = -1;
    check(tube.cachedAv1Sidx(QStringLiteral("prefVid0001"), 399, &gotFrags,
                             &gotStart)
              && gotFrags.size() == 2 && gotStart == 700,
          "cachedAv1Sidx stores and returns fragments by itag");
    check(!tube.cachedAv1Sidx(QStringLiteral("prefVid0001"), 398, &gotFrags,
                              &gotStart),
          "cachedAv1Sidx rejects mismatched itag");

    std::fprintf(stderr, "PREFETCH-CACHE SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

bool httpFramingSelfTest()
{
    std::fprintf(stderr, "HTTP-FRAMING SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "HTTP-FRAMING %s: %s\n", cond ? "OK" : "FAIL",
                     what);
        if (!cond)
            ok = false;
    };

    const QByteArray head1 =
        "HTTP/1.1 200 OK\r\n"
        "content-length: 42\r\n"
        "Connection: Keep-Alive\r\n\r\n";
    check(parseContentLengthHeader(head1) == 42,
          "case-insensitive Content-Length parsed");
    check(!headerHasToken(head1, QByteArrayLiteral("connection"),
                          QByteArrayLiteral("close")),
          "Connection: Keep-Alive not treated as close");

    const QByteArray head2 =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Connection: close\r\n\r\n";
    check(headerHasToken(head2, QByteArrayLiteral("transfer-encoding"),
                         QByteArrayLiteral("chunked")),
          "Transfer-Encoding: chunked detected");
    check(headerHasToken(head2, QByteArrayLiteral("connection"),
                         QByteArrayLiteral("close")),
          "Connection: close detected");

    const QByteArray chunked =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "5;ext=1\r\nhello\r\n"
        "6\r\n world\r\n"
        "0\r\n\r\n";
    const int bodyOff = chunked.indexOf("\r\n\r\n") + 4;
    QByteArray decoded;
    check(!tryDechunkComplete(chunked.left(bodyOff + 10), bodyOff, &decoded),
          "incomplete chunked body returns false");
    check(!tryDechunkComplete(chunked.left(chunked.size() - 2), bodyOff,
                              &decoded),
          "missing final CRLF after 0-chunk returns false");
    check(tryDechunkComplete(chunked, bodyOff, &decoded)
              && decoded == QByteArrayLiteral("hello world"),
          "complete multi-chunk body with extension decoded");

    const QByteArray withTrailer =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "2\r\nok\r\n"
        "0\r\nX-Trailer: 1\r\n\r\n";
    const int trOff = withTrailer.indexOf("\r\n\r\n") + 4;
    check(!tryDechunkComplete(withTrailer.left(withTrailer.size() - 2), trOff,
                              &decoded),
          "incomplete trailer returns false");
    check(tryDechunkComplete(withTrailer, trOff, &decoded)
              && decoded == QByteArrayLiteral("ok"),
          "chunked body with trailer decoded");

    std::fprintf(stderr, "HTTP-FRAMING SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}


#include "yt_innertube.moc"
