#pragma once

#include <QSet>
#include <QString>
#include <QVector>

struct VideoInfo
{
    QString id;
    QString title;
    QString channel;
    QString channelId;
    QString thumbnailUrl;
    QString description;
    QString publishedAt;
    int durationSeconds = 0;
    int viewCount = 0;
    // Current live stream: declared by the renderers (LIVE badge /
    // "En directo", /next viewCount "watching now") and by the player response
    // (videoDetails.isLive). Persisted in the cache (videos.is_live) and the
    // thumbnails show "En directo" instead of the duration.
    bool isLive = false;
    // The REAL size of the thumbnail (the largest one): it tells whether the
    // video is VERTICAL, and a vertical video is a Short (a reel). 0 = the
    // renderer did not bring the size.
    int thumbWidth = 0;
    int thumbHeight = 0;
    // It IS a Short (a reel): a vertical video. It is persisted (videos.
    // is_short) so that the lists that come from the database ("Continuar
    // viendo", the history) can leave them out too.
    bool isShort = false;
    // WEB Shorts lockups provide playerParams for the /player request. Empty
    // for regular videos and URLs; kept in-memory with the selected queue item.
    QString playerParams;
    // Per-entry SOFT_REFRESH token from reel_watch_sequence (bmbn.aa in the
    // Android client): refreshes the upcoming sequence from this Short when
    // NEXT stalls or ends. Empty outside reel feeds.
    QString softRefreshContinuation;
    // Per-item reel params (`reelWatchEndpoint.params`, bmbn.C in the Android
    // client): the second field of `playerRequest` in the POST
    // reel/reel_item_watch that plays a Short. Empty for regular videos and
    // URLs; kept in-memory with the selected queue item.
    QString reelWatchParams;
    // Playlist / mix the row belongs to (RD…, PL…, OLAK…): a mix does NOT have
    // a video id of its own in the modern layout, it has the id of the
    // playlist, so the row is only playable through it. Empty = plain video.
    // When `id` IS the playlist (a card of Search or of the Channel's
    // Playlists tab) both fields carry it and isPlaylist() says so.
    QString playlistId;
    // Videos of the playlist, when the row IS a playlist (0 = unknown).
    int playlistVideos = 0;
    // The row is the PLAYLIST itself (Search / Channel card), not a video.
    bool isPlaylist() const { return !playlistId.isEmpty() && playlistId == id; }
    // Any row that represents a playlist or a mix (the card, or a mix entry of
    // "A continuación" that brings a video AND its mix). Those are never
    // played automatically: clicking one loads the whole playlist.
    bool isPlaylistEntry() const { return !playlistId.isEmpty(); }
};

struct ChannelInfo
{
    QString id;
    QString name;
    QString avatarUrl;
    QString description;
    long long subscriberCount = 0;
};

struct FormatInfo
{
    QString formatId;
    QString label;
    QString ext;
    int height = 0;
};

// A fragment (subsegment) of an fMP4 stream parsed from its sidx box.
struct Av1Fragment
{
    qint64 size = 0;
    double duration = 0.0; // seconds
};

struct StreamInfo
{
    QString url;
    QString audioUrl;
    QString label;
    int height = 0;
    bool multipleUrls = false;
    // False only for streams BUILT by the app from finite media (the synthetic
    // AV1 HLS: an fMP4 with a VOD+ENDLIST playlist). Such a stream cannot be a
    // live stream by construction, so the live UI (EN VIVO, playhead at the
    // edge) is disabled for it even if the backend reports unstable durations
    // while loading. The other streams (YouTube master, filtered, edge) CAN be
    // live and keep true.
    bool canBeLive = true;
    // AUTHORITATIVE live signal (videoDetails.isLive from YouTube's player
    // response): true only if YouTube declares the media as a current live
    // stream. Lets us enter EN VIVO mode instantly, without waiting for the
    // "so far" duration to grow (and covers pure live streams with dur=0).
    bool isLive = false;
};

struct PlaylistInfo
{
    QString id;
    QString title;
    QString channel;
    QString thumbnailUrl;
    int videoCount = 0;
};

// A comment of the watch page (anonymous: the app only READS them). Parsed
// from the WEB /next engagement panel: the visible text lives in the
// commentEntityPayload mutations of frameworkUpdates, keyed by commentKey.
struct CommentInfo
{
    QString id;          // commentId
    QString author;      // displayName ("@handle")
    QString authorId;    // channelId (empty for some replies)
    QString authorAvatarUrl;
    QString text;        // plain text (the payload gives no runs)
    QString publishedTime;
    // Human like count as YouTube sends it ("110 K", "1,2 mil"). Kept as text
    // because a translated/abbreviated number cannot be compared reliably.
    QString likeCount;
    int replyCount = 0;
    // Human reply count as YouTube sends it ("755", "1,2 mil"): the number of
    // replies is shown verbatim (translating/abbreviating it again would
    // differ from the server).
    QString replyCountText;
    // 0 = top level, > 0 = reply. Replies arrive through their own
    // continuation and are appended under the parent comment.
    int replyLevel = 0;
    bool isCreator = false;
    bool isVerified = false;
    // "Ver N respuestas" continuation: empty when the comment has none.
    QString repliesContinuation;
};

// One entry of the "Ordenar por" menu of the comments panel
// (sortFilterSubMenuRenderer). `token` re-requests the first page in that
// order; `selected` marks the active one.
struct CommentSort
{
    QString title;
    QString token;
    bool selected = false;
};

// First page of a video's comments: the list plus the "mostrar más"
// continuation, the total count ("2,4 M", may be empty) and the sort menu.
struct CommentPage
{
    QVector<CommentInfo> comments;
    QString continuation;
    QString totalText;
    QVector<CommentSort> sorts;
    // False when the /next carried no comments engagement panel: comments are
    // disabled for the video (or the layout changed) and the card is hidden.
    bool available = false;
    // Message of the panel when the video does not accept comments. Empty when
    // the panel has the normal comment section.
    QString notice;
};

// A page of comments (a "Mostrar más" or a sort change). `replace` clears the
// list (sort changes) instead of appending (next page).
struct CommentBatch
{
    QVector<CommentInfo> comments;
    QString continuation;
    bool replace = false;
};

// Fallback thumbnail URL of a video, when the response/feed brings none. Only
// for valid YouTube ids (11 characters); empty otherwise.
inline QString fallbackThumbnailUrl(const QString &videoId)
{
    return videoId.size() == 11
        ? QStringLiteral("https://i.ytimg.com/vi/%1/hqdefault.jpg").arg(videoId)
        : QString();
}

// Nominal resolution tier of a video stream: for landscape (1280x720) it is
// height (720); for vertical Shorts (720x1280) it is the short side (720) so
// quality caps and menus match the real tier instead of dropping a 720p Short
// down to 360p.
constexpr int nominalVideoHeight(int width, int height) noexcept
{
    if (height <= 0)
        return 0;
    return (width > 0 && width < height) ? width : height;
}

constexpr bool shouldRequestShortsNext(bool shortsSession, bool loading,
                                       bool hasQueuedNext) noexcept
{
    return shortsSession && loading && !hasQueuedNext;
}

// Shorts live only on their own surface (the vertical player), like in the
// phone app: they never keep playing in the background. So a Short is NOT
// detached to the mini player and NOT published to the OS media controls
// (hardware media keys, desktop widget); leaving the Shorts page stops it
// instead of hiding it. A normal video, on the other hand, outlives its
// surface in both places (mini player + system media session).
constexpr bool videoKeepsBackgroundSession(bool shortsSession) noexcept
{
    return !shortsSession;
}

// Canonical share URL of a Short. Pure so the overlay button and its selftest
// cannot drift apart.
inline QString shortsShareUrl(const QString &videoId)
{
    return QStringLiteral("https://www.youtube.com/shorts/") + videoId;
}

// Window of feed indices drawn by the Shorts progress bar when the reel
// sequence is longer than the maximum number of segments that fit on screen.
struct ShortsProgressWindow
{
    int first = 0;
    int count = 0;
};

// Pure layout decision of the Shorts progress bar (see shorts_progress_bar.h):
// the whole sequence when it fits, otherwise a maxSegments-wide window centered
// on the current Short. Kept free of Qt widgets so it can be checked offline.
inline ShortsProgressWindow shortsProgressWindow(int total, int current,
                                                 int maxSegments)
{
    ShortsProgressWindow w;
    if (total <= 0 || maxSegments <= 0)
        return w;
    if (total <= maxSegments) {
        w.first = 0;
        w.count = total;
        return w;
    }
    w.count = maxSegments;
    w.first = qBound(0, current - maxSegments / 2, total - maxSegments);
    return w;
}

// Which gesture a completed press/release pair over the Shorts video is,
// decided when the click ends so the drag can win over the tap. Precedence is
// hold (paused while held) > scrub (horizontal drag) > double tap (Me gusta) >
// tap (play/pause). Pure so --selftest-shorts-tab pins all four paths without
// synthesizing Qt events.
enum class ShortsGestureOutcome { Tap, DoubleTap, Hold, Scrub };

inline ShortsGestureOutcome shortsGestureOutcome(bool holdFired, bool scrubbed,
                                                 bool doubleClick)
{
    if (holdFired)
        return ShortsGestureOutcome::Hold;
    if (scrubbed)
        return ShortsGestureOutcome::Scrub;
    if (doubleClick)
        return ShortsGestureOutcome::DoubleTap;
    return ShortsGestureOutcome::Tap;
}

// Leaving the Player page: the Shorts TAB feed (shortsFeed) is KEPT — paused
// if it was playing, left resolving otherwise — so returning to the tab
// resumes the same Short (MainWindow's page-change handler + startShortsFeed's
// resume path). Any other Shorts surface (a channel Short, shortsFeed false)
// is released as before: it has no resume path and no mini player. A normal
// video returns false and keeps playing in the mini player. Pure so
// --selftest-shorts-session can pin it without a window.
inline bool shortsKeepsFeedOnLeave(bool leavingPlayerPage, bool shortsFeed,
                                   bool shortsSession)
{
    return leavingPlayerPage && shortsFeed && shortsSession;
}

// Whether a feed entry must be dropped before it reaches the queue because the
// person marked it "No me interesa" or hid its channel (Shorts feed memory).
// The id set wins even if the channel is empty (isolated links). Pure so the
// filter cannot drift from its selftest.
inline bool shortsEntryHidden(const QString &videoId, const QString &channelId,
                              const QSet<QString> &notInterested,
                              const QSet<QString> &hiddenChannels)
{
    if (!videoId.isEmpty() && notInterested.contains(videoId))
        return true;
    return !channelId.isEmpty() && hiddenChannels.contains(channelId);
}
