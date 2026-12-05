#pragma once

#include <QWidget>
#include <QVector>

#include "../../models.h"
#include "../../video_variant.h"
#include "../../subtitle_track.h"
#include "../icons.h"
#include "../live_detect.h"

class VideoCacheRepo;
class FavoritesRepo;
class WatchLaterRepo;
class PlaylistsRepo;
class StarredRepo;
class SubscriptionsRepo;
class SettingsRepo;
class PlayerController;
class PlayerWidget;
class ThumbnailCache;
class Yt;

class QFrame;
class QAbstractButton;
class QLabel;
class QListWidget;
class QMenu;
class QPushButton;
class QScrollArea;
class QStackedWidget;
class QTimer;
class QEvent;
class SeekSlider;
class QSlider;
class VideoListView;
class CommentList;

class PlayerContainer;

class WatchPage : public QWidget
{
    Q_OBJECT

public:
    explicit WatchPage(Yt *yt, PlayerController *player,
                       PlayerWidget *playerWidget,
                       VideoCacheRepo *cache, FavoritesRepo *favorites,
                       StarredRepo *starred, WatchLaterRepo *watchLater,
                       SubscriptionsRepo *subs, SettingsRepo *settings,
                       ThumbnailCache *thumbs, PlaylistsRepo *playlists,
                       QWidget *parent = nullptr);

    void setWatchData(const QVector<VideoInfo> &queue, int startIndex);
    // Generates the RDAMVM mix queue for the given video (explicit click from
    // outside "A continuación": search, home, channel). Not auto-generated.
    void triggerRadio(const QString &videoId);

    // Mini player with live video: moves the PlayerWidget (and its overlay) to the
    // mini bar's `host` widget while keeping it visible/rendering, so that
    // mpv does not accumulate frames nor the decoder reconfigure. attachPlayer()
    // puts it back into the page's video area. Reparenting within the same
    // window preserves the GL context and the mpv_render_context.
    void detachPlayerTo(QWidget *host);
    void attachPlayer();
    bool playerDetached() const { return m_playerDetached; }

    // Shorts (vertical) presentation of this page: the video area fills the
    // whole page height (mpv centers the vertical video with black side
    // bands), the description/queue are hidden and the Shorts chrome appears
    // over the video (channel/title/views + like/dislike + up/down). It is
    // the playback surface of the bottom bar's Shorts tab and of any Short
    // opened from a channel.
    void setShortsMode(bool on);
    bool shortsMode() const { return m_shortsMode; }
    bool inFullscreen() const { return m_inFullscreen; }
    // Shows the Refresh button in the Shorts side column (only for the Shorts
    // tab's reel feed, hidden for channel Shorts).
    void setShortsRefreshEnabled(bool on);
    // Black cover with `text` while the Shorts feed loads or fails. Empty
    // text hides it and leaves only the vertical player. `allowRetry` shows
    // the retry button (only on error/empty, never while loading).
    void setShortsStatus(const QString &text, bool allowRetry = false);

signals:
    // The user wants to download the video that is on screen.
    // The user chose in the menu of the download: the height (0 = the best
    // one), the codec (empty = the default one, the smallest) and whether
    // only the audio is wanted (as an mp3).
    void downloadRequested(const QString &videoId, const QString &title,
                           const QString &channel, int height,
                           const QString &codec, bool audioOnly);
    void backRequested();
    void channelRequested(const QString &channelId, const QString &name);
    void playlistRequested(const QString &playlistId, const QString &preferredVideoId = QString());
    void fullscreenToggled(bool on);
    // The Shorts tab could not load the feed and the person pressed the
    // retry of the cover.
    void shortsRetryRequested();
    // The user asked to refresh the Shorts tab feed (side button or F5/Ctrl+R).
    void shortsRefreshRequested();
    // The user marked the current Short "No me interesa" / hid its channel
    // (the ⋮ menu of the Shorts side column).
    void shortsNotInterestedRequested();
    void shortsHideChannelRequested();

private slots:
    void onCurrentChanged();
    void onQueueChanged();
    void onPhaseChanged(const QString &phase);
    void onPositionChanged(double position, double duration);
    // Volume/mute changed through any path (keyboard, slider, mute
    // button, setting): syncs the overlay slider live.
    void onVolumeChanged();
    void onDetailReady(const VideoInfo &video, const QString &desc,
                       qint64 likes, const QVector<FormatInfo> &formats);
    void onDetailFailed(const QString &videoId);
    void onChannelInfo(const ChannelInfo &channel);
    void onAvatarReady(const QString &key);
    void onQualityChanged(int index);
    void onVideoSizeChanged(int width, int height);
    void loadPendingSubtitles();
    void onPlayPause();
    void onToggleMute();
    void onNextUpActivated(int index, const VideoInfo &video);
    void onRelatedReady(const QString &videoId, const QVector<VideoInfo> &videos);
    void onRadioReady(const QString &videoId, const QVector<VideoInfo> &videos);
    void onCurrentDetailReady(const QString &videoId, const QString &title,
                              const QString &description);
    // The backend reported the media's real duration: it is saved into the video
    // cache (the one "Continuar viendo" reads), filling the gap for
    // videos that arrived from search/home/channel without a duration.
    void onDurationKnown(double seconds);

public slots:
    void toggleFullscreen();
    // Re-applies the overlay slider's range/value from the controller
    // (e.g. when the "Maximum volume" setting changes in Settings).
    void refreshVolumeSlider();
    // Re-applies styles/icons that depend on the accent color (Subscribe
    // button, active actions, description links, overlay subs icon). Called
    // from MainWindow when the accent changes in Settings, so everything follows
    // the color without rebuilding the page.
    void applyAccent();

    // Re-picks the subtitle track/translation from the persistent settings
    // ("subtitle_language", "subtitle_auto_translate") and, if the CC overlay
    // is showing, reloads it with the new URL. Called from MainWindow when
    // those settings change in Ajustes.
    void applySubtitleSettings();

    // Applies the "look" of the CC overlay (size + background box) from the
    // persistent settings ("subtitle_size", "subtitle_background"). Separate
    // from applySubtitleSettings() because it does not touch the track/URL.
    // Called from MainWindow when those settings change in Ajustes.
    void applySubtitleAppearance();

    // Re-applies the composed labels (title, channel/subscribe buttons, meta line,
    // queue counter, quality tooltip) in the active language. Called by MainWindow
    // when the language changes; the static chrome is live-bound.
    void retranslate();

    // The resolutions this video has, from the highest to the lowest: the
    // same list the quality menu offers, with the ones that are not
    // available already hidden. The menu of the download uses it, so that
    // clicking the button does not have to ask YouTube for anything.
    QVector<int> availableHeights() const;
    // The codec that this PC can reproduce: the one of the hardware
    // profile ("av1-hw" -> av1, "vp9-hw" -> vp9, "h264-hw" or "soft-all" ->
    // h264). It is the one that the menu of the download marks as
    // "recommended".
    QString recommendedCodec() const;

    // Opens the menu of the download (the resolutions and the option of only
    // the audio) and asks for it. It is the same kind of menu as the one of
    // the three dots of a row.
    void showDownloadMenu();

private:
    void updateQueue();
    void updateInfo();
    // Paints the Shorts chrome with the current Short (channel, title, views,
    // like state) and hides it outside Shorts/fullscreen.
    void updateShortsInfo();
    // Places the Shorts chrome over the player area (the scroll can move it).
    void positionShortsChrome();
    // True when the Shorts scrubbed-preview bubble must follow a horizontal
    // drag on the video (Shorts surface, media loaded and not covered).
    bool shortsScrubEnabled() const;
    // Moves the preview bubble to `globalX` and seeks the current Short to the
    // time that position maps to inside the video area.
    void updateShortsScrub(int globalX);
    void hideShortsScrub();
    // Toggles the local "Me gusta" of the current Short (the same action as the
    // overlay's like button) and shows the double-tap feedback.
    void toggleShortsLike();
    // Brief centered feedback of a double-tap like: the thumb in the accent
    // colour when the Short got liked, muted when it was removed.
    void showShortsLikePill(bool liked);
    // Meta line (views · date) alone, without re-requesting the channel avatar.
    void updateMeta();
    // Writes the gear's tooltip: the active resolution if it is known, the plain
    // "Calidad" key otherwise. Shared by the constructor, setQualityIndex,
    // onVideoSizeChanged and retranslate.
    void refreshQualityTooltip();
    void updateChannelRow();
    void updateSubscribeButton(bool subscribed);
    void updateSubscription(const VideoInfo &v, bool subscribe);
    void updateActionButtons();
    void enterFullscreen();
    void leaveFullscreen();
    int qualityIndexForHeight(int height) const;
    int idxToQuality(int idx) const;
    void setQualityIndex(int index);
    void toggleQualityMenu();
    // Connected to PlayerWidget::qualityLimitsChanged: hides the resolution
    // menu items above the file's real ceiling. Ignores
    // values <= 0 (incomplete load) so as not to break the menu.
    void applyQualityLimits(int maxVideoHeight);
    // Connected to Yt::streamHeightsReady: stores the maximum height the video
    // offers (adaptiveFormats) so Auto does not hide real qualities the
    // loaded stream lacks (e.g. Auto asks 360 for a 1080 video).
    void onStreamHeights(const QString &videoId, const QVector<int> &heights);
    // Connected to Yt::streamVariantsReady: stores the variants of the
    // video (height, codec and real size) for the menu of the download.
    void onStreamVariants(const QString &videoId,
                          const QVector<VideoVariant> &variants);
    // Paints the video description as rich HTML (links + line
    // breaks) and stores the plain text. Empty = hides the description. It is
    // ALWAYS shown complete (no collapse, no "…más").
    void applyDescription(const QString &description);
    // True if the given video is the one being played (ignores responses
    // arriving late, for a video already replaced).
    bool isCurrentVideo(const QString &videoId) const;
    void showPlaylistMenu();
    // Same "Añadir a playlist" menu, anchored to an arbitrary button (the
    // Shorts side column). `anchor` null falls back to m_playlistBtn/cursor.
    void showPlaylistMenuAt(QWidget *anchor);
    // Options menu ("⋯") of an "A continuación" row: "Quitar de la
    // cola" (Remove from queue; not offered for the video being played) plus the
    // standard actions shared with the other row-bearing surfaces.
    void showQueueRowMenu(int index, const VideoInfo &video,
                          const QPoint &globalPos);
    // "Nueva playlist": nt::inputText (the app's dialog, the same as
    // Library, History and Playlist). If a video is passed, it is added to the
    // new playlist.
    void promptNewPlaylist(const QString &videoId);
    void showOverlayControls();
    void hideOverlayControls();
    void updateOverlayIcons();
    // Repaints the clock chip of the control bar from m_lastPos / m_lastDur
    // (or the live mark). Separate from the tick so clicking the chip swaps
    // total <-> remaining without waiting for the next position update.
    void updateClockChip();
    bool isVideoClick(const QObject *watched) const;
    bool isControlClick(const QObject *watched) const;

    bool eventFilter(QObject *watched, QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;

    Yt *m_yt;
    PlayerController *m_player;
    PlayerWidget *m_playerWidget = nullptr;
    PlayerContainer *m_playerContainer = nullptr;
    bool m_playerDetached = false;
    VideoCacheRepo *m_cache;
    FavoritesRepo *m_favs;
    StarredRepo *m_starred;
    WatchLaterRepo *m_watchLater;
    SubscriptionsRepo *m_subs;
    SettingsRepo *m_settings;
    ThumbnailCache *m_thumbs;
    PlaylistsRepo *m_playlists;
    bool m_liked = false;
    bool m_disliked = false;
    bool m_isStarred = false;
    bool m_watchLaterMarked = false;

    // Player's "Volver" (Back): floating link OVER the video that only appears with
    // the mouse. Lives on the overlay page (gl) and shares the 2.5 s cycle of
    // the controls; hidden in fullscreen, where only the video should remain.
    QPushButton *m_back;
    QStackedWidget *m_overlay;
    QLabel *m_errorLabel;
    // Single SCROLL for the whole page: video on top + row with description and
    // "A continuación" (right, no vertical limit), moved by the same
    // scroll (YouTube style).
    QScrollArea *m_topScroll = nullptr;
    QWidget *m_bottomWidget = nullptr;
    // Description block (title/meta/channel/actions/description) inside
    // the scroll. Hidden in fullscreen to leave only the video.
    QWidget *m_watchBody = nullptr;
    // The row of the description and of the queue (the parent of
    // m_watchBody): in FULLSCREEN the whole row is hidden (hiding only its
    // two blocks left the row taking space at the bottom of the screen).
    QWidget *m_midRow = nullptr;
    // The space at the end of the content of the scroll: in FULLSCREEN it
    // is hidden so that all the height goes to the player.
    QWidget *m_bottomSpacer = nullptr;
    bool m_inFullscreen = false;
    QLabel *m_title;
    QLabel *m_meta;
    QPushButton *m_channelBtn;
    QString m_channelAvatarKey;
    QString m_channelAvatarUrl;
    QPushButton *m_subscribeBtn;
    QPushButton *m_likeBtn;
    QPushButton *m_dislikeBtn;
    QPushButton *m_shareBtn;
    QPushButton *m_starBtn = nullptr;
    QPushButton *m_watchLaterBtn = nullptr;
    QPushButton *m_playlistBtn = nullptr;
    QPushButton *m_downloadBtn = nullptr;
    nt::Icon m_likeIcon = nt::Icon::Thumb;
    nt::Icon m_dislikeIcon = nt::Icon::ThumbDown;
    nt::Icon m_shareIcon = nt::Icon::Share;
    nt::Icon m_starIcon = nt::Icon::Star;
    nt::Icon m_starFilledIcon = nt::Icon::StarFilled;
    nt::Icon m_watchLaterIcon = nt::Icon::WatchLater;
    nt::Icon m_playlistIcon = nt::Icon::ListAdd;
    nt::Icon m_downloadIcon = nt::Icon::Download;
    QPushButton *m_quality;
    QFrame *m_qualityMenu;
    QWidget *m_qualityMenuAnchor;
    // Resolution menu items, aligned with kQualities[]/{360,480,
    // 720,1080,1440,2160}. Individually hidden (not removed) when the
    // loaded file lacks that track: see applyQualityLimits.
    QVector<QPushButton *> m_qualityItems;
    // REAL height of the video being played (mpv video-params/h). Lets the
    // button honestly show the height for sub-360p clips (where
    // kQualities[] has no entry), without lying with the closest 360p.
    int m_videoHeight = 0;
    int m_qualityIndex = 2;
    bool m_qualityMenuActive = false;
    bool m_autoQuality = false;
    int m_autoHeight = 360;
    // Maximum height the video offers according to Innertube (Yt::streamHeightsReady).
    // The menu offers all real qualities even if Auto asked for a
    // low one. 0 = unknown (falls back to the loaded stream's ceiling).
    int m_availableMaxH = 0;
    // The variants of the video (height, codec and real size), for the
    // menu of the download. Empty = the player does not know them yet (the
    // menu offers the resolutions alone).
    QVector<VideoVariant> m_variants;
    QLabel *m_descLabel;
    // Card grouping the description. The text is ALWAYS shown complete:
    // the 3-line collapse and the "…más"/"…menos" control were removed.
    QFrame *m_descCard = nullptr;
    // Comments card (anonymous read). It loads lazily, on demand.
    CommentList *m_comments = nullptr;
    VideoListView *m_nextUpList;
    // Queue counter, right-aligned next to the "A continuación" title.
    QLabel *m_queueCount = nullptr;

    // Floating controls over the video (overlay): single row.
    QWidget *m_ctrlBar = nullptr;
    QPushButton *m_ovShuffleBtn = nullptr;
    QPushButton *m_ovPlayBtn = nullptr;
    QPushButton *m_ovNextBtn = nullptr;
    QPushButton *m_ovPrevBtn = nullptr;
    QPushButton *m_ovRepeatBtn = nullptr;
    SeekSlider *m_ovSeek = nullptr;
    // Clock chip: elapsed / total (or "EN VIVO"). It is CLICKABLE, so a tap
    // swaps the right half between the total duration and the time left (the
    // "tiempo clicable" of the redesign). One widget, so the chip reads as a
    // single pill instead of three bare labels.
    QPushButton *m_ovTime = nullptr;
    // false = "0:00 / 18:41" (total); true = "0:00 / -18:41" (remaining).
    bool m_showRemaining = false;
    // Last position/duration fed by the clock tick (seconds), kept so the chip
    // can be rebuilt on click without waiting for the next tick.
    double m_lastPos = 0.0;
    double m_lastDur = 0.0;
    // Visible state of live mode (bar at the end, "EN VIVO", negative
    // clock). The DETECTION lives in nt::LiveDetector (unstable-duration
    // evidence + unlock); it is reset when the video changes.
    bool m_liveMedia = false;
    nt::LiveDetector m_liveDet;
    // Peak duration seen in live mode: the negative clock is monotonic
    // even if the reported duration fluctuates (DVR window).
    double m_liveDurPeak = 0.0;
    QPushButton *m_ovMuteBtn = nullptr;
    QSlider *m_ovVolume = nullptr;
    QPushButton *m_ovSubsBtn = nullptr;
    QPushButton *m_ovPlaylistBtn = nullptr;
    QPushButton *m_ovFsBtn = nullptr;
    QTimer *m_overlayTimer = nullptr;
    // State last applied to the overlay buttons by updateOverlayIcons().
    // That function is called from showOverlayControls(), which runs on every
    // real mouse move over the video, so rebuilding the eight icons and
    // setting them again repainted the whole control row for nothing when the
    // state had not changed. -1 = never applied (or invalidated by an accent
    // change, which re-tints the icons).
    int m_ovIconSig = -1;
    QPoint m_lastMousePos = QPoint(-100000, -100000);
    double m_volume = 100.0;
    bool m_subsVisible = false;
    QString m_pendingSubtitleUrl;
    // Plain track URL without tlang, retried by the overlay when the
    // translated request is rate-limited by YouTube (HTTP 429).
    QString m_pendingSubtitleFallback;
    class SubtitleOverlay *m_subtitleOverlay = nullptr;
    // The tracks of the current video, kept so a settings change (language /
    // auto-translate) can re-pick the URL without asking YouTube again.
    QVector<SubtitleTrack> m_subtitleTracks;
    // Whether YouTube offers translation languages for the current video
    // (translationLanguages non-empty): the gate that auto-translate needs,
    // because a tlang request on a video without translations is ignored.
    bool m_subtitleCanTranslate = false;
    // Computes the track URL (m_pendingSubtitleUrl, with tlang when
    // auto-translate applies) AND the plain track URL without tlang
    // (m_pendingSubtitleFallback), which the overlay retries when YouTube
    // rate-limits the translation (429). Empty when there are no tracks.
    void pickSubtitleUrls();
    qint64 m_lastVideoPressMs = -100000;
    QPoint m_lastVideoPressPos = QPoint(-100000, -100000);
    // A control in the box is pressed: the auto-hide timer must not
    // make the bar disappear mid-gesture.
    bool m_ctrlPressed = false;

    // --- Shorts chrome (vertical playback) -------------------------------
    bool m_shortsMode = false;
    bool m_shortsRefreshEnabled = false;
    bool m_shortsStatusVisible = false;
    bool m_shortsStatusAllowRetry = false;
    // Current text of the cover (restored after leaving fullscreen).
    QString m_shortsStatusText;
    QWidget *m_shortsInfo = nullptr;
    // Last signature applied to the Shorts info block by updateShortsInfo().
    // That function is reachable from a dozen places and a Short advance
    // triggers several of them; when nothing that changes the output did
    // change, the decoration (avatar, icons, unpolish/polish, texts, layout)
    // is skipped. Cleared when the block is not shown, so re-entering Shorts
    // still re-decorates.
    QByteArray m_shortsInfoSig;
    QPushButton *m_shortsChannelBtn = nullptr;
    QLabel *m_shortsTitle = nullptr;
    QLabel *m_shortsMeta = nullptr;
    QPushButton *m_shortsSubBtn = nullptr;
    QWidget *m_shortsSide = nullptr;
    QPushButton *m_shortsPrevBtn = nullptr;
    QPushButton *m_shortsNextBtn = nullptr;
    QPushButton *m_shortsLikeBtn = nullptr;
    QPushButton *m_shortsDislikeBtn = nullptr;
    QPushButton *m_shortsShareBtn = nullptr;
    QPushButton *m_shortsSaveBtn = nullptr;
    QPushButton *m_shortsMuteBtn = nullptr;
    QPushButton *m_shortsRefreshBtn = nullptr;
    QPushButton *m_shortsMoreBtn = nullptr;
    QWidget *m_shortsBusy = nullptr;
    QLabel *m_shortsBusyText = nullptr;
    QPushButton *m_shortsRetryBtn = nullptr;
    // Scrubbed-preview bubble: a pill with the time the drag points at
    // (ReelScrubbedPreviewView). Armed on a press over the video, it turns into
    // a real scrub once the drag moves horizontally enough; a press that never
    // becomes a scrub is still the tap that toggles play/pause.
    QLabel *m_shortsScrubBubble = nullptr;
    bool m_shortsScrubArmed = false;
    bool m_shortsScrubbing = false;
    QPoint m_shortsScrubOrigin = QPoint(-100000, -100000);
    // Double-tap feedback: a large thumb over the video, hidden by its timer.
    QLabel *m_shortsLikePill = nullptr;
    QTimer *m_shortsLikeTimer = nullptr;
    // Hold-to-pause: a press that rests on the video past the hold interval
    // pauses the Short until the pointer is released. Qt classifies the second
    // click of a double tap as its own press, which is what tells a double tap
    // (Me gusta) apart from a tap (play/pause).
    QTimer *m_shortsHoldTimer = nullptr;
    bool m_shortsHoldFired = false;
    bool m_shortsHoldPaused = false;
    bool m_shortsPressWasDouble = false;

    QVector<VideoInfo> m_queue;
    int m_queueStart = -1;
    QString m_description;
    qint64 m_likeCount = 0;
    bool m_fetchingDetail = false;
    // "A continuación" seeding: id of the video whose /next was already
    // requested (one request per video; new videos arriving from related
    // triggers fire their own /next when the queue nears the end again).
    QString m_relatedVideoId;
};