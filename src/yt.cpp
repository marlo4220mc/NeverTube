#include "yt.h"

#include <QDateTime>
#include <QtMath>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTextStream>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <cstdio>
#include <limits>
#include <memory>
#include <utility>

#include "debug.h"
#include "db/repositories.h"
#include "i18n.h"
#include "reels_filter.h"
#include "sabr/sabr_session.h"

namespace {

bool sabrEnabled()
{
    return qEnvironmentVariable("NEVERTUBE_SABR") != QLatin1String("0");
}

// Sentinel for m_winningClient (Innertube client indexes are >= 0).
constexpr int kResolveUnknown = -2;    // no winner registered yet

// Returns the value of the given EXT-X-MEDIA attribute (e.g. LANGUAGE, NAME).
QString mediaAttr(const QString &line, const QLatin1String attr)
{
    const QString needle = QLatin1String(attr.data()) + QStringLiteral("=\"");
    const int pos = line.indexOf(needle);
    if (pos < 0)
        return QString();
    const int start = pos + needle.size();
    const int end = line.indexOf(QLatin1Char('"'), start);
    if (end < 0)
        return QString();
    return line.mid(start, end - start);
}

bool isOriginalAudio(const QString &line)
{
    return line.contains(QLatin1String("acont=original"))
        || line.contains(QLatin1String("acont%3Doriginal"));
}

namespace {
NextMode initNextMode() {
    const QByteArray raw = qgetenv("NEVERTUBE_NEXT_MODE").trimmed().toLower();
    if (raw == "none")
        return NextMode::None;
    if (raw == "suggestions")
        return NextMode::Suggestions;
    return NextMode::Radio;
}
NextMode g_nextMode = initNextMode();
}
QStringList selectAudioTracks(const QStringList &audioLines,
                              const QString &prefLang)
{
    QHash<QString, QStringList> byGroup;
    QList<QString> groupOrder;
    for (const QString &line : audioLines) {
        const QString group = mediaAttr(line, QLatin1String("GROUP-ID"));
        if (group.isEmpty())
            continue;
        if (!byGroup.contains(group))
            groupOrder.append(group);
        byGroup[group].append(line);
    }

    QStringList out;
    for (const QString &group : std::as_const(groupOrder)) {
        const QStringList tracks = byGroup.value(group);
        QString original;
        QString preflight;
        QStringList dubbed;
        for (const QString &t : tracks) {
            if (isOriginalAudio(t)) {
                original = t;
            } else {
                dubbed.append(t);
                if (preflight.isEmpty() && !prefLang.isEmpty()) {
                    const QString lang = mediaAttr(t, QLatin1String("LANGUAGE"));
                    if (lang.startsWith(prefLang, Qt::CaseInsensitive))
                        preflight = t;
                }
            }
        }
        if (!prefLang.isEmpty() && !preflight.isEmpty()) {
            // Preference found: that dub first (mpv picks it with
            // alang). The rest of the dubs in the group are discarded so as not to
            // bloat the master (it slows down video startup).
            out.append(preflight);
        }
        if (!original.isEmpty() && !out.contains(original)) {
            out.append(original);
        } else if (original.isEmpty() && !tracks.isEmpty()) {
            // No recognizable original track (videos without `acont=original`):
            // keep the first of the group so as not to leave the video without audio.
            out.append(tracks.first());
        }
    }
    return out;
}

} // namespace

Yt::Yt(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<QVector<VideoInfo>>("QVector<VideoInfo>");
    qRegisterMetaType<QVector<HomeSection>>("QVector<HomeSection>");
    qRegisterMetaType<ChannelInfo>("ChannelInfo");
    qRegisterMetaType<QVector<FormatInfo>>("QVector<FormatInfo>");
    qRegisterMetaType<StreamInfo>("StreamInfo");
    qRegisterMetaType<PlaylistInfo>("PlaylistInfo");
    qRegisterMetaType<Innertube::ShortsFeedKind>("Innertube::ShortsFeedKind");
    qRegisterMetaType<Innertube::ShortsFeedPage>("Innertube::ShortsFeedPage");
    qRegisterMetaType<CommentPage>("CommentPage");
    qRegisterMetaType<CommentBatch>("CommentBatch");
    qRegisterMetaType<QVector<SubtitleTrack>>("QVector<SubtitleTrack>");
    qRegisterMetaType<QVector<SubtitleTranslation>>("QVector<SubtitleTranslation>");
    connect(&m_innertube, &Innertube::captionsReady, this,
            &Yt::captionsReady);

    // /next: direct forwarding from Innertube to the rest of the app.
    connect(&m_innertube, &Innertube::relatedReady, this,
            &Yt::relatedReady);
    connect(&m_innertube, &Innertube::radioReady, this,
            &Yt::radioReady);
    connect(&m_innertube, &Innertube::currentDetailReady, this,
            &Yt::currentDetailReady);
    connect(&m_innertube, &Innertube::homeReady, this,
            &Yt::homeReady);
    connect(&m_innertube, &Innertube::homeMoreReady, this,
            &Yt::homeMoreReady);
    connect(&m_innertube, &Innertube::homeSectionsReady, this,
            &Yt::homeSectionsReady);
    connect(&m_innertube, &Innertube::homeMoreSectionsReady, this,
            &Yt::homeMoreSectionsReady);
    connect(&m_innertube, &Innertube::channelVideosReady, this,
            [this](const QString &, const QVector<VideoInfo> &videos) {
                emit channelVideosFinished(videos);
            });
    // Search, channel info/tabs, video detail and playlist via
    // Innertube: they are forwarded to the Yt signals the UI consumes.
    connect(&m_innertube, &Innertube::searchReady, this,
            [this](const QString &query, const QVector<VideoInfo> &videos,
                   bool) { emit searchFinished(query, videos); });
    connect(&m_innertube, &Innertube::suggestReady, this, &Yt::suggestReady);
    connect(&m_innertube, &Innertube::channelInfoReady, this,
            &Yt::channelInfoReady);
    connect(&m_innertube, &Innertube::channelTabReady, this,
            [this](const QString &channelId, const QString &tab,
                   const QVector<VideoInfo> &videos, bool hasMore) {
                QVector<VideoInfo> valid;
                const bool allowShorts = (tab == QLatin1String("shorts"));
                for (const VideoInfo &v : videos) {
                    if (v.isPlaylistEntry()
                        || (v.id.size() == 11 && (allowShorts || !v.isShort)))
                        valid.append(v);
                }
                emit channelTabVideosFinished(channelId, tab, valid, hasMore);
            });
    // Shorts feed of the Shorts tab: only the vertical entries travel (a
    // reel sequence is all Shorts by construction; the guard keeps the
    // contract even if the renderer changes).
    connect(&m_innertube, &Innertube::shortsFeedReady, this,
            [this](const Innertube::ShortsFeedPage &page,
                   Innertube::ShortsFeedKind kind) {
                auto filterShorts = [](const QVector<VideoInfo> &src) {
                    QVector<VideoInfo> valid;
                    for (const VideoInfo &v : src) {
                        if (v.id.size() == 11 && v.isShort
                            && !v.isPlaylistEntry())
                            valid.append(v);
                    }
                    return valid;
                };
                emit shortsFeedReady(filterShorts(page.entries),
                                     filterShorts(page.prevEntries), kind,
                                     m_innertube.shortsFeedHasContinuation(),
                                     m_innertube.shortsFeedHasPrev());
            });
    connect(&m_innertube, &Innertube::videoDetailReady, this,
            [this](const VideoInfo &video, const QString &description,
                   qint64 likeCount) {
                if (video.title.isEmpty()) {
                    emit detailFailed(video.id);
                    return;
                }
                emit detailReady(video, description, likeCount,
                                 QVector<FormatInfo>());
            });
    connect(&m_innertube, &Innertube::commentsReady, this,
            &Yt::commentsReady);
    connect(&m_innertube, &Innertube::commentsPageReady, this,
            &Yt::commentsPageReady);
    connect(&m_innertube, &Innertube::commentRepliesReady, this,
            &Yt::commentRepliesReady);
    connect(&m_innertube, &Innertube::commentsFailed, this,
            &Yt::commentsFailed);
    // A playlist or a mix opened from a card (Search, Channel) or from "A
    // continuación": only its VIDEOS travel to the UI (the ones with a real
    // video id), and the Shorts are left out like in every other list.
    connect(&m_innertube, &Innertube::playlistReady, this,
            [this](const PlaylistInfo &info,
                   const QVector<VideoInfo> &videos) {
                QVector<VideoInfo> valid;
                for (const VideoInfo &v : videos) {
                    if (v.id.size() == 11 && !v.isPlaylistEntry())
                        valid.append(v);
                }
                NT_DEBUG("E2E playlist ready id=%s videos=%d utiles=%d\n",
                         info.id.toUtf8().constData(), int(videos.size()),
                         int(valid.size()));
                emit playlistReady(info.id, reels::withoutShorts(valid));
            });
    // Video heights available for the resolutions menu:
    // they come from the HLS master (adaptiveFormats' videoHeights) and, as a
    // fallback, from /player (formatsReady). They do not affect the resolved
    // resolution; they only inform the UI so Auto does not hide qualities the video does have.
    connect(&m_innertube, &Innertube::hlsReady, this,
            [this](const QString &videoId, const QString &,
                   const QVector<int> &heights) {
                if (!heights.isEmpty())
                    emit streamHeightsReady(videoId, heights);
            });
    connect(&m_innertube, &Innertube::formatsReady, this,
            [this](const QString &videoId, const QJsonArray &formats, int) {
                QVector<int> heights;
                for (const QJsonValue &val : formats) {
                    const QJsonObject f = val.toObject();
                    const QString mime =
                        f.value(QStringLiteral("mimeType")).toString();
                    const int w = f.value(QStringLiteral("width")).toInt(0);
                    const int h = nominalVideoHeight(
                        w, f.value(QStringLiteral("height")).toInt(0));
                    if (mime.startsWith(QLatin1String("video/")) && h > 0
                        && !heights.contains(h))
                        heights.append(h);
                }
                std::sort(heights.begin(), heights.end());
                if (!heights.isEmpty())
                    emit streamHeightsReady(videoId, heights);
                // The VARIANTS (height, codec and real size): the menu of
                // the download offers them. They come with the player
                // response, so nothing is asked for a second time.
                const QVector<VideoVariant> variants =
                    videoVariantsOf(formats);
                if (!variants.isEmpty())
                    emit streamVariantsReady(videoId, variants);
            });
    connect(&m_innertube, &Innertube::prefetchReady, this,
            [this](const QString &videoId, const QJsonArray &formats,
                   bool isLive) {
                if (!sabrEnabled() || isLive)
                    return;
                const int maxH = m_prefetchHeights.value(videoId, 1080);
                for (const PrefetchedSabr &p : std::as_const(m_prefetchedSabr)) {
                    if (p.videoId == videoId && p.maxHeight == maxH
                        && p.session && !p.session->hasFailed())
                        return;
                }
                sabr::SabrConfig sabrCfg;
                if (!buildSabrConfig(videoId, formats, maxH, &sabrCfg))
                    return;
                auto *sess = new sabr::SabrSession(sabrCfg, this);
                sess->setPrefetchOnly(true);
                connect(sess, &sabr::SabrSession::failed, this,
                        [this, sess](const QString &) {
                            for (int i = 0; i < m_prefetchedSabr.size(); ++i) {
                                if (m_prefetchedSabr[i].session == sess) {
                                    m_prefetchedSabr.removeAt(i);
                                    break;
                                }
                            }
                            sess->deleteLater();
                        });
                m_prefetchedSabr.append(PrefetchedSabr{videoId, maxH, sess});
                while (m_prefetchedSabr.size() > 2) {
                    const PrefetchedSabr old = m_prefetchedSabr.takeFirst();
                    if (old.session) {
                        old.session->stop();
                        old.session->deleteLater();
                    }
                }
                NT_DEBUG("E2E sabr prefetch start id=%s maxH=%d\n",
                         videoId.toUtf8().constData(), maxH);
                sess->start();
            });
}

void Yt::setVisitorStorage(SettingsRepo *settings)
{
    m_visitorStore = settings;
    if (!settings)
        return;
    // Reuse a persisted, non-expired visitorData: it avoids the startup
    // sw.js_data GET and one RTT before the POST /player.
    const QString saved =
        settings->getString(QStringLiteral("visitorData"));
    const qlonglong savedExp =
        settings->getInt(QStringLiteral("visitorDataExpiresAt"), 0);
    if (!saved.isEmpty())
        m_innertube.seedVisitorData(saved, savedExp);
    // and save the new ones that arrive at runtime.
    connect(&m_innertube, &Innertube::visitorDataReady, this,
            [this](const QString &data, qlonglong expiresAt) {
                if (!m_visitorStore)
                    return;
                m_visitorStore->set(QStringLiteral("visitorData"), data);
                m_visitorStore->set(QStringLiteral("visitorDataExpiresAt"),
                                    QString::number(expiresAt));
            });
}

NextMode nextMode()
{
    return g_nextMode;
}

void setNextMode(NextMode m)
{
    g_nextMode = m;
}

void Yt::relatedVideos(const QString &videoId)
{
    m_innertube.fetchNext(videoId);
}

void Yt::currentDetail(const QString &videoId)
{
    m_innertube.fetchCurrentDetail(videoId);
}

void Yt::comments(const QString &videoId)
{
    m_innertube.fetchComments(videoId);
}

void Yt::commentsMore(const QString &videoId, const QString &continuation)
{
    m_innertube.fetchCommentsPage(videoId, continuation, false);
}

void Yt::commentsSort(const QString &videoId, const QString &continuation)
{
    m_innertube.fetchCommentsPage(videoId, continuation, true);
}

void Yt::commentReplies(const QString &videoId, const QString &commentId,
                        const QString &continuation)
{
    m_innertube.fetchCommentReplies(videoId, commentId, continuation);
}

void Yt::radioVideos(const QString &videoId)
{
    m_innertube.fetchRadio(videoId);
}

void Yt::radioMore()
{
    m_innertube.fetchRadioMore();
}

void Yt::playlistVideos(const QString &playlistId)
{
    m_innertube.fetchPlaylist(playlistId);
}

void Yt::home()
{
    m_innertube.fetchHome();
}

void Yt::homeMore()
{
    m_innertube.fetchHomeMore();
}

QString Yt::videoIdFromUrl(const QString &url)
{
    if (url.size() == 11 && !url.contains(QStringLiteral("youtube")))
        return url;
    const QUrl parsed(url);
    const QUrlQuery query(parsed);
    const QString v = query.queryItemValue(QStringLiteral("v"));
    if (v.size() == 11)
        return v;
    const QString path = parsed.path();
    if (path.startsWith(QStringLiteral("/shorts/")))
        return path.mid(8, 11);
    if (parsed.host() == QLatin1String("youtu.be"))
        return path.mid(1, 11);
    return QString();
}

void Yt::setAudioLanguage(const QString &lang)
{
    const QString clean = lang.trimmed();
    m_audioLang = clean.compare(QLatin1String("original"),
                                Qt::CaseInsensitive) == 0
            ? QString()
            : clean;
    // Propagate the language to Innertube so /next and /player deliver
    // translated titles and descriptions (hl). original keeps "es" by
    // default (avoids automatic auto-translation to English).
    const QString hl = m_audioLang.isEmpty() ? QStringLiteral("es")
                                             : m_audioLang;
    m_innertube.setHl(hl);
}

QString Yt::audioLanguage() const
{
    return m_audioLang;
}

void Yt::setCodecProfile(CodecProfile profile)
{
    m_codecProfile = profile;
}

void Yt::setNoAv1(bool on)
{
    m_noAv1 = on;
}

void Yt::search(const QString &query, int limit, int offset,
                const QString &params)
{
    // Innertube: offset 0 = first page; offset > 0 = continuation.
    if (offset <= 0) {
        m_searchQuery = query;
        m_innertube.fetchSearch(query, limit, params);
    } else {
        m_innertube.fetchSearchMore(limit);
    }
}

void Yt::suggest(const QString &query)
{
    m_innertube.fetchSuggest(query);
}

void Yt::channelVideos(const QString &channelId, int limit)
{
    Q_UNUSED(limit);
    // Innertube: browse of the channel's "Vídeos" tab (compactVideoRenderer).
    m_innertube.fetchChannelVideos(channelId);
}

void Yt::channelTabVideos(const QString &channelId, const QString &tab, int limit,
                          int offset)
{
    if (offset <= 0)
        m_innertube.fetchChannelTab(channelId, tab, limit);
    else
        m_innertube.fetchChannelTabMore(channelId, tab, limit);
}

void Yt::channelShortsMore(const QString &channelId)
{
    m_innertube.fetchChannelTabMore(channelId, QStringLiteral("shorts"), 50);
}

bool Yt::channelShortsHasMore(const QString &channelId) const
{
    return m_innertube.hasChannelTabContinuation(
        channelId, QStringLiteral("shorts"));
}

bool Yt::channelShortsCanRequestMore(const QString &channelId) const
{
    return m_innertube.canContinueChannelTab(
        channelId, QStringLiteral("shorts"));
}

void Yt::shortsFeed(const QString &seedVideoId)
{
    m_innertube.fetchShortsFeed(seedVideoId);
}

void Yt::shortsFeedMore()
{
    m_innertube.fetchShortsFeedMore();
}

void Yt::shortsFeedPrev()
{
    m_innertube.fetchShortsFeedPrev();
}

void Yt::shortsFeedRefresh()
{
    m_innertube.refreshShortsFeed();
}

void Yt::shortsFeedSoftRefresh(const QString &token)
{
    m_innertube.softRefreshShortsFeed(token);
}

void Yt::shortsFeedReseed(const QString &seedVideoId)
{
    m_innertube.reseedShortsFeed(seedVideoId);
}

bool Yt::shortsFeedHasMore() const
{
    return m_innertube.shortsFeedHasContinuation();
}

bool Yt::shortsFeedHasPrev() const
{
    return m_innertube.shortsFeedHasPrev();
}

bool Yt::shortsFeedHasRefresh() const
{
    return m_innertube.shortsFeedHasRefresh();
}

bool Yt::shortsFeedInFlight() const
{
    return m_innertube.shortsFeedInFlight();
}

bool Yt::shortsFeedPending() const
{
    return m_innertube.shortsFeedPending();
}

bool Yt::shortsFeedCanRequestMore() const
{
    return m_innertube.canContinueShortsFeed();
}

bool Yt::shortsFeedCanRequestPrev() const
{
    return m_innertube.canPrevShortsFeed();
}

QString Yt::shortsFeedSoftRefreshToken() const
{
    return m_innertube.shortsFeedSoftRefreshToken();
}

void Yt::channelInfo(const QString &channelId)
{
    m_innertube.fetchChannelInfo(channelId);
}

void Yt::getDetail(const QString &videoId)
{
    // Video detail (translated title, description, views, date and likes)
    // from Innertube's /next.
    m_innertube.fetchVideoDetail(videoId);
}

void Yt::getShortsSource(const QString &videoId)
{
    auto *guard = new QObject(this);
    connect(&m_innertube, &Innertube::videoDetailReady, guard,
            [this, guard, videoId](const VideoInfo &video,
                                   const QString &description, qint64 likes) {
                if (video.id != videoId)
                    return;
                guard->deleteLater();
                Q_UNUSED(description);
                Q_UNUSED(likes);
                VideoInfo result = video;
                result.isShort = true;
                emit shortsSourceReady(result);
            });
    connect(&m_innertube, &Innertube::failed, guard,
            [this, guard, videoId](const QString &id, const QString &) {
                if (id != videoId)
                    return;
                guard->deleteLater();
                emit shortsSourceFailed(videoId);
            });
    m_innertube.fetchVideoDetail(videoId);
}

void Yt::resolveStream(const QString &videoId, int maxHeight,
                       bool forceRefresh, bool allowConsumed,
                       const QString &playerParams,
                       const QString &reelWatchParams)
{
    const int winning = m_winningClient.value(videoId, kResolveUnknown);
    NT_DEBUG("E2E resolveStream id=%s maxH=%d winner=%d refresh=%d reuse=%d\n",
             videoId.toUtf8().constData(), maxHeight, winning,
             int(forceRefresh), int(allowConsumed));
    resolveViaInnertube(videoId, maxHeight, winning, forceRefresh,
                        allowConsumed, playerParams, reelWatchParams);
}

void Yt::prefetchStream(const QString &videoId, int maxHeight,
                        const QString &playerParams,
                        const QString &reelWatchParams)
{
    m_prefetchHeights.insert(videoId, maxHeight);
    if (m_prefetchHeights.size() > 32) {
        m_prefetchHeights.clear();
        m_prefetchHeights.insert(videoId, maxHeight);
    }
    m_innertube.prefetchPlayer(videoId, maxHeight,
                               m_codecProfile == CodecProfile::Modern,
                               playerParams, reelWatchParams);
}

void Yt::clearPrefetchedSabr()
{
    for (const PrefetchedSabr &p : std::as_const(m_prefetchedSabr)) {
        if (p.session) {
            p.session->stop();
            p.session->deleteLater();
        }
    }
    m_prefetchedSabr.clear();
}

void Yt::rotateStreamSession()
{
    clearPrefetchedSabr();
    m_innertube.rotateSession();
}

void Yt::stopActiveStreams()
{
    for (const auto &pair : std::as_const(m_sabrSessions)) {
        m_hls.unregisterSabrSession(pair.first);
        if (pair.second) {
            disconnect(pair.second, nullptr, this, nullptr);
            pair.second->stop();
            pair.second->deleteLater();
        }
    }
    m_sabrSessions.clear();
}

// The ADAPTIVE FORMATS of a video, for the downloader.
//
// The player path (resolveStream) serves a FILTERED master: it keeps one
// variant and rewrites the audio renditions, and it writes the result to a
// file for the local HLS server. The downloader needs the formats as they
// are: it picks the variant and the audio track itself, and it downloads
// both BY BYTE RANGE (the sidx of each one says where every fragment
// starts).
//
// So this is a separate request path that does NOT touch the player.
void Yt::requestAdaptiveFormats(const QString &videoId, bool forceRefresh)
{
    auto *guard = new QObject(this);
    auto *innTube = &m_innertube;

    connect(innTube, &Innertube::failed, guard,
            [this, guard, videoId](const QString &vid, const QString &reason) {
                if (vid != videoId)
                    return;
                guard->deleteLater();
                emit adaptiveFormatsFailed(videoId, reason);
            });

    connect(innTube, &Innertube::formatsReady, guard,
            [this, guard, videoId](const QString &vid, const QJsonArray &formats,
                                  int) {
                if (vid != videoId)
                    return;
                guard->deleteLater();
                emit adaptiveFormatsReady(videoId, formats);
            });
    connect(innTube, &Innertube::formatsFailed, guard,
            [this, guard, videoId](const QString &vid) {
                if (vid != videoId)
                    return;
                guard->deleteLater();
                emit adaptiveFormatsFailed(videoId, QStringLiteral("formats"));
            });

    // The player response gives the formats. It is the OWN path of the
    // downloader (not the fetchHls of the player): the player may have a
    // request in flight and the single-flight of fetchHls would then do
    // nothing, leaving the downloader waiting forever.
    innTube->fetchAdaptiveFormats(videoId, forceRefresh);
}

void Yt::resolveViaInnertube(const QString &videoId, int maxHeight,
                             int preferredClient, bool forceRefresh,
                             bool allowConsumed,
                             const QString &playerParams,
                             const QString &reelWatchParams)
{
    auto *guard = new QObject(this);
    auto *innTube = &m_innertube;
    const int gen = ++m_resolveGen;

    if (sabrEnabled() && !forceRefresh && !m_sabrBlockedIds.contains(videoId)) {
        for (int i = 0; i < m_prefetchedSabr.size(); ++i) {
            const PrefetchedSabr &p = m_prefetchedSabr.at(i);
            if (p.videoId == videoId && p.maxHeight == maxHeight && p.session
                && !p.session->hasFailed()) {
                sabr::SabrSession *sess = p.session;
                m_prefetchedSabr.removeAt(i);
                disconnect(sess, nullptr, this, nullptr);
                sess->setPrefetchOnly(false);

                auto emitPrefetched = [this, guard, innTube, videoId, gen,
                                       sess]() {
                    QVector<int> heights;
                    QJsonArray formats;
                    int winClient = 0;
                    QVector<SubtitleTrack> subtitleTracks;
                    QVector<SubtitleTranslation> subtitleTranslations;
                    innTube->consumePrefetchedHls(
                        videoId, &heights, &formats, &winClient,
                        &subtitleTracks, &subtitleTranslations);
                    // The prefetched /player carried the caption list; the
                    // active path emits it from handlePlayerResponse, this
                    // shortcut never does. Without it, CC stayed disabled on
                    // videos opened from their hover prefetch.
                    if (!subtitleTracks.isEmpty())
                        emit captionsReady(videoId, subtitleTracks,
                                           subtitleTranslations);
                    if (!heights.isEmpty())
                        emit streamHeightsReady(videoId, heights);
                    if (!formats.isEmpty()) {
                        const QVector<VideoVariant> vars =
                            videoVariantsOf(formats);
                        if (!vars.isEmpty())
                            emit streamVariantsReady(videoId, vars);
                    }
                    const QString origin = m_hls.start();
                    if (origin.isEmpty()) {
                        sess->stop();
                        sess->deleteLater();
                        guard->deleteLater();
                        emit resolveError(
                            QStringLiteral("No se pudo iniciar el servidor local."));
                        return;
                    }
                    const QString sid =
                        QStringLiteral("%1_%2").arg(videoId).arg(gen);
                    trackSabrSession(sid, sess);
                    StreamInfo s;
                    s.url = origin + QStringLiteral("/sabr/") + sid
                        + QStringLiteral("/master.m3u8");
                    const int nomH = nominalVideoHeight(
                        sess->config().videoWidth, sess->config().videoHeight);
                    s.label = QString::number(nomH) + QLatin1Char('p');
                    s.height = nomH;
                    s.multipleUrls = false;
                    s.canBeLive = false;
                    s.isLive = false;
                    m_winningClient[videoId] = winClient;
                    NT_DEBUG("E2E sabr prefetch emit %dp url=%s\n",
                             nomH, s.url.toUtf8().constData());
                    guard->deleteLater();
                    emit streamReady(s);
                };

                if (sess->isReady()) {
                    emitPrefetched();
                    return;
                }
                connect(sess, &sabr::SabrSession::ready, guard,
                        [this, gen, sess, emitPrefetched]() {
                            if (gen != m_resolveGen) {
                                sess->stop();
                                sess->deleteLater();
                                return;
                            }
                            emitPrefetched();
                        });
                connect(sess, &sabr::SabrSession::failed, guard,
                        [this, guard, videoId, maxHeight, preferredClient,
                         playerParams, reelWatchParams, forceRefresh,
                         allowConsumed, gen, sess](
                            const QString &reason) {
                            sess->deleteLater();
                            if (m_sabrBlockedIds.size() > 64)
                                m_sabrBlockedIds.clear();
                            m_sabrBlockedIds.insert(videoId);
                            if (gen != m_resolveGen)
                                return;
                            NT_DEBUG("E2E sabr prefetch fallback (%s)\n",
                                     reason.toUtf8().constData());
                            guard->deleteLater();
                            resolveViaInnertube(videoId, maxHeight,
                                                preferredClient, forceRefresh,
                                                allowConsumed, playerParams,
                                                reelWatchParams);
                        });
                return;
            }
        }
    }

    QMetaObject::Connection guardFail;
    guardFail = connect(innTube, &Innertube::failed, guard,
            [this, guard, videoId, gen](const QString &vid,
                                        const QString &reason) {
                if (vid != videoId || gen != m_resolveGen)
                    return;
                guard->deleteLater();
                qWarning("yt: innertube falló para %s (%s)",
                         vid.toUtf8().constData(), reason.toUtf8().constData());
                emit resolveError(
                    nt::tr("error.resolve").arg(reason));
            });

    // Primary HLS (YouTube master, no throttle), edge as fallback:
    // handlePlayer emits formatsReady and hlsReady at the same instant, but the
    // HLS flow needs a round-trip (fetchMaster) before emitting streamReady.
    // The edge (direct adaptive URL) is ~32x slower (YouTube throttle)
    // but does not require that round-trip. So as not to lose the speed of HLS, we
    // let it win: formatsReady only STORES the edge combo as a fallback
    // (m_edgeFallback) without emitting it; masterReady wins if the master is
    // filterable, and if not, the stored edge is emitted.
    QSharedPointer<QString> edgeUrl(new QString),
                                     edgeAudioUrl(new QString);
    QSharedPointer<int> edgeH(new int(0));
    // Synthetic AV1 HLS (if the profile prefers it): it is built in
    // formatsReady (or asynchronously via av1SidxReady) and wins in hlsReady,
    // before requesting YouTube's master.
    QSharedPointer<QString> av1Hls(new QString);
    QSharedPointer<int> av1H(new int(0));
    QSharedPointer<QJsonArray> cachedFormats(new QJsonArray);
    QSharedPointer<bool> av1SidxPending(new bool(false));
    QSharedPointer<bool> sabrPending(new bool(false));
    QSharedPointer<bool> hlsArrived(new bool(false));
    QSharedPointer<QString> pendingHlsUrl(new QString);
    QSharedPointer<QVector<int>> pendingHeights(new QVector<int>);

    // Emits the AV1 HLS if formatsReady built it (always before
    // hlsReady) and there is audio. Returns true if streamReady was already emitted.
    const auto emitAv1 = [this, innTube, videoId, av1Hls, av1H,
                          edgeAudioUrl]() -> bool {
        if (av1Hls->isEmpty() || edgeAudioUrl->isEmpty())
            return false;
        const QString origin = m_hls.start();
        if (origin.isEmpty())
            return false;
        StreamInfo s;
        s.url = origin + QLatin1Char('/') + videoId + QLatin1String(".m3u8");
        s.audioUrl = *edgeAudioUrl;
        s.label = QString::number(*av1H) + QLatin1Char('p');
        s.height = *av1H;
        s.multipleUrls = false;
        // Built from a finite fMP4 (VOD+ENDLIST): it is NEVER a live stream,
        // even though mpv reports unstable durations while it loads the ranges.
        s.canBeLive = false;
        m_winningClient[videoId] = innTube->lastWinClient();
        NT_DEBUG("E2E av1-hls emit %dp url=%s\n", *av1H,
                 s.url.toUtf8().constData());
        emit streamReady(s);
        return true;
    };

    const auto finishHls = [this, guard, guardFail, innTube, videoId, maxHeight,
                            gen, edgeUrl, edgeAudioUrl, edgeH, emitAv1](
                               const QString &hlsUrl,
                               const QVector<int> &heights) {
        // AV1 over HLS first: YouTube's master does not carry AV1 (only
        // VP9/h264), so if there is synthetic AV1 it is emitted right away and
        // the fetchMaster round-trip is avoided.
        if (emitAv1()) {
            guard->deleteLater();
            return;
        }
        // Primary HLS: the edge is only emitted as fallback if the master
        // is not filterable (in masterReady) or if innertube fails.
        if (heights.isEmpty()) {
            // No height table: deliver the master unfiltered
            // (previous behavior).
            guard->deleteLater();
            m_winningClient[videoId] = innTube->lastWinClient();
            StreamInfo s;
            s.url = hlsUrl;
            s.label = qualityName(maxHeight) + QLatin1Char('p');
            s.height = maxHeight;
            s.multipleUrls = false;
            s.isLive = innTube->lastIsLive();
            emit streamReady(s);
            return;
        }
        const int wanted = closestHeight(maxHeight, heights);
        // From here on the failure is handled by filterGuard; the
        // initial guard is released to avoid a double fallback.
        disconnect(guardFail);
        guard->deleteLater();
        // A second guard for the master's filtering phase.
        auto *filterGuard = new QObject(this);
        QMetaObject::Connection masterConn;
        masterConn = connect(
            innTube, &Innertube::masterReady, filterGuard,
            [this, filterGuard, innTube, videoId, wanted, gen,
             edgeUrl, edgeAudioUrl, edgeH](
                const QString &fid, const QByteArray &masterBody) {
                if (fid != videoId || gen != m_resolveGen)
                    return;
                const QString abs = buildFilteredMaster(
                    videoId, masterBody, wanted);
                if (abs.isEmpty()) {
                    // Master not filterable: if there is a stored edge,
                    // deliver it; if not, there is no stream.
                    filterGuard->deleteLater();
                    if (edgeUrl->isEmpty()) {
                        qWarning("yt: master sin variantes filtrables para %s",
                                 videoId.toUtf8().constData());
                        emit resolveError(QStringLiteral(
                            "No se pudo preparar el stream del vídeo."));
                        return;
                    }
                    StreamInfo se;
                    se.url = *edgeUrl;
                    se.audioUrl = *edgeAudioUrl;
                    se.label =
                        QString::number(*edgeH) + QLatin1Char('p');
                    se.height = *edgeH;
                    se.multipleUrls = false;
                    se.isLive = innTube->lastIsLive();
                    m_winningClient[videoId] =
                        innTube->lastWinClient();
                    NT_DEBUG("E2E edge respaldo %dp url=%s\n",
                             *edgeH,
                             edgeUrl->toUtf8().constData());
                    emit streamReady(se);
                    return;
                }
                const QString origin = m_hls.start();
                StreamInfo s;
                s.url = origin + QLatin1Char('/') + videoId
                        + QLatin1String(".m3u8");
                s.label = QString::number(wanted) + QLatin1Char('p');
                s.height = wanted;
                s.multipleUrls = false;
                s.isLive = innTube->lastIsLive();
                m_winningClient[videoId] = innTube->lastWinClient();
                NT_DEBUG("E2E hls filtrado a %dp url=%s\n", wanted,
                         s.url.toUtf8().constData());
                filterGuard->deleteLater();
                emit streamReady(s);
            });
        // Failure in the master phase: if there is a stored edge,
        // deliver it; if not, there is no stream.
        QMetaObject::Connection masterFail;
        masterFail = connect(
            innTube, &Innertube::failed, filterGuard,
            [this, filterGuard, masterConn, innTube, videoId, gen,
             edgeUrl, edgeAudioUrl, edgeH](
                const QString &fid, const QString &reason) {
                if (fid != videoId || gen != m_resolveGen)
                    return;
                disconnect(masterConn);
                filterGuard->deleteLater();
                if (!edgeUrl->isEmpty()) {
                    StreamInfo se;
                    se.url = *edgeUrl;
                    se.audioUrl = *edgeAudioUrl;
                    se.label =
                        QString::number(*edgeH) + QLatin1Char('p');
                    se.height = *edgeH;
                    se.multipleUrls = false;
                    se.isLive = innTube->lastIsLive();
                    m_winningClient[videoId] = innTube->lastWinClient();
                    NT_DEBUG("E2E edge respaldo %dp url=%s\n", *edgeH,
                             edgeUrl->toUtf8().constData());
                    emit streamReady(se);
                    return;
                }
                qWarning("yt: innertube falló al filtrar master (%s)",
                         reason.toUtf8().constData());
                emit resolveError(QStringLiteral(
                    "No se pudo preparar el stream del vídeo."));
            });
        Q_UNUSED(masterFail)
        innTube->fetchMaster(videoId, hlsUrl);
    };

    connect(innTube, &Innertube::formatsReady, guard,
            [this, guard, innTube, videoId, maxHeight, forceRefresh, gen,
             edgeUrl, edgeAudioUrl, edgeH, av1Hls, av1H, cachedFormats,
             av1SidxPending, sabrPending, hlsArrived, pendingHlsUrl,
             pendingHeights, finishHls](
                const QString &vid, const QJsonArray &formats, int dur) {
                if (vid != videoId || gen != m_resolveGen)
                    return;
                *cachedFormats = formats;
                QString audioUrl;
                const QString videoUrl =
                    buildEdgeMaster(videoId, formats, maxHeight, m_audioLang,
                                    dur, &audioUrl);
                if (!videoUrl.isEmpty()) {
                    *edgeUrl = videoUrl;
                    *edgeAudioUrl = audioUrl;
                    *edgeH = edgeHeight(formats, maxHeight);
                    NT_DEBUG("E2E edge respaldo %dp %s\n", *edgeH,
                             videoUrl.toUtf8().constData());
                }
                if (sabrEnabled() && !innTube->lastIsLive()
                    && !(forceRefresh && m_sabrBlockedIds.contains(videoId))) {
                    sabr::SabrConfig sabrCfg;
                    if (buildSabrConfig(videoId, formats, maxHeight, &sabrCfg)) {
                        *sabrPending = true;
                        const QString sid =
                            QStringLiteral("%1_%2").arg(videoId).arg(gen);
                        auto *sess = new sabr::SabrSession(sabrCfg, this);
                        connect(sess, &sabr::SabrSession::ready, guard,
                                [this, guard, innTube, videoId, gen, sid, sess,
                                 sabrCfg, sabrPending, hlsArrived,
                                 pendingHlsUrl, pendingHeights, finishHls]() {
                                    if (gen != m_resolveGen) {
                                        sess->stop();
                                        sess->deleteLater();
                                        return;
                                    }
                                    *sabrPending = false;
                                    const QString origin = m_hls.start();
                                    if (origin.isEmpty()) {
                                        sess->stop();
                                        sess->deleteLater();
                                        if (*hlsArrived)
                                            finishHls(*pendingHlsUrl,
                                                      *pendingHeights);
                                        return;
                                    }
                                    disconnect(sess, nullptr, guard, nullptr);
                                    trackSabrSession(sid, sess);
                                    StreamInfo s;
                                    s.url = origin + QStringLiteral("/sabr/")
                                        + sid + QStringLiteral("/master.m3u8");
                                    const int nomH = nominalVideoHeight(
                                        sabrCfg.videoWidth,
                                        sabrCfg.videoHeight);
                                    s.label =
                                        QString::number(nomH)
                                        + QLatin1Char('p');
                                    s.height = nomH;
                                    s.multipleUrls = false;
                                    s.canBeLive = false;
                                    s.isLive = false;
                                    m_winningClient[videoId] =
                                        innTube->lastWinClient();
                                    NT_DEBUG("E2E sabr emit %dp url=%s\n",
                                             nomH,
                                             s.url.toUtf8().constData());
                                    guard->deleteLater();
                                    emit streamReady(s);
                                });
                        connect(sess, &sabr::SabrSession::failed, guard,
                                [this, videoId, gen, sid, sess, sabrPending,
                                 hlsArrived, pendingHlsUrl, pendingHeights,
                                 finishHls](const QString &reason) {
                                    m_hls.unregisterSabrSession(sid);
                                    sess->deleteLater();
                                    if (m_sabrBlockedIds.size() > 64)
                                        m_sabrBlockedIds.clear();
                                    m_sabrBlockedIds.insert(videoId);
                                    if (gen != m_resolveGen)
                                        return;
                                    *sabrPending = false;
                                    NT_DEBUG("E2E sabr fallback -> hls (%s)\n",
                                             reason.toUtf8().constData());
                                    if (*hlsArrived)
                                        finishHls(*pendingHlsUrl,
                                                  *pendingHeights);
                                });
                        sess->start();
                        return;
                    }
                }
                if (m_codecProfile == CodecProfile::Modern && !audioUrl.isEmpty()) {
                    QJsonObject bestAv1;
                    int bestH = 0;
                    for (const QJsonValue &val : formats) {
                        const QJsonObject f = val.toObject();
                        const QString mime =
                            f.value(QStringLiteral("mimeType")).toString();
                        if (!mime.contains(QLatin1String("av01")))
                            continue;
                        if (f.value(QStringLiteral("url")).toString().isEmpty())
                            continue;
                        const int w = f.value(QStringLiteral("width")).toInt();
                        const int h = nominalVideoHeight(
                            w, f.value(QStringLiteral("height")).toInt());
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
                        const int itag =
                            bestAv1.value(QStringLiteral("itag")).toInt();
                        QVector<Av1Fragment> frags;
                        qint64 fragsStart = -1;
                        if (innTube->cachedAv1Sidx(videoId, itag, &frags,
                                                   &fragsStart)) {
                            int ah = 0;
                            const QString p = buildAv1Hls(
                                videoId, formats, maxHeight, &ah, frags,
                                fragsStart);
                            if (!p.isEmpty()) {
                                *av1Hls = p;
                                *av1H = ah;
                            }
                            return;
                        }
                        const QJsonObject idx =
                            bestAv1.value(QStringLiteral("indexRange")).toObject();
                        const qint64 is =
                            idx.value(QStringLiteral("start")).toString().toLongLong();
                        const qint64 ie =
                            idx.value(QStringLiteral("end")).toString().toLongLong();
                        const QString av1Url =
                            bestAv1.value(QStringLiteral("url")).toString();
                        if (ie > is && ie - is < 1024 * 1024) {
                            *av1SidxPending = true;
                            connect(innTube, &Innertube::av1SidxReady, guard,
                                    [this, videoId, maxHeight, gen, itag,
                                     av1Hls, av1H, cachedFormats,
                                     av1SidxPending, hlsArrived, pendingHlsUrl,
                                     pendingHeights, finishHls](
                                        const QString &sid, int gotItag,
                                        const QVector<Av1Fragment> &gotFrags,
                                        qint64 gotStart) {
                                        if (sid != videoId || gotItag != itag
                                            || gen != m_resolveGen)
                                            return;
                                        *av1SidxPending = false;
                                        int ah = 0;
                                        const QString p = buildAv1Hls(
                                            videoId, *cachedFormats, maxHeight,
                                            &ah, gotFrags, gotStart);
                                        if (!p.isEmpty()) {
                                            *av1Hls = p;
                                            *av1H = ah;
                                        }
                                        if (*hlsArrived)
                                            finishHls(*pendingHlsUrl,
                                                      *pendingHeights);
                                    });
                            innTube->fetchAv1Sidx(videoId, itag, av1Url, is, ie);
                            return;
                        }
                        int ah = 0;
                        const QString p =
                            buildAv1Hls(videoId, formats, maxHeight, &ah);
                        if (!p.isEmpty()) {
                            *av1Hls = p;
                            *av1H = ah;
                        }
                    }
                }
            });

    connect(innTube, &Innertube::hlsReady, guard,
            [this, videoId, gen, av1SidxPending, sabrPending, hlsArrived,
             pendingHlsUrl, pendingHeights, finishHls](
                const QString &vid, const QString &hlsUrl,
                const QVector<int> &heights) {
                if (vid != videoId || gen != m_resolveGen)
                    return;
                if (*av1SidxPending || *sabrPending) {
                    *hlsArrived = true;
                    *pendingHlsUrl = hlsUrl;
                    *pendingHeights = heights;
                    return;
                }
                finishHls(hlsUrl, heights);
            });

    m_innertube.fetchHls(videoId, preferredClient, forceRefresh, allowConsumed,
                         playerParams, reelWatchParams);
}

void Yt::trackSabrSession(const QString &sessionId, sabr::SabrSession *session)
{
    m_hls.registerSabrSession(sessionId, session);
    m_sabrSessions.append(qMakePair(sessionId, session));
    connect(session, &sabr::SabrSession::failed, this,
            [this, sessionId, session](const QString &reason) {
                const QString vid = session->videoId();
                m_hls.unregisterSabrSession(sessionId);
                for (int i = 0; i < m_sabrSessions.size(); ++i) {
                    if (m_sabrSessions[i].second == session) {
                        m_sabrSessions.removeAt(i);
                        break;
                    }
                }
                session->deleteLater();
                if (m_sabrBlockedIds.size() > 64)
                    m_sabrBlockedIds.clear();
                m_sabrBlockedIds.insert(vid);
                NT_DEBUG("E2E sabr mid-stream failed id=%s (%s)\n",
                         vid.toUtf8().constData(), reason.toUtf8().constData());
                emit streamInterrupted(vid);
            });
    while (m_sabrSessions.size() > 2) {
        const auto old = m_sabrSessions.takeFirst();
        m_hls.unregisterSabrSession(old.first);
        if (old.second) {
            disconnect(old.second, nullptr, this, nullptr);
            old.second->stop();
            old.second->deleteLater();
        }
    }
}

bool Yt::buildSabrConfig(const QString &videoId, const QJsonArray &formats,
                         int maxHeight, sabr::SabrConfig *out) const
{
    if (!out || !m_innertube.fillSabrClientConfig(videoId, out))
        return false;

    QJsonObject bestVideo;
    int bestVScore = std::numeric_limits<int>::min();
    bool hasMp4Vp9 = false;
    for (const QJsonValue &val : formats) {
        const QJsonObject f = val.toObject();
        const QString mime = f.value(QStringLiteral("mimeType")).toString();
        if (!mime.startsWith(QLatin1String("video/mp4")))
            continue;
        if (mime.contains(QLatin1String("vp09")))
            hasMp4Vp9 = true;
        if (m_noAv1 && mime.contains(QLatin1String("av01")))
            continue;
        const int w = f.value(QStringLiteral("width")).toInt();
        const int h = nominalVideoHeight(
            w, f.value(QStringLiteral("height")).toInt());
        if (h <= 0 || h > maxHeight)
            continue;
        const int score = codecRankedScore(h, mime);
        if (score > bestVScore) {
            bestVScore = score;
            bestVideo = f;
        }
    }
    if (m_codecProfile == CodecProfile::Vp9 && !hasMp4Vp9)
        return false;

    QJsonObject bestAudio;
    int bestAScore = -1;
    const bool wantOriginal = m_audioLang.isEmpty()
        || m_audioLang == QLatin1String("original");
    for (const QJsonValue &val : formats) {
        const QJsonObject f = val.toObject();
        const QString mime = f.value(QStringLiteral("mimeType")).toString();
        if (!mime.startsWith(QLatin1String("audio/mp4")))
            continue;
        const QJsonObject track =
            f.value(QStringLiteral("audioTrack")).toObject();
        const QString lang =
            track.value(QStringLiteral("languageCode")).toString();
        const QString trackId = track.value(QStringLiteral("id")).toString();
        const QString displayName =
            track.value(QStringLiteral("displayName")).toString();
        const bool isDefault =
            track.value(QStringLiteral("audioIsDefault")).toBool();
        QString idLang = trackId;
        const int dot = idLang.indexOf(QLatin1Char('.'));
        if (dot > 0)
            idLang.truncate(dot);
        bool match = false;
        if (wantOriginal) {
            if (displayName.contains(QLatin1String("original"),
                                     Qt::CaseInsensitive))
                match = true;
            else if (isDefault && lang.isEmpty() && !displayName.isEmpty())
                match = true;
            else if (lang.isEmpty() && trackId.isEmpty()
                     && displayName.isEmpty())
                match = true;
        } else {
            const QString pref = m_audioLang.trimmed().toLower();
            match = (!lang.isEmpty()
                     && lang.startsWith(pref, Qt::CaseInsensitive))
                || (!idLang.isEmpty()
                    && idLang.startsWith(pref, Qt::CaseInsensitive));
        }
        if (!match)
            continue;
        int score = 100;
        if (wantOriginal
            && displayName.contains(QLatin1String("original"),
                                    Qt::CaseInsensitive))
            score += 10;
        const int abr = f.value(QStringLiteral("bitrate")).toInt();
        if (abr > 0)
            score += qMin(abr / 1000, 200);
        if (score > bestAScore) {
            bestAScore = score;
            bestAudio = f;
        }
    }
    if (bestAudio.isEmpty()) {
        for (int pass = 0; pass < 4 && bestAudio.isEmpty(); ++pass) {
            for (const QJsonValue &val : formats) {
                const QJsonObject f = val.toObject();
                if (!f.value(QStringLiteral("mimeType"))
                         .toString()
                         .startsWith(QLatin1String("audio/mp4")))
                    continue;
                const QJsonObject track =
                    f.value(QStringLiteral("audioTrack")).toObject();
                const QString displayName =
                    track.value(QStringLiteral("displayName")).toString();
                const bool isDefault =
                    track.value(QStringLiteral("audioIsDefault")).toBool();
                const bool noTrack = displayName.isEmpty()
                    && track.value(QStringLiteral("languageCode"))
                           .toString()
                           .isEmpty()
                    && track.value(QStringLiteral("id")).toString().isEmpty();
                const bool take = pass == 0
                    ? displayName.contains(QLatin1String("original"),
                                           Qt::CaseInsensitive)
                    : pass == 1 ? isDefault : pass == 2 ? noTrack : true;
                if (take) {
                    bestAudio = f;
                    break;
                }
            }
        }
    }

    if (bestVideo.isEmpty() || bestAudio.isEmpty())
        return false;

    out->videoItag = bestVideo.value(QStringLiteral("itag")).toInt();
    out->videoLmt =
        bestVideo.value(QStringLiteral("lastModified")).toString().toULongLong();
    out->videoXtags = bestVideo.value(QStringLiteral("xtags")).toString();
    out->videoWidth = bestVideo.value(QStringLiteral("width")).toInt();
    out->videoHeight = bestVideo.value(QStringLiteral("height")).toInt();
    out->videoBitrate = bestVideo.value(QStringLiteral("bitrate")).toInt();
    out->videoCodecs = bestVideo.value(QStringLiteral("mimeType")).toString();

    out->audioItag = bestAudio.value(QStringLiteral("itag")).toInt();
    out->audioLmt =
        bestAudio.value(QStringLiteral("lastModified")).toString().toULongLong();
    out->audioXtags = bestAudio.value(QStringLiteral("xtags")).toString();
    out->audioBitrate = bestAudio.value(QStringLiteral("bitrate")).toInt();
    out->audioCodecs = bestAudio.value(QStringLiteral("mimeType")).toString();

    return out->videoItag > 0 && out->audioItag > 0;
}

QString Yt::qualityName(int height)
{
    if (height <= 144)
        return QStringLiteral("144");
    if (height <= 240)
        return QStringLiteral("240");
    if (height <= 360)
        return QStringLiteral("360");
    if (height <= 480)
        return QStringLiteral("480");
    if (height <= 720)
        return QStringLiteral("720");
    return QStringLiteral("1080");
}

// Picks the height to request: exactly the requested one if it exists; if not,
// the immediately lower available one; it never goes up automatically unless
// no lower one exists (last resort).
int Yt::closestHeight(int requested, const QVector<int> &heights)
{
    if (heights.isEmpty())
        return requested;
    if (std::binary_search(heights.begin(), heights.end(), requested))
        return requested;
    int lower = -1;
    for (int h : heights) {
        if (h < requested && h > lower)
            lower = h;
    }
    if (lower > 0)
        return lower;
    int upper = std::numeric_limits<int>::max();
    for (int h : heights) {
        if (h > requested && h < upper)
            upper = h;
    }
    return upper == std::numeric_limits<int>::max() ? requested : upper;
}

// Score of a video format: codec preference (×100000) + height.
// Reno: AV1 > VP9 > h264. The preference weighs more than the height, so the
// codec the GPU decodes in hardware wins even if its variant is lower
// (e.g. Legacy picks h264 1080 before VP9 2160, which would go to software).
int Yt::codecRankedScore(int height, const QString &mimeOrCodecs) const
{
    const bool isH264 = mimeOrCodecs.contains(QLatin1String("avc1"))
                        || mimeOrCodecs.contains(QLatin1String("avc3"));
    const bool isAV1 = mimeOrCodecs.contains(QLatin1String("av01"));
    // webm VP9 may come as codecs="vp9" or codecs="vp09.00.10.08".
    const bool isVP9 = mimeOrCodecs.contains(QLatin1String("vp09"))
                       || mimeOrCodecs.contains(QLatin1String("\"vp9\""));
    int rank = 0;
    switch (m_codecProfile) {
    case CodecProfile::Modern:
        if (isAV1) rank = 2;
        else if (isVP9) rank = 1;
        break;
    case CodecProfile::Vp9:
        if (isVP9) rank = 2;
        else if (isAV1) rank = -1; // AV1 without hwdec = expensive software, avoid it
        break;
    case CodecProfile::Legacy:
    default:
        rank = isH264 ? 2 : 0;
        break;
    }
    // x86 build without mpv (NEVERTUBE_NO_MPV): AV1 decodes neither by HW nor by
    // SW in the i686 package — FFmpeg 9's native decoder does not support native
    // decode ('the av1 decoder doesn't support native decode'; the package does
    // not ship libdav1d/libaom). Never pick it even if it is the highest height:
    // VP9 (software) and h264 are always better than a format that always fails.
    // The flag is set by MainWindow only in that build (Linux without mpv; VAAPI can
    // give AV1 HW there, so it is not enabled there).
    if (m_noAv1 && isAV1)
        rank = -1;
    return rank * 100000 + height;
}

// The highest height <= maxHeight among the adaptiveFormats with a direct URL,
// according to the preferred codec profile (same rule as buildEdgeMaster).
// -1 if there is no video.
int Yt::edgeHeight(const QJsonArray &formats, int maxHeight)
{
    int best = -1;
    int bestScore = std::numeric_limits<int>::min();
    for (const QJsonValue &val : formats) {
        const QJsonObject f = val.toObject();
        if (f.value(QStringLiteral("url")).toString().isEmpty())
            continue;
        const QString mime = f.value(QStringLiteral("mimeType")).toString();
        const int w = f.value(QStringLiteral("width")).toInt();
        const int h = nominalVideoHeight(
            w, f.value(QStringLiteral("height")).toInt());
        if (!mime.startsWith(QLatin1String("video/")) || h <= 0)
            continue;
        if (h > maxHeight)
            continue;
        const int score = codecRankedScore(h, mime);
        if (score > bestScore) {
            bestScore = score;
            best = h;
        }
    }
    return best;
}
// Picks a single video (the highest height <= maxHeight, preferring h264 for
// light decoding on modest machines) and a single audio (the one that best
// matches audioLang; empty audioLang == original). Returns the direct video
// URL and writes the audio one to audioUrlOut (mpv merges them
// via --audio-file). mp4/fMP4 and webm/VP9 work by direct URL (webm does not
// support single-segment HLS). Playing by direct URL gives mpv
// exact duration and reliable seek: single-segment HLS lost both and
// made the progress bar jump. Returns empty if there is no usable
// combination (no URL in the formats, or no audio/video).
QString Yt::buildEdgeMaster(const QString &videoId,
                            const QJsonArray &adaptiveFormats, int maxHeight,
                            const QString &audioLang, int durationSeconds,
                            QString *audioUrlOut)
{
    Q_UNUSED(videoId);
    Q_UNUSED(durationSeconds);
    if (audioUrlOut)
        audioUrlOut->clear();
    if (adaptiveFormats.isEmpty())
        return QString();

    QJsonObject bestVideo, bestAudio;
    int bestScore = std::numeric_limits<int>::min();
    int bestAudioScore = -1;
    const bool wantOriginal = audioLang.isEmpty()
                              || audioLang == QLatin1String("original");

    for (const QJsonValue &val : adaptiveFormats) {
        const QJsonObject f = val.toObject();
        if (f.value(QStringLiteral("url")).toString().isEmpty())
            continue; // signed entries (signatureCipher) without decrypting
        const QString mime = f.value(QStringLiteral("mimeType")).toString();
        const int w = f.value(QStringLiteral("width")).toInt();
        const int h = nominalVideoHeight(
            w, f.value(QStringLiteral("height")).toInt());
        if (mime.startsWith(QLatin1String("video/")) && h > 0) {
            if (h > maxHeight)
                continue;
            const int score = codecRankedScore(h, mime);
            if (score > bestScore) {
                bestScore = score;
                bestVideo = f;
            }
        } else if (mime.startsWith(QLatin1String("audio/"))) {
            const QJsonObject track =
                f.value(QStringLiteral("audioTrack")).toObject();
            const QString lang =
                track.value(QStringLiteral("languageCode")).toString();
            const QString trackId =
                track.value(QStringLiteral("id")).toString();
            const QString displayName =
                track.value(QStringLiteral("displayName")).toString();
            const bool isDefault =
                track.value(QStringLiteral("audioIsDefault")).toBool();
            // The id prefix is the language ("en.4" → "en", "zh-Hant.3").
            QString idLang = trackId;
            const int dot = idLang.indexOf(QLatin1Char('.'));
            if (dot > 0)
                idLang.truncate(dot);
            bool match = false;
            if (wantOriginal) {
                // "original": the displayName marks it ("Inglés original"),
                // and acont=original distinguishes the base track from the dub.
                if (displayName.contains(QLatin1String("original"),
                                         Qt::CaseInsensitive))
                    match = true;
                else if (isDefault && lang.isEmpty()
                         && !displayName.isEmpty())
                    match = true; // single real audio track of the video
                else if (lang.isEmpty() && trackId.isEmpty()
                         && displayName.isEmpty()) {
                    // Without audioTrack (player without multiaudio): assume original
                    // only if it is the only audio track in the group.
                    match = true;
                }
            } else {
                const QString pref = audioLang.trimmed().toLower();
                match = (!lang.isEmpty()
                         && lang.startsWith(pref, Qt::CaseInsensitive))
                        || (!idLang.isEmpty()
                            && idLang.startsWith(pref, Qt::CaseInsensitive));
            }
            if (!match)
                continue;
            int score = 100;
            if (wantOriginal && displayName.contains(
                                    QLatin1String("original"),
                                    Qt::CaseInsensitive))
                score += 10; // the explicit original takes precedence over the default
            const int abr = f.value(QStringLiteral("bitrate")).toInt();
            if (abr > 0)
                score += qMin(abr / 1000, 200);
            if (score > bestAudioScore) {
                bestAudioScore = score;
                bestAudio = f;
            }
        }
    }

    // Fallback in case the main combo gave no audio: the requested language does not
    // exist in this video (audioLang with a different audioTrack) or the original
    // is not marked. Contract of the settings: "if the language does not exist, the
    // original audio is used" — NEVER any dub. Order: track marked
    // "original" > track isDefault > track without audioTrack (single-track video)
    // > first audio track (last resort, e.g. a regional dub without a
    // marker). Without this step the video would be muted.
    if (bestAudio.isEmpty()) {
        for (int pass = 0; pass < 4 && bestAudio.isEmpty(); ++pass) {
            for (const QJsonValue &val : adaptiveFormats) {
                const QJsonObject f = val.toObject();
                if (f.value(QStringLiteral("url")).toString().isEmpty())
                    continue;
                if (!f.value(QStringLiteral("mimeType"))
                          .toString()
                          .startsWith(QLatin1String("audio/")))
                    continue;
                const QJsonObject track =
                    f.value(QStringLiteral("audioTrack")).toObject();
                const QString displayName =
                    track.value(QStringLiteral("displayName")).toString();
                const bool isDefault =
                    track.value(QStringLiteral("audioIsDefault")).toBool();
                const bool noTrack = displayName.isEmpty()
                                     && track.value(QStringLiteral("languageCode"))
                                                  .toString()
                                                  .isEmpty()
                                     && track.value(QStringLiteral("id"))
                                                  .toString()
                                                  .isEmpty();
                const bool take = pass == 0
                        ? displayName.contains(QLatin1String("original"),
                                               Qt::CaseInsensitive)
                        : pass == 1 ? isDefault : pass == 2 ? noTrack : true;
                if (take) {
                    bestAudio = f;
                    break;
                }
            }
        }
    }

    if (bestVideo.isEmpty() || bestAudio.isEmpty())
        return QString();

    const QString videoUrl = bestVideo.value(QStringLiteral("url")).toString();
    QString audioUrl = bestAudio.value(QStringLiteral("url")).toString();
    if (videoUrl.isEmpty() || audioUrl.isEmpty())
        return QString();

    if (audioUrlOut)
        *audioUrlOut = audioUrl;
    return videoUrl;
}

// Filters YouTube's HLS master leaving only the variants with
// RESOLUTION= height <= maxHeight. The abbreviated one is served from the local
// HlsServer so the player only sees the allowed qualities.
// The audio tracks are chosen with selectAudioTracks: with empty m_audioLang
// (by default) only the original; the publishing order defines which one mpv
// picks (it picks the first of each group).
QString Yt::buildFilteredMaster(const QString &videoId,
                                const QByteArray &masterBody, int maxHeight)
{
    if (masterBody.isEmpty())
        return QString();

    QStringList audioLines;
    QStringList bestInf, bestUrl;
    int bestHeight = 0;
    int bestScore = std::numeric_limits<int>::min();
    const QStringList lines = QString::fromUtf8(masterBody).split(QLatin1Char('\n'));
    bool sawHeader = false;
    bool nextIsUrl = false;
    for (const QString &line : lines) {
        if (line.startsWith(QLatin1String("#EXTM3U"))) {
            sawHeader = true;
            nextIsUrl = false;
        } else if (line.startsWith(QLatin1String("#EXT-X-MEDIA:"))) {
            if (line.contains(QLatin1String("TYPE=AUDIO")))
                audioLines.append(line);
            nextIsUrl = false;
        } else if (line.startsWith(QLatin1String("#EXT-X-STREAM-INF:"))) {
            int height = 0;
            const int resPos = line.indexOf(QLatin1String("RESOLUTION="));
            if (resPos >= 0) {
                const QString rest =
                    line.mid(resPos + int(QLatin1String("RESOLUTION=").size()));
                const int comma = rest.indexOf(QLatin1Char(','));
                const QString dim = comma >= 0 ? rest.left(comma) : rest;
                const int x = dim.indexOf(QLatin1Char('x'));
                if (x >= 0) {
                    const int w = dim.left(x).toInt();
                    const int rawH = dim.mid(x + 1).toInt();
                    height = nominalVideoHeight(w, rawH);
                }
            }
            // Keep only ONE variant: the best by preferred codec and
            // height (<= maxHeight). Reduces mpv from 22 sub-playlists (~20s) to 1
            // (~2-4s) and respects the codec the GPU decodes in hardware.
            const int score = codecRankedScore(height, line);
            if (height > 0 && height <= maxHeight && score > bestScore) {
                bestInf.clear();
                bestUrl.clear();
                bestInf.append(line);
                bestScore = score;
                bestHeight = height;
                nextIsUrl = true;
            } else {
                nextIsUrl = false;
            }
        } else if (!line.isEmpty() && !line.startsWith(QLatin1Char('#'))) {
            if (nextIsUrl) {
                bestUrl.append(line);
                nextIsUrl = false;
            }
        } else {
            nextIsUrl = false;
        }
    }

    if (!sawHeader || bestInf.isEmpty() || bestUrl.isEmpty())
        return QString();

    // Rebuild the output: header + audio + the chosen variant.
    QStringList out;
    out.append(QStringLiteral("#EXTM3U"));
    const QStringList selected = selectAudioTracks(audioLines, m_audioLang);
    for (const QString &line : selected)
        out.append(line);
    for (const QString &line : bestInf)
        out.append(line);
    for (const QString &line : bestUrl)
        out.append(line);

    const QString dir = HlsServer::masterDirPath();
    const QString filePath = dir + QLatin1Char('/') + videoId + QLatin1String(".m3u8");
    QFile file(filePath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return QString();
    QTextStream ts(&file);
    for (const QString &line : out)
        ts << line << QLatin1Char('\n');
    file.close();
    NT_DEBUG("E2E filtered master 1 variante %dp (de %dp) para %s\n",
             bestHeight, maxHeight, videoId.toUtf8().constData());
    return filePath;
}

// sidx box (ISO/IEC 14496-12) of the indexRange: list of subsegments with their
// exact size and duration. Needed so #EXT-X-BYTERANGE falls on the real
// fMP4 boundaries and seek works.
QVector<Yt::Av1Fragment> Yt::av1ParseSidx(const QByteArray &indexBox,
                                          qint64 *firstOffsetOut)
{
    return Innertube::parseAv1Sidx(indexBox, firstOffsetOut);
}

QString Yt::av1HlsPlaylist(const QJsonArray &adaptiveFormats, int maxHeight,
                           int *heightOut, const QVector<Av1Fragment> &fragments,
                           qint64 fragmentsStart)
{
    if (heightOut)
        *heightOut = 0;
    QJsonObject best;
    int bestH = 0;
    for (const QJsonValue &val : adaptiveFormats) {
        const QJsonObject f = val.toObject();
        const QString mime = f.value(QStringLiteral("mimeType")).toString();
        if (!mime.contains(QLatin1String("av01")))
            continue;
        if (f.value(QStringLiteral("url")).toString().isEmpty())
            continue;
        const int w = f.value(QStringLiteral("width")).toInt();
        const int h = nominalVideoHeight(
            w, f.value(QStringLiteral("height")).toInt());
        if (h <= 0 || h > maxHeight)
            continue;
        if (f.value(QStringLiteral("initRange")).toObject().isEmpty())
            continue;
        if (h > bestH) {
            bestH = h;
            best = f;
        }
    }
    if (best.isEmpty())
        return QString();

    const QString url = best.value(QStringLiteral("url")).toString();
    const QJsonObject init = best.value(QStringLiteral("initRange")).toObject();
    const int initStart = init.value(QStringLiteral("start")).toString().toInt();
    const int initEnd = init.value(QStringLiteral("end")).toString().toInt();
    if (initEnd <= initStart)
        return QString();

    // Size and duration of the resource: the signed URL itself carries them (clen/dur).
    qint64 contentLength = 0;
    double durationSec = 0.0;
    const QStringList params =
        url.section(QLatin1Char('?'), 1).split(QLatin1Char('&'));
    for (const QString &kv : params) {
        if (kv.startsWith(QLatin1String("clen=")))
            contentLength = kv.mid(5).toLongLong();
        else if (kv.startsWith(QLatin1String("dur=")))
            durationSec = kv.mid(4).toDouble();
    }
    if (contentLength <= initEnd + 1)
        return QString();

    // Path suffix ignored by YouTube but with an extension the HLS demuxer
    // accepts (avoids requiring protocol_whitelist/extension_picky).
    QString segUrl = url;
    const int vp = segUrl.indexOf(QLatin1String("/videoplayback"));
    if (vp >= 0) {
        const int insertAt = vp + int(QLatin1String("/videoplayback").size());
        segUrl.insert(insertAt, QLatin1String("/seg.mp4"));
    }

    constexpr qint64 kChunk = 2 * 1024 * 1024;
    QStringList out;
    out.append(QStringLiteral("#EXTM3U"));
    out.append(QStringLiteral("#EXT-X-VERSION:7"));
    out.append(QStringLiteral("#EXT-X-PLAYLIST-TYPE:VOD"));
    out.append(QStringLiteral("#EXT-X-TARGETDURATION:120"));
    out.append(QStringLiteral("#EXT-X-MAP:URI=\"") + segUrl
               + QStringLiteral("&nt=map\",BYTERANGE=\"")
               + QString::number(initEnd - initStart + 1) + QLatin1Char('@')
               + QString::number(initStart) + QLatin1Char('"'));
    int index = 0;
    if (!fragments.isEmpty()) {
        // One HLS segment = one real fMP4 fragment: the demuxer can
        // land on any boundary (reliable seek).
        qint64 pos = fragmentsStart > 0 ? fragmentsStart : (initEnd + 1);
        for (const Av1Fragment &f : fragments) {
            if (pos >= contentLength)
                break;
            const qint64 len = qMin(f.size, contentLength - pos);
            out.append(QStringLiteral("#EXTINF:")
                       + QString::number(f.duration, 'f', 3) + QLatin1Char(','));
            out.append(QStringLiteral("#EXT-X-BYTERANGE:")
                       + QString::number(len) + QLatin1Char('@')
                       + QString::number(pos));
            out.append(segUrl + QStringLiteral("&nt=") + QString::number(index));
            pos += len;
            ++index;
        }
    } else {
        // Fallback (without sidx): fixed chunks of ~2 MB. It works for sequential
        // playback, but seek may land in the middle of a fragment and fail.
        qint64 pos = initEnd + 1;
        while (pos < contentLength) {
            const qint64 len = qMin(kChunk, contentLength - pos);
            const double segDur =
                durationSec > 0.0
                    ? durationSec * double(len) / double(contentLength)
                    : 0.0;
            out.append(QStringLiteral("#EXTINF:")
                       + QString::number(segDur, 'f', 3) + QLatin1Char(','));
            out.append(QStringLiteral("#EXT-X-BYTERANGE:")
                       + QString::number(len) + QLatin1Char('@')
                       + QString::number(pos));
            out.append(segUrl + QStringLiteral("&nt=") + QString::number(index));
            pos += len;
            ++index;
        }
    }
    out.append(QStringLiteral("#EXT-X-ENDLIST"));
    if (heightOut)
        *heightOut = bestH;
    NT_DEBUG("E2E av1-hls media %dp clen=%lld segs=%d\n", bestH,
             static_cast<long long>(contentLength), index);
    return out.join(QLatin1Char('\n')) + QLatin1Char('\n');
}

// Writes av1HlsPlaylist() to disk to be served by HlsServer.
QString Yt::buildAv1Hls(const QString &videoId,
                        const QJsonArray &adaptiveFormats, int maxHeight,
                        int *heightOut, const QVector<Av1Fragment> &fragments,
                        qint64 fragmentsStart)
{
    NT_DEBUG("E2E av1-hls sidx frags=%d start=%lld\n", fragments.size(),
             static_cast<long long>(fragmentsStart));

    const QString playlist = av1HlsPlaylist(adaptiveFormats, maxHeight,
                                            heightOut, fragments,
                                            fragmentsStart);
    if (playlist.isEmpty())
        return QString();

    const QString dir = HlsServer::masterDirPath();
    const QString filePath =
        dir + QLatin1Char('/') + videoId + QLatin1String(".m3u8");
    // Atomic write (tmp + rename): recovery rewrites the same
    // path while mpv may be reading it; without this it would read a truncated
    // playlist.
    const QString tmpPath = filePath + QLatin1String(".tmp");
    {
        QFile file(tmpPath);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return QString();
        if (file.write(playlist.toUtf8()) < 0) {
            file.close();
            QFile::remove(tmpPath);
            return QString();
        }
        file.close();
    }
    QFile::remove(filePath);
    if (!QFile::rename(tmpPath, filePath)) {
        QFile::remove(tmpPath);
        return QString();
    }
    NT_DEBUG("E2E av1-hls built %dp %s\n", heightOut ? *heightOut : 0,
             filePath.toUtf8().constData());
    return filePath;
}

bool feedsChainSelfTest()
{
    std::fprintf(stderr, "FEEDS-CHAIN SELFTEST start\n");
    Yt yt;
    const QByteArray envChannel = qgetenv("NEVERTUBE_TEST_CHANNEL").trimmed();
    const QString channel = envChannel.isEmpty()
        ? QStringLiteral("UC36xmz34q02JYaZYKrMwXng")
        : QString::fromUtf8(envChannel);
    std::fprintf(stderr, "FEEDS-CHAIN canal=%s\n", channel.toUtf8().constData());

    bool channelDone = false;
    bool channelOk = false;
    int channelVideos = 0;

    // Global watchdog: network requests can be slow; do not hang the selftest.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, []() {
        std::fprintf(stderr, "SELFTEST FAIL: feeds cadena (timeout global)\n");
        QCoreApplication::exit(1);
    });
    watchdog.start(90000);

    const auto maybeExit = [&]() {
        if (channelDone)
            QCoreApplication::exit(0);
    };
    QObject::connect(&yt, &Yt::channelVideosFinished,
                     [&](const QVector<VideoInfo> &videos) {
                         if (channelDone)
                             return;
                         channelDone = true;
                         channelVideos = videos.size();
                         channelOk = !videos.isEmpty();
                         std::fprintf(stderr,
                                      "FEEDS-CHAIN channelVideos videos=%d "
                                      "(fuente=%s)\n",
                                      videos.size(),
                                      videos.isEmpty()
                                          ? "vacío"
                                          : "innertube");
                         maybeExit();
                     });

    yt.channelVideos(channel, 10);

    QCoreApplication::exec();
    std::fprintf(stderr, "FEEDS-CHAIN RESULT canal=%s videos=%d\n",
                 channelOk ? "OK" : "vacío", channelVideos);
    return channelDone;
}

// Selftest of the SEARCH via Innertube (used by search): it launches Yt::search
// with 3 results and requires videos with a real id and no duplicates. It fails if the
// /search endpoint does not respond or returns renderers without an id.
bool searchSelfTest()
{
    std::fprintf(stderr, "SEARCH SELFTEST start\n");
    Yt yt;
    bool done = false;
    // Global watchdog: the search does real network; do not hang the selftest.
    QTimer watchdog;
    watchdog.setSingleShot(true);
    QObject::connect(&watchdog, &QTimer::timeout, []() {
        std::fprintf(stderr, "SELFTEST FAIL: search (timeout global)\n");
        QCoreApplication::exit(1);
    });
    watchdog.start(90000);
    QObject::connect(&yt, &Yt::searchFinished,
                     [&](const QString &, const QVector<VideoInfo> &videos) {
                         if (done)
                             return;
                         done = true;
                         int emptyIds = 0;
                         int emptyChannels = 0;
                         for (const VideoInfo &v : videos) {
                             if (v.id.isEmpty())
                                 ++emptyIds;
                             if (v.channelId.isEmpty())
                                 ++emptyChannels;
                         }
                         // non-empty channelId: the search page builds
                         // the "Canales" section from it.
                         const bool ok = !videos.isEmpty() && emptyIds == 0
                                         && emptyChannels == 0;
                         std::fprintf(stderr,
                                      "SEARCH videos=%d idVacios=%d "
                                      "canalVacio=%d -> %s\n",
                                      videos.size(), emptyIds, emptyChannels,
                                      ok ? "OK" : "FAIL");
                         QCoreApplication::exit(ok ? 0 : 2);
                     });
    QObject::connect(&yt, &Yt::error, [&](const QString &msg) {
        if (done)
            return;
        done = true;
        std::fprintf(stderr, "SEARCH error=%s\n", msg.toUtf8().constData());
        QCoreApplication::exit(3);
    });
    yt.search(QStringLiteral("musica"), 3, 0);
    return QCoreApplication::exec() == 0;
}

bool av1HlsSelfTest()
{
    std::fprintf(stderr, "AV1-HLS SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "AV1-HLS %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond)
            ok = false;
    };
    const auto fmt = [](const char *mime, int height, int initStart,
                        int initEnd) {
        QJsonObject o;
        o.insert(QStringLiteral("mimeType"), QString::fromLatin1(mime));
        o.insert(QStringLiteral("height"), height);
        o.insert(QStringLiteral("url"),
                 QStringLiteral("https://rr1---sn-test.googlevideo.com/"
                                "videoplayback?expire=1&itag=399&clen=10485760"
                                "&dur=100.0&sig=x"));
        QJsonObject init;
        init.insert(QStringLiteral("start"), QString::number(initStart));
        init.insert(QStringLiteral("end"), QString::number(initEnd));
        o.insert(QStringLiteral("initRange"), init);
        return o;
    };

    QJsonArray formats;
    formats.append(fmt("video/webm; codecs=\"vp9\"", 1080, 0, 100));
    formats.append(fmt("video/mp4; codecs=\"av01.0.08M.08\"", 720, 0, 699));
    formats.append(fmt("video/mp4; codecs=\"av01.0.09M.08\"", 1080, 0, 699));

    int h = 0;
    const QString p = Yt::av1HlsPlaylist(formats, 1080, &h);
    check(!p.isEmpty(), "genera playlist con AV1");
    check(h == 1080, "elige la mayor altura AV1 <= maxHeight");
    check(p.contains(QLatin1String("#EXT-X-MAP:")), "incluye EXT-X-MAP");
    check(p.contains(QLatin1String("BYTERANGE=\"700@0\"")),
          "initRange del MAP correcto");
    check(p.contains(QLatin1String("/videoplayback/seg.mp4?")),
          "inserta el sufijo /seg.mp4");
    check(p.contains(QLatin1String("&nt=map\"")), "el MAP lleva nt=map");
    check(p.contains(QLatin1String("#EXT-X-BYTERANGE:2097152@700")),
          "primer segmento de 2 MB desde initEnd+1");
    check(p.endsWith(QLatin1String("#EXT-X-ENDLIST\n")), "cierra con ENDLIST");

    int segs = 0;
    QSet<int> nt;
    const QStringList lines =
        p.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    for (const QString &ln : lines) {
        if (!ln.startsWith(QLatin1String("https://")))
            continue;
        const int i = ln.indexOf(QLatin1String("&nt="));
        if (i < 0)
            continue;
        const QString v = ln.mid(i + 4);
        if (v == QLatin1String("map"))
            continue;
        nt.insert(v.toInt());
        ++segs;
    }
    check(segs == 5, "5 segmentos para 10 MB con init de 700 B");
    check(nt.size() == segs, "&nt distinto por segmento (evita fusión)");
    bool dense = true;
    for (int i = 0; i < segs; ++i)
        if (!nt.contains(i))
            dense = false;
    check(dense, "&nt consecutivo 0..n-1");

    QJsonArray onlyVp9;
    onlyVp9.append(fmt("video/webm; codecs=\"vp9\"", 1080, 0, 100));
    check(Yt::av1HlsPlaylist(onlyVp9, 1080, &h).isEmpty(),
          "sin AV1 devuelve vacío (fallback al HLS de YouTube)");
    check(Yt::av1HlsPlaylist(formats, 480, &h).isEmpty(),
          "maxHeight sin AV1 disponible devuelve vacío");

    // --- sidx: one HLS segment per real fragment (reliable seek) ---
    const auto be32 = [](QByteArray &b, quint32 v) {
        b.append(char((v >> 24) & 0xff));
        b.append(char((v >> 16) & 0xff));
        b.append(char((v >> 8) & 0xff));
        b.append(char(v & 0xff));
    };
    const auto be16 = [](QByteArray &b, quint16 v) {
        b.append(char((v >> 8) & 0xff));
        b.append(char(v & 0xff));
    };
    const QVector<quint32> fsz{1000, 2500, 1750};
    const QVector<double> fsec{2.5, 2.5, 1.0};
    QByteArray box;
    be32(box, 0);                                   // box size (below)
    box.append("sidx");
    be32(box, 0);                                   // version 0 + flags
    be32(box, 1);                                   // reference_ID
    be32(box, 30000);                               // timescale
    be32(box, 0);                                   // earliest_presentation
    be32(box, 1234);                                // first_offset
    be16(box, 0);                                   // reserved
    be16(box, quint16(fsz.size()));                 // reference_count
    for (int i = 0; i < fsz.size(); ++i) {
        be32(box, fsz[i]);
        be32(box, quint32(fsec[i] * 30000.0));
        be32(box, 0x90000000);                      // SAP
    }
    const quint32 boxSize = quint32(box.size());
    box[0] = char((boxSize >> 24) & 0xff);
    box[1] = char((boxSize >> 16) & 0xff);
    box[2] = char((boxSize >> 8) & 0xff);
    box[3] = char(boxSize & 0xff);

    qint64 firstOff = -1;
    const QVector<Yt::Av1Fragment> parsed = Yt::av1ParseSidx(box, &firstOff);
    check(parsed.size() == 3, "sidx: parsea los 3 fragmentos");
    check(firstOff == 1234, "sidx: first_offset");
    check(parsed.size() == 3 && parsed[0].size == 1000
              && qAbs(parsed[1].duration - 2.5) < 1e-6,
          "sidx: tamaño y duración por fragmento");

    QJsonArray av1only;
    av1only.append(fmt("video/mp4; codecs=\"av01.0.08M.08\"", 720, 0, 699));
    QVector<Yt::Av1Fragment> frags{{1000, 2.5}, {2500, 2.5}, {1750, 1.0}};
    const QString pf = Yt::av1HlsPlaylist(av1only, 720, &h, frags, 5000);
    check(pf.contains(QLatin1String("#EXT-X-BYTERANGE:1000@5000")),
          "sidx: primer segmento en la frontera real");
    check(pf.contains(QLatin1String("#EXT-X-BYTERANGE:2500@6000")),
          "sidx: segundo segmento contiguo");
    check(pf.contains(QLatin1String("#EXT-X-BYTERANGE:1750@8500")),
          "sidx: tercer segmento contiguo");
    check(pf.contains(QLatin1String("#EXTINF:2.500,")),
          "sidx: EXTINF real del fragmento");

    std::fprintf(stderr, "AV1-HLS SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}
