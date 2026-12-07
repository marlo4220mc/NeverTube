#pragma once

#include <QHash>
#include <QJsonArray>
#include <QObject>
#include <QString>
#include <QVector>

#include "models.h"
#include "subtitle_track.h"

class Ipv4Https;
class QTimer;

namespace sabr {
struct SabrConfig;
}

// A row of the search box suggestions dropdown.
// query: the query that would run when clicked. detail: supporting text of
// the entity when YouTube sends one ("Cantante y compositor peruano"), empty
// in normal rows.
struct Suggestion
{
    QString query;
    QString detail;
};

// YouTube stream resolution via the Innertube API, independent of
// the UI and the player.
//
// Flow: GET /sw.js_data → visitorData → POST youtubei/v1/player (NewPipe-style
// client cascade: VISIONOS primary, then IOS,
// WEB_EMBEDDED_PLAYER, TVHTML5_SIMPLY and ANDROID_VR) → streamingData
// (hlsManifestUrl + adaptiveFormats, the latter to know which video heights
// exist without feeding mpv). fetchMaster() downloads the indicated
// master HLS (any HTTPS host).
//
// The own HTTP/HTTPS transport forces an IPv4 connection (with SNI and
// TLS verification against the target host). YouTube blocks certain
// videos over IPv6 ("Sign in to confirm you're not a bot") on this network;
// not over IPv4.
//
// It knows neither PlayerWidget, nor mpv, nor any page. Only HTTP + JSON.
class Innertube : public QObject
{
    Q_OBJECT

public:
    explicit Innertube(QObject *parent = nullptr);
    ~Innertube() override;

    bool isBusy() const;

    // Use a visitorData persisted from a previous session (if the signature is
    // still valid, it skips the GET sw.js_data at startup). Called by Yt/the app with
    // the value stored in settings; if expired, it is ignored and refreshed on its own.
    void seedVisitorData(const QString &visitorData, qint64 expiresAt);

    // "hl" language for Innertube requests (translation of titles,
    // descriptions and views). The app sets it from audio_language: es/en/pt
    // translate into that language; "original" leaves the default hl (es, as
    // it was before: avoids auto-translation into English).
    void setHl(const QString &hl);
    QString hl() const { return m_hl; }

    // Invalidates the current session (visitorData + cached signed URLs) so
    // the next player request is made with a NEW visitorData (a different
    // YouTube session). This is the recovery from the "gated" session (403
    // mid-playback on audio and/or HLS segments): a normal re-resolution
    // with forceRefresh requests a fresh pot but INSIDE the same gated
    // session and fails again; rotating the visitorData is the only thing that leaves
    // the session. It does not touch in-flight requests nor the transport.
    void rotateSession();

    enum class ShortsFeedKind {
        Seed,
        Next,
        Prev,
        Refresh,
        SoftRefresh,
    };
    struct ShortsFeedPage {
        QVector<VideoInfo> entries;
        QVector<VideoInfo> prevEntries; // chronological order (oldest -> closest)
        QString nextContinuation;
        QString prevContinuation;
        QString refreshContinuation;
        QString softRefreshContinuation;
    };

public slots:
    // forceRefresh=true ignores and discards the video's session cache and repeats
    // the POST /player: the signed videoplayback URLs carry a per-request
    // budget and a second playback with the same URL gives 403.
    // allowConsumed=true reuses an already-played entry (for quality switches
    // on the active video); false only hits fresh unused prefetches.
    void fetchHls(const QString &videoId, int preferredClient = -1,
                  bool forceRefresh = false, bool allowConsumed = false,
                  const QString &playerParams = QString(),
                  const QString &reelWatchParams = QString());
    // Background prefetch on an isolated transport lane: populates m_hlsCache
    // (consumed=false) without touching m_videoId/m_flightVideoId or emitting
    // player signals.
    void prefetchPlayer(const QString &videoId, int maxHeight, bool preferAv1,
                        const QString &playerParams = QString(),
                        const QString &reelWatchParams = QString());
    // Async sidx range fetch for AV1 synthetic HLS (replaces blocking loop).
    void fetchAv1Sidx(const QString &videoId, int itag, const QString &url,
                      qint64 start, qint64 end);
    bool cachedAv1Sidx(const QString &videoId, int itag,
                       QVector<Av1Fragment> *fragsOut, qint64 *startOut) const;
    void cacheAv1Sidx(const QString &videoId, int itag,
                      const QVector<Av1Fragment> &frags, qint64 start);
    static QVector<Av1Fragment> parseAv1Sidx(const QByteArray &indexBox,
                                             qint64 *firstOffsetOut);
    // The adaptiveFormats of the /player, for the DOWNLOADER.
    //
    // It is a separate path because the downloader must not depend on the
    // player: the player may have a request in flight (the single-flight
    // of fetchHls then does nothing and the downloader waited FOREVER), and
    // the cached ones are not served while the transport is busy (the
    // comment of serveCachedHls: emitting hlsReady would trigger a real
    // GET of the master and abort the POST in flight).
    //
    // The formats come from the session cache when there are any, and the
    // POST /player is repeated when there are not.
    // `forceRefresh` drops the cached formats (their URLs have a per-request
    // budget: when they run out the server answers 401/403).
    void fetchAdaptiveFormats(const QString &videoId, bool forceRefresh = false);
    void fetchMaster(const QString &videoId, const QString &masterUrl);

    // Downloads the related videos ("A continuación" / recommendations) of the video
    // via POST youtubei/v1/next with the primary client (VISIONOS). It does
    // not touch the player/master flow; reuses the current visitorData.
    void fetchNext(const QString &videoId);

    // Watch-playlist "radio" YouTube Music style: POST /next with
    // playlistId RDAMVM<videoId> (+ radio params) which returns the queue of the
    // mix generated for the video. fetchRadioMore() requests the next batch with
    // the continuation token. Each video answers via radioReady().
    void fetchRadio(const QString &videoId);
    void fetchRadioMore();

    // Translated detail of the current video explicitly requested for the
    // watch (when /next is not requested to seed the queue, e.g. Radio):
    // a variant of fetchNext that only emits currentDetailReady.
    void fetchCurrentDetail(const QString &videoId);

    // Real Home (POST /browse, browseId FEwhat_to_watch) with the VISIONOS client.
    // It is the only tested endpoint that returns the feed (compactVideoRenderer/
    // shelfRenderer/verticalListRenderer) with a fresh visitorData; an
    // old persisted visitorData returns HTTP 500. That is why fetchHome()
    // forces a fresh sw.js_data (once per session) before the POST. The
    // results arrive via homeReady(); empty = no feed. fetchHomeMore()
    // requests the continuation (homeMoreReady). No retries or loop
    // regenerations.
    void fetchHome();
    void fetchHomeMore();

    // Videos of a subscribed channel (POST /browse, the channel's browseId + params of
    // the "Vídeos" tab) with the VISIONOS client. Reuses the same Home
    // compactVideoRenderer parser; they arrive via channelVideosReady(). Empty =
    // no videos.
    void fetchChannelVideos(const QString &channelId);

    // Search (POST /search). params specifies optional search filters (e.g.
    // playlists: EgIQAw==). fetchSearch() brings the first page; fetchSearchMore()
    // the continuation. searchReady() delivers only the new page.
    void fetchSearch(const QString &query, int limit = 20,
                     const QString &params = QString());
    void fetchSearchMore(int limit = 20);

    // Type-ahead suggestions for the search field. Plain GET to
    // suggestqueries.google.com (the real youtube.com autocomplete), without
    // touching the Innertube session. suggestReady ALWAYS emits the requested
    // query so the UI can discard out-of-order responses while the user keeps typing.
    void fetchSuggest(const QString &query);

    // Channel card (POST /browse, "Información" tab): name, avatar,
    // subscribers and description. channelInfoReady().
    void fetchChannelInfo(const QString &channelId);

    // Channel tab (videos|shorts|live). "videos" goes through VISIONOS
    // (compactVideoRenderer); shorts/live via the WEB client, because VISIONOS
    // does not expose those tabs (it returns Home). channelTabReady() with the
    // page and whether there is more.
    void fetchChannelTab(const QString &channelId, const QString &tab,
                         int limit = 25);
    void fetchChannelTabMore(const QString &channelId, const QString &tab,
                             int limit = 25);

    // Shorts feed of the bottom bar's Shorts tab: POST
    // /youtubei/v1/reel/reel_watch_sequence with the WEB client. With a seed
    // (the Short being watched) the sequence continues from it; without it
    // YouTube serves the general feed. Every page arrives through
    // shortsFeedReady(); fetchShortsFeedMore() asks for NEXT,
    // fetchShortsFeedPrev() asks for PREV, refreshShortsFeed() asks for
    // REFRESH (or a fresh cold feed), and softRefreshShortsFeed() /
    // reseedShortsFeed() extend the sequence when NEXT stalls or ends.
    void fetchShortsFeed(const QString &seedVideoId = QString());
    void fetchShortsFeedMore();
    void fetchShortsFeedPrev();
    void refreshShortsFeed();
    void softRefreshShortsFeed(const QString &token = QString());
    void reseedShortsFeed(const QString &seedVideoId);
    bool shortsFeedHasContinuation() const
    {
        return !m_reelContinuation.isEmpty();
    }
    bool shortsFeedHasPrev() const
    {
        return !m_reelPrevContinuation.isEmpty();
    }
    bool shortsFeedHasRefresh() const
    {
        return !m_reelRefreshContinuation.isEmpty();
    }
    QString shortsFeedSoftRefreshToken() const
    {
        return m_reelSoftRefreshContinuation;
    }
    bool shortsFeedInFlight() const { return m_reelInFlight; }
    bool shortsFeedPending() const { return m_reelPending; }
    // True when a NEXT/PREV continuation exists and either nothing is in
    // flight or only a lower-priority SoftRefresh is in flight (preempted,
    // matching ReelSequenceController in the Android client).
    bool canContinueShortsFeed() const;
    bool canPrevShortsFeed() const;
    // True for the kinds a user gesture may abort: SOFT_REFRESH (and a REFRESH
    // still waiting for visitorData) run in the background while the reel
    // plays, so NEXT/PREV take their place instead of waiting for them.
    static bool shortsFeedKindPreemptible(ShortsFeedKind kind);

    // Pure helpers, also covered by --selftest-shorts-feed.
    //
    // sequenceParams of a feed request: ReelSequence protobuf
    // (field1 = short id when seeded, field5 { field3 = 5 }, field10 = 25),
    // base64, URL-encoded ('=' -> %3D). Without a seed only field10 goes:
    // "UBk%3D", which is the general feed verified against YouTube.
    static QString shortsSequenceParams(const QString &seedVideoId);
    // JSON body of the POST. With a continuation it carries `continuation`
    // (proto field 3) verbatim because the server already percent-encodes it
    // (re-encoding %3D -> %253D is a 400); otherwise it carries
    // `sequenceParams` (proto field 4). Exactly one of the two, matching the
    // XOR the Android client asserts (audg.b()).
    static QJsonObject reelSequenceBody(const QJsonObject &client,
                                        const QString &seedVideoId,
                                        const QString &continuation);
    // Parser of a page: entries[] + prevEntries[] (reversed to chronological
    // order) + NEXT/PREV/REFRESH/SOFT_REFRESH continuation tokens.
    static ShortsFeedPage parseShortsFeedPage(const QJsonObject &root);
    static bool shortsFeedSelfTest();

    // Video detail (title, channel, views, date, description and "me
    // gusta") from the /next. videoDetailReady().
    void fetchVideoDetail(const QString &videoId);

    // Comments of a video (anonymous: the app only READS them). The WEB /next
    // exposes the comments engagement panel only as a continuation token, so
    // fetchComments() makes two requests on its own lane: the panel (sort menu,
    // total, first token) and the first page. fetchCommentsPage() loads a page
    // with a token (replace = a sort change), fetchCommentReplies() the replies
    // of a comment. Each answer goes to its own signal; parse with
    // parseCommentsPanel()/parseCommentsPage() (also covered by
    // --selftest-comments).
    void fetchComments(const QString &videoId);
    void fetchCommentsPage(const QString &videoId, const QString &continuation,
                           bool replace);
    void fetchCommentReplies(const QString &videoId, const QString &commentId,
                             const QString &continuation);
    static CommentPage parseCommentsPanel(const QJsonObject &root);
    static CommentBatch parseCommentsPage(const QJsonObject &root);
    static bool commentsSelfTest();

    // Playlist detail (POST /browse, browseId VL<id>): header + videos.
    void fetchPlaylist(const QString &playlistId, int limit = 50);

    // True if the last Home response brought a continuation token.
    bool hasHomeContinuation() const { return !m_homeContinuation.isEmpty(); }
    bool hasChannelTabContinuation(const QString &channelId,
                                   const QString &tab) const;
    bool canContinueChannelTab(const QString &channelId,
                               const QString &tab) const;

    // Innertube client that produced the most recent hlsReady, or -1 if none
    // has won yet (for example after regenerating visitorData). Yt uses it to
    // remember which client managed to play and prioritize it on
    // resolution changes.
    int lastWinClient() const { return m_lastWinClient; }

    // The player response declares the media as a CURRENT LIVE BROADCAST
    // (videoDetails.isLive): an authoritative YouTube signal, not inferred from the
    // duration. Yt uses it to mark the StreamInfo so the UI enters LIVE MODE
    // instantly (and covers pure live streams with dur=0).
    bool lastIsLive() const { return m_lastIsLive; }

    // Populates SABR streaming URL, ustreamer config and client metadata from
    // the most recent player response for `videoId`. Returns false if absent.
    bool fillSabrClientConfig(const QString &videoId,
                              sabr::SabrConfig *out) const;
    // Marks a prefetched cache entry as consumed when a pre-buffered SABR
    // session takes over directly, returning its heights/formats/client.
    bool consumePrefetchedHls(const QString &videoId,
                              QVector<int> *heightsOut = nullptr,
                              QJsonArray *formatsOut = nullptr,
                              int *winClientOut = nullptr,
                              QVector<SubtitleTrack> *subtitleTracksOut = nullptr,
                              QVector<SubtitleTranslation> *translationsOut =
                                  nullptr);

    // Path of the resolution cache (hls+master) JSON file on disk.
    // Public so the application reset can delete it with the
    // same path the persistence uses.
    static QString hlsCacheFilePath();
    static bool playerParamsSelfTest();
    static bool shortsChannelBrowseSelfTest();

signals:
    // videoHeights: video heights (unique, ascending) present in the
    // response player's adaptiveFormats. Empty if it could not be extracted.
    void hlsReady(const QString &videoId, const QString &hlsUrl,
                  const QVector<int> &videoHeights);
    void masterReady(const QString &videoId, const QByteArray &masterBody);
    // Complete adaptiveFormats (with a direct url per format) of the
    // /player response. Yt consumes it to build the single-video "edge" master
    // + audio from Innertube; if empty (or its entries bring no
    // url), Yt falls back to the classic hlsManifestUrl → fetchMaster mode.
    // The POST /player for the downloader failed.
    void formatsFailed(const QString &videoId);
    void formatsReady(const QString &videoId, const QJsonArray &adaptiveFormats,
                      int durationSeconds);
    void prefetchReady(const QString &videoId, const QJsonArray &adaptiveFormats,
                       bool isLive);
    void av1SidxReady(const QString &videoId, int itag,
                      const QVector<Av1Fragment> &fragments,
                      qint64 fragmentsStart);
    void captionsReady(const QString &videoId,
                       const QVector<SubtitleTrack> &tracks,
                       const QVector<SubtitleTranslation> &translations);
    void failed(const QString &videoId, const QString &reason);
    // Related videos of the requested video via /next. Empty list if it could
    // not be extracted or the response does not bring them.
    void relatedReady(const QString &videoId, const QVector<VideoInfo> &videos);
    // Queue of the requested video's mix/radio via /next (RDAMVM). Empty videos if
    // the client returned no queue (then the app decides to mix or continue).
    void radioReady(const QString &videoId, const QVector<VideoInfo> &videos);
    // Detail of the current video returned by /next: title and description in the
    // requested "hl" language (YouTube translation). Empty description =
    // the client did not include the metadata renderer of the video being played.
    void currentDetailReady(const QString &videoId, const QString &title,
                            const QString &description);
    // Home feed (browse FEwhat_to_watch). Empty = the endpoint did not return
    // videos (500 with an old visitorData, layout change, no feed
    // available).
    void homeReady(const QVector<VideoInfo> &videos);
    void homeMoreReady(const QVector<VideoInfo> &videos);
    // Same Home feed, but preserving the real sections: each titled shelf with
    // its own videos. The UI uses the titles for the chip row and renders the
    // videos section by section. `homeSectionsReady` is the first page;
    // `homeMoreSectionsReady` is an appended continuation (same sections,
    // grouped the way the response delivered them).
    void homeSectionsReady(const QVector<HomeSection> &sections);
    void homeMoreSectionsReady(const QVector<HomeSection> &sections);
    // Videos of a channel (browse "Vídeos" tab). Empty = no results.
    void channelVideosReady(const QString &channelId,
                            const QVector<VideoInfo> &videos);
    // Search results page (searchReady) and a channel tab
    // (channelTabReady). hasMore indicates whether YouTube issued a continuation token.
    void searchReady(const QString &query, const QVector<VideoInfo> &videos,
                     bool hasMore);
    // Type-ahead suggestions for searchQuery. Empty if the request failed or
    // the body brought no valid queries: the UI hides the dropdown.
    void suggestReady(const QString &searchQuery,
                      const QVector<Suggestion> &suggestions);
    void channelTabReady(const QString &channelId, const QString &tab,
                         const QVector<VideoInfo> &videos, bool hasMore);
    // Page of the Shorts feed (the Shorts tab and its continuations).
    void shortsFeedReady(const Innertube::ShortsFeedPage &page,
                         Innertube::ShortsFeedKind kind);
    // Channel card (name, avatar, subscribers, description).
    void channelInfoReady(const ChannelInfo &channel);
    // Detail of the current video (translated title/description + likes) from the /next.
    void videoDetailReady(const VideoInfo &video, const QString &description,
                          qint64 likeCount);
    // First page of comments (total, sort menu and continuation included).
    void commentsReady(const QString &videoId, const CommentPage &page);
    // A later page of comments (fetchCommentsPage). replace = sort change.
    void commentsPageReady(const QString &videoId, const CommentBatch &batch);
    // Replies of one comment (parentCommentId) and their own continuation.
    void commentRepliesReady(const QString &videoId,
                             const QString &parentCommentId,
                             const CommentBatch &batch);
    // The comments could not be read (HTTP/JSON failure): the card offers a
    // retry instead of going blank.
    void commentsFailed(const QString &videoId);
    // Header + videos of a playlist.
    void playlistReady(const PlaylistInfo &info,
                       const QVector<VideoInfo> &videos);
    // visitorData renewed or used for the first time; the app persists it to
    // avoid the GET sw.js_data on the next startup.
    void visitorDataReady(const QString &visitorData, qint64 expiresAt);

private:
    void fetchVisitorData();
    void requestPlayer();
    // Native Shorts watch call (POST reel/reel_item_watch) used instead of
    // /player while m_flightReelWatchParams is set.
    void requestReelItemWatch();
    // Wire body of POST reel/reel_item_watch (shared with the prefetch lane and
    // the offline selftest): {context, playerRequest{videoId, params}, params}.
    static QJsonObject reelItemWatchBody(const QJsonObject &client,
                                         const QString &videoId,
                                         const QString &playerParams,
                                         const QString &reelWatchParams);
    // True if a reel_item_watch response carries a playable playerResponse for
    // videoId (playabilityStatus OK, same id, hlsManifestUrl present).
    // *playerResponse receives the unwrapped response.
    static bool reelItemWatchPlayable(const QJsonObject &root,
                                      const QString &videoId,
                                      QJsonObject *playerResponse);
    void requestNext();
    void requestRadio();
    // Second request of the radio fallback: the same /next with the WEB
    // client, which returns lockupViewModel (with views and date) where VISIONOS
    // returns compactVideoRenderer (no date).
    void requestRadioWeb(const QString &videoId);
    // The next batch of the mix (with the continuation token): it is asked
    // when the list came short of videos (the reels took their place).
    void requestRadioWebMore(const QString &videoId,
                             const QString &continuation);
    void handleRadioWeb(const QString &videoId, bool ok, const QByteArray &body);
    // Launches the radio queued by fetchRadio() while another was in flight
    // (single-flight). Called at the terminal points of a radio, BEFORE the
    // finished radio is emitted: the player's request then takes the slot
    // ahead of the Descubre generator's next seed (see fetchRadio).
    void promoteQueuedRadio();
    void requestHome(const QString &continuation);
    void requestChannel();
    void handleHome(bool ok, const QString &error, const QByteArray &body,
                    bool more);
    void handleChannel(bool ok, const QString &error, const QByteArray &body);
    void requestSearch(bool more);
    void handleSuggest(const QString &query, bool ok, const QByteArray &body);
    void handleSearch(const QString &query, bool ok, const QString &error,
                      const QByteArray &body, bool more);
    void requestChannelInfo();
    void handleChannelInfo(const QString &channelId, bool ok,
                           const QString &error, const QByteArray &body);
    void requestChannelTab(const QString &channelId, const QString &tab,
                           bool more);
    void handleChannelTab(const QString &channelId, const QString &tab, bool ok,
                          const QString &error, const QByteArray &body,
                          bool more);
    void requestShortsFeed();
    void handleShortsFeed(bool ok, const QByteArray &body);
    void requestVideoDetail();
    void handleVideoDetail(const QString &videoId, bool ok,
                           const QString &error, const QByteArray &body);
    // First comments request: WEB /next with the videoId to read the
    // engagement panel (sorts + first continuation), then its first page.
    void requestCommentsPanel();
    // Continuation request of the comments lane: first/next page or replies.
    // `parentCommentId` non-empty marks a replies request; `replace` only has
    // meaning for pages (sort change).
    void requestCommentsContinuation(const QString &continuation,
                                     const QString &parentCommentId,
                                     bool replace);
    void handleCommentsPanel(const QString &videoId, bool ok,
                             const QString &error, const QByteArray &body);
    void handleCommentsContinuation(const QString &videoId,
                                    const QString &parentCommentId,
                                    bool replace, bool ok,
                                    const QString &error,
                                    const QByteArray &body);
    void requestPlaylist(bool web = false);
    void handlePlaylist(const QString &playlistId, bool ok,
                        const QString &error, const QByteArray &body);
    void handleNext(const QString &videoId, bool ok, const QString &error,
                    const QByteArray &body);
    void handleRadio(const QString &videoId, bool ok, const QString &error,
                     const QByteArray &body);
    void useFallbackVisitorData();
    // One retry per phase of the Home sections: if the browse (Home,
    // channel) responds 500/empty with the current persisted
    // visitorData, visitorData is refreshed ONCE and the phase is re-queued (the
    // dispatcher relaunches it). Avoids the forced sw.js_data refresh on every
    // startup; a real failure adds barely one GET + retry.
    bool retryBrowseWithFreshVisitor(bool *retried, bool *pending);
    // True if the current visitorData is usable (non-empty and not expired). When it is
    // false, the corresponding phase must set its *Pending, call
    // fetchVisitorData() and return: the dispatcher will relaunch it.
    bool hasFreshVisitor() const;
    void dispatchPending();
    void handleFormatsForDownloader(const QString &videoId, bool ok,
                                   const QByteArray &body);
    void handlePlayer(bool ok, const QString &error, const QByteArray &body);
    // Shared body of a successful /player or reel/reel_item_watch response:
    // playabilityStatus, videoDetails, streamingData → cache + signals. The
    // reel path extracts `playerResponse` first and passes it here.
    void processPlayerRoot(const QJsonObject &root);
    // Response of POST reel/reel_item_watch (the native Shorts watch call):
    // unwraps `playerResponse` and hands it to processPlayerRoot; on failure or
    // an empty playerResponse it advances the client or falls back to /player.
    void handleReelItemWatch(bool ok, const QString &error,
                             const QByteArray &body);
    // Last resort of the reel_item_watch path: re-issues the request through
    // /player (once) so a Short still plays if the reel endpoint misbehaves.
    void reelWatchFallback(const QString &reason);
    // Terminal /player failure: if the video came from a Shorts reel, retry
    // ONCE through the native reel/reel_item_watch call before failing.
    void retryViaReelOrFail(const QString &reason);
    void handleMaster(bool ok, const QString &error, const QByteArray &body);
    void fail(const QString &reason);
    QVector<VideoInfo> parseRelated(const QJsonObject &root) const;
    // compactVideoRenderer/videoRenderer renderer → VideoInfo. Fills
    // publishedAt with an approximate timestamp if there is only relative
    // text (e.g. "hace 3 días"). Used in Home and channels.
    VideoInfo videoFromHomeRenderer(const QJsonObject &item) const;
    // Walks the tree looking for compactVideoRenderer/videoRenderer (without
    // duplicating ids) up to maxCount, respecting the response order.
    QVector<VideoInfo> collectVideoRenderers(const QJsonObject &root,
                                             int maxCount) const;
    // Playback mix queue (playlistPanelVideoRenderer) + continuation
    // token to request more batches. Empty out if the client brings no
    // playback panel in the /next.
    void parseWatchQueue(const QJsonObject &root, QVector<VideoInfo> *out,
                         QString *continuation) const;
    // Parser of the Home feed (FEwhat_to_watch): walks the verified layout
    // singleColumnBrowseResultsRenderer → sectionListRenderer →
    // shelfRenderer → verticalListRenderer → compactVideoRenderer, keeping the
    // real sections (title + videos) instead of flattening them. If no shelves
    // are found (different layout, e.g. a rich grid) it returns a single
    // untitled section. Leaves the first continuation token (if any) in
    // *continuation. Limits: at most kHomeSectionCap sections, kHomeSectionVideos
    // per section and kHomeFeedVideos in total.
    QVector<HomeSection> parseHomeBrowse(const QJsonObject &root,
                                         QString *continuation) const;
    // /search page: compactVideoRenderer of the sectionListRenderer +
    // first continuation token. Limited to maxCount.
    QVector<VideoInfo> parseSearchBrowse(const QJsonObject &root, int maxCount,
                                         QString *continuation) const;
    // Modern renderers of the WEB client: lockupViewModel (channel videos/live/
    // playlists tabs, search, /next). Shorts are skipped here.
    QVector<VideoInfo> collectWebLockups(const QJsonObject &root,
                                         int maxCount) const;
    // Shorts of a channel's Shorts tab (shortsLockupViewModel / reelItemRenderer).
    QVector<VideoInfo> collectWebShorts(const QJsonObject &root,
                                        int maxCount) const;
    // Channel card from the "Información" browse: c4TabbedHeaderRenderer
    // (title, avatar, subscribers, handle) + channelAboutMetadataRenderer
    // (description, country, canonical url).
    static void parseChannelInfo(const QJsonObject &root, ChannelInfo *info);
    // Detail from the /next: videoMetadataRenderer (title, views, date, channel,
    // description) + likeButtonRenderer (likes).
    static void parseVideoDetail(const QJsonObject &root, VideoInfo *video,
                                 QString *description, qint64 *likeCount);
    // Playlist (browse VL<id>): playlistHeaderRenderer + playlistVideoRenderer.
    static void parsePlaylistBrowse(const QJsonObject &root, PlaylistInfo *info,
                                    QVector<VideoInfo> *videos);
    // First continuation token appearing in the tree (any
    // layout: continuationCommand / nextContinuationData /
    // reloadContinuationData). Empty if none.
    static QString firstContinuationToken(const QJsonObject &root);
    // Emits hlsReady/masterReady from the cache (current signature) using the
    // single-request generator/waiter. If there is no valid cache or there is a
    // request in flight for that videoId, it does nothing and the in-flight
    // request ends up re-emitting hlsReady/masterReady to everyone waiting.
    bool serveCachedHls(const QString &videoId, bool allowConsumed = false,
                        const QString &playerParams = QString());
    bool serveCachedMaster(const QString &videoId);
    qint64 expireFromUrl(const QString &url) const;
    void abortHedge();
    void launchHedgePlayer();
    void handlePrefetchPlayer(const QString &videoId, int maxHeight,
                              bool preferAv1, const QString &playerParams,
                              const QString &reelWatchParams, bool ok,
                              const QByteArray &body);
    // Same isolated lane, native reel endpoint: unwraps `playerResponse` and
    // falls back to /player on the same lane if it is not usable.
    void handlePrefetchReelItemWatch(const QString &videoId, int maxHeight,
                                     bool preferAv1,
                                     const QString &playerParams,
                                     const QString &reelWatchParams, bool ok,
                                     const QByteArray &body);
    // Issues the /player request of the isolated prefetch lane (initial call
    // and reel fallback).
    void requestPrefetchPlayer(const QString &videoId, int maxHeight,
                               bool preferAv1, const QString &playerParams);
    // Shared success tail of the prefetch lane (cache + prefetchReady + step 2).
    void storePrefetchRoot(const QString &videoId, int maxHeight,
                           bool preferAv1, const QString &playerParams,
                           const QJsonObject &root);
    void evictOldCacheEntries();
    friend bool prefetchCacheSelfTest();
    friend bool reelFilterSelfTest();
    friend bool shortsChannelBrowseSelfTest();

    // Translated detail of the current video: normal POST /next and emits
    // currentDetailReady with the videoMetadataRenderer (title and description
    // in the active "hl"). No client cascade (VISIONOS primary).
    void requestCurrentDetail();
    // Title and description of the /next's videoMetadataRenderer, in the
    // requested "hl" language. Empty output if the client did not include the renderer.
    static void parseCurrentDetail(const QJsonObject &root, QString *title,
                                   QString *description);

    // Persistence of the resolution cache (hls+master) to disk, to
    // reopen already-resolved videos without repeating POST player + GET master
    // while the URL signature remains valid. Same pattern as the
    // persisted visitorData (SettingsRepo), but in JSON.
    void saveHlsCacheToDisk() const;
    void loadHlsCacheFromDisk();

    Ipv4Https *m_http = nullptr;
    Ipv4Https *m_browseHttp = nullptr;
    Ipv4Https *m_prefetchHttp = nullptr;
    Ipv4Https *m_hedgeHttp = nullptr;
    // Own lane for the Shorts feed: the tab can ask for a page while a
    // channel tab or a /player is using m_browseHttp.
    Ipv4Https *m_reelHttp = nullptr;
    // Own lane for comments: reading them must never delay the /player or the
    // /next (and vice versa).
    Ipv4Https *m_commentsHttp = nullptr;
    QTimer *m_hedgeTimer = nullptr;
    QString m_videoId;
    QString m_visitorData;
    // "hl" language of the requests (translation of titles/descriptions by the
    // app from audio_language). "es" is the historical default (fix for
    // original titles against auto-translation into English).
    QString m_hl = QStringLiteral("es");
    qint64 m_visitorExpiresAt = 0;
    bool m_retryingVisitor = false;
    int m_clientIndex = 0;
    int m_lastWinClient = -1;
    // videoDetails.isLive of the most recent player response (current
    // resolution). Copied into the cache so a reuse of the same
    // one keeps the authoritative signal.
    bool m_lastIsLive = false;
    // True if the current visitorData was freshly obtained in this session
    // (sw.js_data). The player/next/radio phases request it at startup; the
    // Home sections (home/feed) use the persisted current one directly
    // and only refresh if a browse responds 500/empty
    // (single retry via m_*VisitorRetried).
    bool m_visitorDataFreshRun = false;
    // Pending after refreshing visitorData: the dispatcher launches the phases
    // that were left waiting (player first). m_visitorInFlight avoids launching two
    // GET sw.js_data at once when player + next/radio request visitorData
    // almost simultaneously.
    bool m_playerPending = false;
    bool m_visitorInFlight = false;

    // Session cache per videoId: signed hlsManifestUrl, master body and
    // its expiration (from the expire parameter of the signed URL). Avoids repeating
    // POST player + GET master on resolution changes of the same video.
    struct HlsCacheEntry
    {
        QString hlsUrl;
        QByteArray masterBody;
        QVector<int> heights; // adaptiveFormats heights (to filter the master)
        qint64 expiresAt = 0; // Unix moment after which the signature expires
        int clientIndex = -1;
        // adaptiveFormats of the /player (with direct url) + video duration:
        // they allow rebuilding the edge master without repeating the POST player.
        QJsonArray adaptiveFormats;
        int durationSeconds = 0;
        bool isLive = false;
        qint64 fetchedAtMs = 0;
        bool consumed = false;
        int av1Itag = 0;
        QVector<Av1Fragment> av1Fragments;
        qint64 av1FragmentsStart = -1;
        QString sabrUrl;
        QString ustreamerConfig;
        QString playerParams;
        // Captions carried by the /player response (playerCaptionsTracklist
        // Renderer). A background prefetch never emits captionsReady: it only
        // fills this entry, and the CC track list used to arrive solely in the
        // active player path, so a video opened from its hover prefetch had no
        // subtitles. They are stored here and emitted when the entry is served.
        QVector<SubtitleTrack> subtitleTracks;
        QVector<SubtitleTranslation> subtitleTranslations;
    };
    QHash<QString, HlsCacheEntry> m_hlsCache;
    // Single-flight per phase: if there is already an HLS or master request in flight
    // for m_flightVideoId, requests for the same videoId are resolved
    // when the first one finishes (Yt's guards filter by generation and all of
    // them receive the same hlsReady/masterReady/failed signals).
    QString m_flightVideoId;
    bool m_hlsInFlight = false;
    bool mMasterInFlight = false;
    bool m_waitingPrefetch = false;
    qint64 m_hlsStartMs = 0;
    qint64 m_masterStartMs = 0;

    // Isolated background prefetch state (never touches m_videoId/m_flightVideoId).
    bool m_prefetchInFlight = false;
    QString m_prefetchVideoId;
    QString m_prefetchPlayerParams;
    // Same hints as the active flight; the prefetch lane uses the native
    // Shorts call first and falls back to /player on its own lane.
    QString m_prefetchReelWatchParams;
    int m_prefetchMaxHeight = 1080;
    bool m_prefetchPreferAv1 = false;
    // When the prefetch POST/GET was launched: the response handlers log the
    // elapsed time so a slow endpoint can be told apart from a GUI stall.
    qint64 m_prefetchStartMs = 0;

    // Current /player request hint from a Shorts reelWatchEndpoint. Empty for
    // regular videos; not persisted in the per-video stream cache.
    QString m_flightPlayerParams;
    // Current reel/reel_item_watch hint (`reelWatchEndpoint.params`). When set,
    // the player request goes to the native Shorts endpoint; empty uses
    // /player. Same lifetime rules as m_flightPlayerParams.
    QString m_flightReelWatchParams;
    // True once the native reel/reel_item_watch attempt of this flight fell
    // back to /player, so a second failure cannot loop into the reel path.
    bool m_reelWatchFellBack = false;
    // True once the active /player attempt of this flight already fell back to
    // the native reel/reel_item_watch call, so a reel failure cannot bounce
    // back into the client cascade.
    bool m_reelWatchTried = false;

    // Async sidx fetch state for active player resolution.
    bool m_sidxInFlight = false;
    QString m_sidxVideoId;
    int m_sidxItag = 0;

    // Related videos request (/next). Independent of the player flow; uses
    // the same visitorData. m_nextPending is set when visitorData must be
    // refreshed before the POST can be launched.
    bool m_nextPending = false;
    bool m_nextInFlight = false;
    QString m_nextVideoId;
    int m_nextClientIndex = 0;
    QVector<VideoInfo> m_bestNext;

    // Radio queue request (/next with playlistId RDAMVM). Shares
    // visitorData and the same transport. The continuation token allows
    // requesting mix batches while it plays.
    bool m_radioPending = false;
    bool m_radioInFlight = false;
    QString m_radioVideoId;
    // Video whose fetchRadio arrived while another radio was in flight
    // (single-flight) and is therefore queued instead of dropped: promoted by
    // promoteQueuedRadio() at the next terminal point.
    QString m_radioQueuedId;
    QString m_radioContinuation;
    // Recommendation mix from the first client without an RDAMVM panel (fallback).
    QVector<VideoInfo> m_radioFallback;
    // Mix VISIONOS returned when there was no panel: kept while the
    // WEB version (with views and date) is requested and is the backup if that one fails.
    QVector<VideoInfo> m_radioVisionFallback;
    int m_radioClientIndex = 0;
    // The radio is asked for MORE when the list comes SHORT of videos: the
    // Shorts (the vertical ones) are left out, so 20 rows can be only 14
    // videos. The next batch is asked with the continuation token until
    // there are 20 videos or YouTube does not give a continuation.
    //
    // kRadioWantVideos is how many videos the queue wants (the person asked
    // for 20).
    static constexpr int kRadioWantVideos = 20;
    // The accumulation of the batches (the videos already gathered).
    QVector<VideoInfo> m_radioAccum;
    // The continuation of the LAST batch (for the next request).
    QString m_radioNextContinuation;
    // How many batches have been asked (the guard against a loop).
    int m_radioBatches = 0;

    // Translated detail of the current video (normal /next): title and description in
    // the requested "hl". Independent of the queue: never emits
    // relatedReady nor touches the seeding. m_currentDetailPending marks the wait
    // for the visitorData refresh.
    bool m_currentDetailPending = false;
    bool m_currentDetailInFlight = false;
    QString m_currentDetailVideoId;

    // Shorts feed (reel_watch_sequence). Tracks the 4 continuation slots
    // (NEXT, PREV, REFRESH, SOFT_REFRESH) plus the active request's kind,
    // token and seed so visitorData retries and priority preemption preserve
    // the exact request. Empty gap pages are followed up to kReelEmptyPages.
    bool m_reelInFlight = false;
    bool m_reelPending = false;
    bool m_reelRefreshPending = false;
    quint64 m_reelRequestGeneration = 0;
    bool m_reelVisitorRetried = false;
    ShortsFeedKind m_reelRequestKind = ShortsFeedKind::Seed;
    QString m_reelRequestToken;
    QString m_reelRequestSeed;
    QString m_reelContinuation;
    QString m_reelPrevContinuation;
    QString m_reelRefreshContinuation;
    QString m_reelSoftRefreshContinuation;
    QString m_reelSeed;
    int m_reelEmptyPages = 0;
    static constexpr int kReelEmptyPages = 3;

    // Real Home request (/browse FEwhat_to_watch). Independent of the
    // player flow; uses fresh visitorData. m_homeContinuation stores the
    // token for fetchHomeMore(); m_homePending marks the wait for the
    // visitorData refresh.
    bool m_homePending = false;
    bool m_homeInFlight = false;
    bool m_homeMoreInFlight = false;
    QString m_homeContinuation;
    bool m_homeVisitorRetried = false;

    // Channel videos request (browse "Vídeos" tab). One at a time
    // (HomePage chains them); uses fresh visitorData and the same transport.
    bool m_channelPending = false;
    bool m_channelInFlight = false;
    QString m_channelId;
    bool m_channelVisitorRetried = false;

    // Search (/search). First page and continuation; the stored token
    // enables fetchSearchMore().
    bool m_searchPending = false;
    bool m_searchInFlight = false;
    bool m_searchVisitorRetried = false;
    QString m_searchQuery;
    QString m_searchParams;
    QString m_searchContinuation;
    int m_searchLimit = 20;
    // Type-ahead suggestions. No paging or retry state: it is
    // a single one-shot request by prefix. Only the in-flight query is stored to
    // discard responses that arrive late (the user keeps typing).
    bool m_suggestInFlight = false;
    QString m_suggestQuery;
    // Channel card (browse "Información").
    bool m_chInfoPending = false;
    bool m_chInfoInFlight = false;
    bool m_chInfoVisitorRetried = false;
    QString m_chInfoId;
    // Channel tabs (videos via VISIONOS; shorts/live via WEB). The UI requests
    // all 3 at once, so each (channel, tab) has its own state: a single set of
    // members caused concurrent responses to be labeled with the last
    // requested tab.
    struct ChannelTabState
    {
        QString channelId;
        QString tab;
        bool inFlight = false;
        bool moreInFlight = false;
        bool pending = false;
        bool visitorRetried = false;
        QString continuation;
        int limit = 25;
    };
    QHash<QString, ChannelTabState> m_tabStates;
    static QString tabKey(const QString &channelId, const QString &tab);
    // Video detail (/next).
    bool m_detailPending = false;
    bool m_detailInFlight = false;
    bool m_detailVisitorRetried = false;
    QString m_detailId;
    // Comments (WEB /next engagement panel + continuations). The panel wait
    // for visitorData is tracked apart from the page requests: once the panel
    // answered, the page/reply continuations carry the visitorData in the
    // body and do not need a refresh.
    bool m_commentsPending = false;
    QString m_commentsVideoId;
    // First page of the initial fetch, kept while its continuation is in
    // flight so the sort menu and total survive the second request.
    CommentPage m_commentsHeader;
    bool m_commentsHeaderValid = false;
    // Last continuation in flight, to drop a repeated click on the same token.
    QString m_commentsTokenInFlight;
    // Playlist detail (browse VL<id>).
    bool m_plPending = false;
    bool m_plInFlight = false;
    bool m_plVisitorRetried = false;
    // The VISIONOS answer for a MIX (RD…) or an auto-generated list can come
    // back empty: the same browse is asked ONCE more with the WEB client (which
    // serves the modern lockups) before giving up.
    bool m_plWebRetried = false;
    QString m_plId;
};

// Isolated selftest of the sw.js_data → visitorData → player →
// hlsManifestUrl → adaptiveFormats heights chain. Does not touch the player.
// Returns true if the whole chain responds with HLS and heights.
bool innertubeSelfTest();

// OFFLINE and deterministic: the resolution of description links. YouTube
// elides long links in run.text and keeps the full destination in
// navigationEndpoint (urlEndpoint.url, browseEndpoint.canonicalBaseUrl or
// watchEndpoint.videoId); the parser must publish the FULL url so the
// auto-linkified "<a href>" points at the real link. Runs whose visible text
// is a label (not a URL) are left untouched.
bool descriptionLinksSelfTest();

// Diagnostic probe of the real Home (POST /browse, browseId FEwhat_to_watch).
// It is NOT the app's Home and does NOT touch HomePage nor the player: it only investigates
// whether the Home endpoint responds for the existing clients (VISIONOS
// first, then IOS/WEB/ANDROID as a diagnostic fallback), with or without
// persisted visitorData (NEVERTUBE_HOME_VISITOR). Prints HTTP status,
// timings, size, renderers, videos, continuations and anti-bot challenges.
bool homeBrowseSelfTest();

// Selftest of the Home feeds via Innertube: videos of a channel (browse
// "Vídeos" tab + params; channel configurable with NEVERTUBE_TEST_CHANNEL).
// Verifies HTTP status, size, renderers, real videos (id, title, duration),
// order, duplicates, limit and the empty/error behavior. Does not touch the
// player nor SQLite.
bool feedsProtocolSelfTest();

// Selftest of the Innertube browse endpoints: search, channel card,
// tabs (videos/shorts/live), video detail and playlist.
bool innertubeBrowseSelfTest();

// Probe of the suggestion endpoints (type-ahead of the search field).
// Measures the endpoint that the type-ahead USES (C1, suggestqueries with
// client=youtube) against two quality references, with the same prefix and the
// same network. Prints status, latency, size and how many suggestions are
// a real QUERY. Also runs suggestParseSelfTest() (offline) to pin down the
// parser behavior. The PASS/FAIL is of C1: that is the one the app uses.
bool suggestSelfTest();

// OFFLINE selftest of /complete/search parsing (no network or GPU, runs in CI).
// Pins down the three points where this endpoint can break silently:
//   1) the window.google.ac.h(...) wrapper is stripped and the JSON is read;
//   2) items WITHOUT a query (or with non-string text) are discarded, they do not
//      come out as blank rows;
//   3) a body that is not the known format (error HTML, empty JSON,
//      changed wrapper) returns an empty list and does NOT crash.
bool suggestParseSelfTest();

// OFFLINE selftest of the relative dates parser (relativeToIso). Pins down the real
// bug in which "hace N semanas" fell into the SECONDS branch — because "sem…"
// starts with 's' just like "seg…" —, the date came out N seconds from "now" and
// the app showed videos from 2/4 weeks ago as "hoy" (Home, channel, search,
// queue, playlist and Player). No network or GPU: runs in CI.
bool relativeDateSelfTest();

// OFFLINE selftest of prefetch cache semantics (consumed vs unused TTL,
// quality-switch reuse, and isolation from active player state).
bool prefetchCacheSelfTest();

// OFFLINE selftest of HTTP/1.1 chunked framing and header parsing used by
// keep-alive Ipv4Https transport.
bool httpFramingSelfTest();
