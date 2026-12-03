#include "player_controller.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QRandomGenerator>
#include <QTimer>

#include <cstdio>

#include "db/repositories.h"
#include "debug.h"
#include "i18n.h"
#include "playerwidget.h"
#include "yt.h"

namespace {
// How often the position is saved to history. 20 s (was 60 s): that is what
// caused the delay of the "Continuar viendo" progress bar — with 60 s
// the user saw progress up to a minute stale. The cost per write is
// ONE INSERT OR REPLACE of a row in local SQLite, and savePosition() discards
// the write if the position has not advanced (video paused), so lowering the
// interval is noticeable neither in CPU nor on disk. The rest of the save points (pause, video
// change, aboutToQuit) still save instantly.
constexpr int kPositionFlushMs = 20000;
// Notification cadence of positionChanged for the UI (ms). The backends emit
// the position per tick (~15/s with mpv) and every emit repaints the clocks,
// the seek bar and the mini bar; 4/s is what YouTube shows and is below what
// the eye can tell on a clock of minutes. m_position/m_duration keep updating
// on every tick, so nothing that reads the state loses resolution.
constexpr int kPositionUiMs = 250;
// Minimum advance (ms) to treat the position to save as new. Avoids rewriting
// the same row when the flush fires with the video stopped.
constexpr qlonglong kPositionFlushMinDeltaMs = 2000;
// "Stable" playback window that resets the recovery attempt
// budget (a one-off interruption after a long healthy stretch must not
// drain what was accumulated). 5 min and NOT 60 s: YouTube's gated session dies at
// ~60 s of loading (premature EOF at ~1:03) and with 60 s the restart wiped the
// budget right before each death → reload → 60 s → reload… endless
// loop. With 5 min the gate never gets to restart and the budget is drained
// instead (max. 3 attempts → clear error); genuinely rare interruptions
// (past 5 min of healthy playback) still do not spend budget.
constexpr qint64 kRecoverBudgetResetMs = 300000;
}

PlayerController::PlayerController(Yt *yt, PlayerWidget *player,
                                   HistoryRepo *history,
                                   QObject *parent)
    : QObject(parent)
    , m_yt(yt)
    , m_player(player)
    , m_history(history)
{
    ensurePlayerConnections();
    m_flushTimer = new QTimer(this);
    m_flushTimer->setInterval(kPositionFlushMs);
    connect(m_flushTimer, &QTimer::timeout, this, [this] {
        savePosition();
        // Stable playback ≥5 min in a row: closes the recovery
        // episode (MainWindow disarms the gated-session auto-restart; without
        // this, after a restart that worked, the next gated session could no
        // longer restart).
        if (m_phase == QLatin1String("playing") && m_stableSince.isValid()
            && m_stableSince.elapsed() > kRecoverBudgetResetMs) {
            m_stableSince.restart();
            emit recoveryHealthy();
        }
    });
    m_prefetchTimer = new QTimer(this);
    m_prefetchTimer->setSingleShot(true);
    m_prefetchTimer->setInterval(3500);
    connect(m_prefetchTimer, &QTimer::timeout, this, [this] {
        if (m_isLocalFile || m_index < 0 || m_phase != QLatin1String("playing"))
            return;
        int nextIdx = nextPlayableIndex(m_index + 1);
        if (nextIdx < 0 && m_repeat)
            nextIdx = nextPlayableIndex(0);
        if (nextIdx < 0 || nextIdx == m_index)
            return;
        const VideoInfo &next = m_queue.at(nextIdx);
        const QString nextId = next.id;
        if (nextId.size() != 11 || nextId == m_lastPrefetchedNextId)
            return;
        m_lastPrefetchedNextId = nextId;
        NT_DEBUG("E2E queue prefetch nextIdx=%d id=%s\n", nextIdx,
                 nextId.toUtf8().constData());
        m_yt->prefetchStream(nextId, m_maxHeight, next.playerParams,
                             next.reelWatchParams);
    });
    if (m_yt) {
        connect(m_yt, &Yt::streamInterrupted, this,
                [this](const QString &videoId) {
                    if (m_isLocalFile || m_index < 0
                        || m_index >= m_queue.size())
                        return;
                    if (m_queue.at(m_index).id == videoId)
                        onStreamInterrupted();
                });
    }
    if (QCoreApplication *app = QCoreApplication::instance())
        connect(app, &QCoreApplication::aboutToQuit, this,
                [this] { savePosition(); });
}

void PlayerController::ensurePlayerConnections()
{
    if (!m_player)
        return;
    disconnect(m_stateConn);
    disconnect(m_posConn);
    disconnect(m_durConn);
    disconnect(m_errConn);
    disconnect(m_cacheConn);
    disconnect(m_stallConn);
    disconnect(m_interruptConn);
    disconnect(m_videoSizeConn);
    m_stallConn = connect(m_player, &PlayerWidget::streamStalled, this,
                          &PlayerController::onStreamStalled);
    m_interruptConn = connect(m_player, &PlayerWidget::streamInterrupted, this,
                              &PlayerController::onStreamInterrupted);
    m_stateConn = connect(m_player, &PlayerWidget::stateChanged, this,
                          &PlayerController::onPlayerState);
    m_posConn = connect(m_player, &PlayerWidget::positionChanged, this,
                        &PlayerController::onPlayerPosition);
    m_durConn = connect(m_player, &PlayerWidget::durationChanged, this,
                        &PlayerController::onPlayerDuration);
    m_errConn = connect(m_player, &PlayerWidget::mediaError, this,
                        &PlayerController::onPlayerError);
    m_cacheConn = connect(m_player, &PlayerWidget::cacheTimeUpdated, this,
                          &PlayerController::cacheTimeChanged);
    m_videoSizeConn = connect(m_player, &PlayerWidget::videoSizeChanged, this,
                              [this](int w, int h) {
                                  if (!m_firstFrameLogged
                                      && m_resolveTimer.isValid()
                                      && m_index >= 0
                                      && m_index < m_queue.size()) {
                                      m_firstFrameLogged = true;
                                      NT_DEBUG("E2E timing firstFrame=%lldms "
                                               "id=%s %dx%d\n",
                                               static_cast<long long>(
                                                   m_resolveTimer.elapsed()),
                                               m_queue.at(m_index)
                                                   .id.toUtf8()
                                                   .constData(),
                                               w, h);
                                  }
                              });
}

void PlayerController::setPlayer(PlayerWidget *player)
{
    m_player = player;
    ensurePlayerConnections();
}

void PlayerController::setMaxHeight(int height)
{
    m_maxHeight = height;
}

int PlayerController::maxHeight() const
{
    return m_maxHeight;
}

void PlayerController::playQueue(const QVector<VideoInfo> &videos,
                                 int startIndex, qlonglong startPositionMs)
{
    if (videos.isEmpty() || startIndex < 0 || startIndex >= videos.size())
        return;
    m_indexStartMs.clear();
    m_shortsSession = videos.at(startIndex).isShort;
    m_shortsLoading = false;
    m_shortsPrevAvailable = false;
    if (startPositionMs > 0)
        m_indexStartMs.insert(startIndex, startPositionMs);
    m_queue = videos;
    emit queueChanged();
    playIndex(startIndex);
}

void PlayerController::setShortsSession(bool enabled)
{
    m_shortsSession = enabled;
    if (!enabled) {
        m_shortsLoading = false;
        m_shortsPrevAvailable = false;
    }
    if (!enabled && m_prefetchTimer)
        m_prefetchTimer->stop();
    if (enabled)
        scheduleNextPrefetch();
}

void PlayerController::setShortsLoading(bool loading)
{
    if (m_shortsLoading == loading)
        return;
    m_shortsLoading = loading;
    emit queueChanged();
}

void PlayerController::setShortsPrevAvailable(bool available)
{
    if (m_shortsPrevAvailable == available)
        return;
    m_shortsPrevAvailable = available;
    emit queueChanged();
}

void PlayerController::setCurrentPlayerParams(const QString &playerParams)
{
    if (m_index < 0 || m_index >= m_queue.size() || playerParams.isEmpty())
        return;
    VideoInfo &current = m_queue[m_index];
    if (!current.playerParams.isEmpty())
        return;
    current.playerParams = playerParams;
    emit metadataChanged();
    // While a resolve is still in flight it was launched without the params:
    // restarting it with the hint is what turns "plays the first frame
    // without the Shorts context" into a correctly resolved Short.
    if (m_phase == QLatin1String("playing")
        || m_phase == QLatin1String("paused")
        || m_phase == QLatin1String("loading"))
        reloadCurrent();
}

void PlayerController::appendVideos(const QVector<VideoInfo> &videos)
{
    bool added = false;
    for (const VideoInfo &v : videos) {
        if (v.id.isEmpty())
            continue;
        bool dup = false;
        for (const VideoInfo &q : m_queue) {
            if (q.id == v.id) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            m_queue.append(v);
            added = true;
        }
    }
    if (added) {
        emit queueChanged();
        scheduleNextPrefetch();
    }
}

void PlayerController::prependVideos(const QVector<VideoInfo> &videos)
{
    QVector<VideoInfo> fresh;
    fresh.reserve(videos.size());
    for (const VideoInfo &v : videos) {
        if (v.id.isEmpty())
            continue;
        bool dup = false;
        for (const VideoInfo &q : m_queue) {
            if (q.id == v.id) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            for (const VideoInfo &f : fresh) {
                if (f.id == v.id) {
                    dup = true;
                    break;
                }
            }
        }
        if (!dup)
            fresh.append(v);
    }
    if (fresh.isEmpty())
        return;
    const int shift = fresh.size();
    QVector<VideoInfo> nextQueue;
    nextQueue.reserve(shift + m_queue.size());
    nextQueue += fresh;
    nextQueue += m_queue;
    m_queue = std::move(nextQueue);
    if (m_index >= 0)
        m_index += shift;
    if (!m_indexStartMs.isEmpty()) {
        QHash<int, qlonglong> shifted;
        for (auto it = m_indexStartMs.constBegin();
             it != m_indexStartMs.constEnd(); ++it) {
            shifted.insert(it.key() + shift, it.value());
        }
        m_indexStartMs = std::move(shifted);
    }
    emit queueChanged();
}

bool PlayerController::removeFromQueue(int index)
{
    if (index < 0 || index >= m_queue.size())
        return false;
    // The video being played is not removed: doing so would leave the queue
    // pointing at the next one while carrying the playback state of the one
    // that left, and "A continuación" would mark as playing one the user did
    // not choose.
    if (index == m_index)
        return false;

    m_queue.remove(index);
    // Everything behind the removed one shifts one index back, so the resume
    // position table must be reindexed: otherwise a "continue watching" would
    // start at another video's position.
    QHash<int, qlonglong> shifted;
    for (auto it = m_indexStartMs.constBegin();
         it != m_indexStartMs.constEnd(); ++it) {
        if (it.key() == index)
            continue; // the removed video
        shifted.insert(it.key() > index ? it.key() - 1 : it.key(), it.value());
    }
    m_indexStartMs = shifted;
    if (index < m_index)
        --m_index;
    emit queueChanged();
    return true;
}

void PlayerController::dropCurrentAndAdvance(const QString &channelId)
{
    if (m_index < 0 || m_index >= m_queue.size())
        return;
    const QString droppedId = m_queue.at(m_index).id;
    // Resume positions keyed by id: reindexing them by old index would point at
    // the wrong video after the removals.
    QHash<QString, qlonglong> startById;
    for (auto it = m_indexStartMs.constBegin(); it != m_indexStartMs.constEnd();
         ++it) {
        if (it.key() >= 0 && it.key() < m_queue.size())
            startById.insert(m_queue.at(it.key()).id, it.value());
    }
    QVector<VideoInfo> kept;
    kept.reserve(m_queue.size());
    int newIndex = -1;
    for (int i = 0; i < m_queue.size(); ++i) {
        const VideoInfo &v = m_queue.at(i);
        const bool drop = v.id == droppedId
                          || (!channelId.isEmpty() && v.channelId == channelId);
        if (drop)
            continue;
        // The first survivor AFTER the playing one is the new current; if there
        // is none, the last survivor is.
        if (newIndex < 0 && i > m_index)
            newIndex = kept.size();
        kept.append(v);
    }
    if (kept.isEmpty()) {
        stop();
        return;
    }
    if (newIndex < 0)
        newIndex = kept.size() - 1;
    // current() reads m_queue[m_index], so detach the index BEFORE swapping the
    // queue: playIndex() -> savePosition() would otherwise record an unrelated
    // video while the index still pointed into the old one.
    m_index = -1;
    m_queue = kept;
    m_indexStartMs.clear();
    for (int i = 0; i < kept.size(); ++i) {
        const qlonglong ms = startById.value(kept.at(i).id, 0);
        if (ms > 0)
            m_indexStartMs.insert(i, ms);
    }
    emit queueChanged();
    playIndex(newIndex);
}

// Plays a file that is already on the disk (a download). The resolver is
// NOT involved: there is nothing to resolve, and asking YouTube for a
// video that is already downloaded would be wrong (and it would fail when
// the video is not available any more).
void PlayerController::playLocalFile(const QString &path, const VideoInfo &info,
                                    qlonglong startPositionMs)
{
    if (path.isEmpty())
        return;
    savePosition();
    // The queue is the single item: the Player controls (next, previous,
    // the quality menu) work on it as usual.
    m_queue.clear();
    m_queue.append(info);
    m_index = 0;
    // A local file is not written to the history: the caller (the downloads
    // table) keeps its position.
    m_isLocalFile = true;
    m_shortsSession = false;
    m_shortsLoading = false;
    m_shortsPrevAvailable = false;
    m_indexStartMs.clear();
    if (startPositionMs > 0)
        m_indexStartMs.insert(0, startPositionMs);
    m_pendingStartMs = startPositionMs;
    m_reportedDuration = -1.0;
    m_seekBack = 0.0;
    m_errorMessage.clear();
    m_recoverAttempts = 0;
    m_lastRecoverMs = 0;
    // A local file is not a live stream and it cannot be recovered by
    // resolving again: there is nothing to re-resolve.
    m_streamCanBeLive = false;
    m_streamIsLive = false;
    setPhase(QStringLiteral("loading"));
    emit currentChanged();
    emit queueChanged();
    // The file is played by the engine as it is (mpv does loadfile with the
    // path; the FfmpegBackend opens it with the file protocol).
    m_player->playUrl(path, m_pendingStartMs / 1000.0);
}

void PlayerController::playIndex(int index)
{
    if (index < 0 || index >= m_queue.size())
        return;
    if (m_queue.at(index).isPlaylistEntry()) {
        next();
        return;
    }
    savePosition();
    m_index = index;
    m_isLocalFile = false;
    m_lastPrefetchedNextId.clear();
    m_firstFrameLogged = false;
    m_resolveTimer.start();
    m_reportedDuration = -1.0;
    m_seekBack = 0.0;
    m_errorMessage.clear();
    m_pendingStartMs = m_indexStartMs.value(index, 0);
    m_recoverAttempts = 0;
    m_lastRecoverMs = 0;
    // New stream: by default it can be a live stream until streamReady
    // arrives (the AV1 synthetic will bring it as false), and it is NOT a
    // declared live stream (the authoritative signal arrives with streamReady,
    // true only if the player response marked it as a current live broadcast).
    m_streamCanBeLive = true;
    m_streamIsLive = false;
    setPhase(QStringLiteral("loading"));
    emit currentChanged();

    const VideoInfo &v = m_queue[index];
    if (m_history && !v.id.isEmpty()) {
        m_history->add(v.id, m_pendingStartMs);
        // The new video's row was just written with the resume
        // position: the baseline for discarding redundant writes is
        // that one, not the previous video's.
        m_lastSavedId = v.id;
        m_lastSavedMs = m_pendingStartMs;
    }

    if (v.id.isEmpty()) {
        setPhase(QStringLiteral("error"));
        return;
    }
    startResolve(/*forceRefresh*/ false, /*allowConsumed*/ false);
}

void PlayerController::startResolve(bool forceRefresh, bool allowConsumed)
{
    if (!m_yt)
        return;
    disconnect(m_resolveConn);
    disconnect(m_resolveErrConn);
    const int gen = ++m_resolveGen;
    m_resolveConn = connect(m_yt, &Yt::streamReady, this,
                            [this, gen](const StreamInfo &s) {
                                if (gen == m_resolveGen)
                                    onStreamResolved(s);
                            });
    m_resolveErrConn = connect(m_yt, &Yt::resolveError, this,
                               [this, gen](const QString &message) {
                                   if (gen == m_resolveGen)
                                       resolveFailed(message);
                               });
    m_yt->resolveStream(m_queue[m_index].id, m_maxHeight, forceRefresh,
                        allowConsumed, m_queue[m_index].playerParams,
                        m_queue[m_index].reelWatchParams);
}

void PlayerController::onStreamResolved(const StreamInfo &stream)
{
    if (m_index < 0)
        return;
    if (stream.url.isEmpty()) {
        setPhase(QStringLiteral("error"));
        m_errorMessage = nt::tr("error.noStreamUrl");
        return;
    }
    if (m_resolveTimer.isValid()) {
        NT_DEBUG("E2E timing resolve=%lldms id=%s label=%s\n",
                 static_cast<long long>(m_resolveTimer.elapsed()),
                 m_queue.at(m_index).id.toUtf8().constData(),
                 stream.label.toUtf8().constData());
    }
    // The AV1 synthetic (built from a finite fMP4) is never a live
    // stream; the other streams can be.
    m_streamCanBeLive = stream.canBeLive;
    m_streamIsLive = stream.isLive;
    double from = m_seekBack;
    if (m_pendingStartMs > 0) {
        from = double(m_pendingStartMs) / 1000.0;
        m_pendingStartMs = 0;
    }
    // Consumed: the same index does not start again from that position on
    // future visits (e.g. previous() after finishing).
    m_indexStartMs.remove(m_index);
    // The audio language preference is applied right before loading the
    // source: without "alang" mpv would pick the track with DEFAULT=YES (the original)
    // even if the master comes reordered with the dub first.
    m_player->setAudioLanguage(m_yt->audioLanguage());
    // Direct playback (edge): the audio track is a separate stream that
    // mpv merges with --audio-file (exact duration + reliable seek, without the single-segment
    // HLS). Empty clears the option for the classic stream.
    m_player->setAudioFile(stream.audioUrl);
    NT_DEBUG("E2E playIndex=%d from=%.1f resumeMs=0 audioUrl=%d\n", m_index,
             from, int(!stream.audioUrl.isEmpty()));
    m_player->playUrl(stream.url, from);
    m_seekBack = 0.0;
    m_stableSince.start();
}

void PlayerController::resolveFailed(const QString &message)
{
    m_errorMessage = message;
    m_pendingStartMs = 0;
    m_indexStartMs.remove(m_index);
    NT_DEBUG("E2E resolveFailed msg=%s\n", message.toUtf8().constData());
    setPhase(QStringLiteral("error"));
}

void PlayerController::onPlayerState()
{
    const QString s = m_player->state();
    if (s == QLatin1String("playing")) {
        setPhase(QStringLiteral("playing"));
        if (m_seekBack > 2.0) {
            NT_DEBUG("E2E seekBack aplicado=%.1f\n", m_seekBack);
            m_player->seek(m_seekBack);
            m_seekBack = 0.0;
        }
    } else if (s == QLatin1String("ended")) {
        savePosition();
        if (!m_shortsSession)
            next();
        else
            setPhase(QStringLiteral("paused"));
        if (!hasNext() && !m_repeat)
            setPhase(QStringLiteral("paused"));
    } else if (s == QLatin1String("error")) {
        setPhase(QStringLiteral("error"));
    }
}

void PlayerController::onPlayerPosition()
{
    m_position = m_player->position();
    m_duration = m_player->duration();
    // UI cadence: the backends notify the position far more often than any of
    // the surfaces needs (measured ~15/s with mpv). Every emit refreshes two
    // clocks, the seek bar, the live detector and the mini bar, so they are
    // coalesced to kPositionUiMs. The state above is always up to date: only
    // the notification is coalesced.
    if (m_positionUiClock.isValid()
        && m_positionUiClock.elapsed() < kPositionUiMs)
        return;
    m_positionUiClock.restart();
    emit positionChanged(m_position, m_duration);
}

// The media duration really changed (the backend already has it). It is notified
// separately from positionChanged because the latter arrives ~1/s during playback and
// writing to the video cache on every tick would be useless DB work.
void PlayerController::onPlayerDuration()
{
    const double d = m_player->duration();
    if (d <= 0 || qAbs(d - m_reportedDuration) < 0.5)
        return;
    // Compared against the ALREADY NOTIFIED duration, not m_duration: the
    // position ticks also update it and could "consume" the notification
    // before the signal arrives (the video would go un-cached).
    m_reportedDuration = d;
    m_duration = d;
    emit durationChanged(d);
}

void PlayerController::onPlayerError(const QString &message)
{
    m_errorMessage = message;
    NT_DEBUG("E2E playerError msg=%s\n", message.toUtf8().constData());
    setPhase(QStringLiteral("error"));
}

void PlayerController::scheduleNextPrefetch()
{
    if (!m_prefetchTimer || m_isLocalFile || m_index < 0
        || m_phase != QLatin1String("playing"))
        return;
    int nextIdx = nextPlayableIndex(m_index + 1);
    if (nextIdx < 0 && m_repeat)
        nextIdx = nextPlayableIndex(0);
    if (nextIdx < 0 || nextIdx == m_index)
        return;
    if (m_shortsSession && !m_queue.at(nextIdx).isShort)
        return;
    const QString nextId = m_queue.at(nextIdx).id;
    if (nextId.size() != 11 || nextId == m_lastPrefetchedNextId)
        return;
    // Shorts are short and users swipe quickly: prefetch the next Short right
    // after playback starts instead of waiting 3.5 s.
    const int delayMs = m_shortsSession ? 400 : 3500;
    if (!m_prefetchTimer->isActive() || m_prefetchTimer->interval() != delayMs)
        m_prefetchTimer->start(delayMs);
}

void PlayerController::setPhase(const QString &phase)
{
    if (m_phase == phase)
        return;
    m_phase = phase;
    if (m_flushTimer) {
        if (phase == QLatin1String("playing"))
            m_flushTimer->start();
        else
            m_flushTimer->stop();
    }
    if (m_prefetchTimer) {
        if (phase == QLatin1String("playing"))
            scheduleNextPrefetch();
        else
            m_prefetchTimer->stop();
    }
    NT_DEBUG("E2E phase=%s\n", phase.toUtf8().constData());
    emit phaseChanged(m_phase);
}

VideoInfo PlayerController::current() const
{
    if (m_index >= 0 && m_index < m_queue.size())
        return m_queue.at(m_index);
    return VideoInfo();
}

void PlayerController::applyCurrentDetail(const VideoInfo &detail)
{
    if (m_index < 0 || m_index >= m_queue.size())
        return;
    VideoInfo &cur = m_queue[m_index];
    if (cur.id != detail.id)
        return;
    bool changed = false;
    if (cur.title.isEmpty() && !detail.title.isEmpty()) {
        cur.title = detail.title;
        changed = true;
    }
    if (cur.channel.isEmpty() && !detail.channel.isEmpty()) {
        cur.channel = detail.channel;
        changed = true;
    }
    if (cur.channelId.isEmpty() && !detail.channelId.isEmpty()) {
        cur.channelId = detail.channelId;
        changed = true;
    }
    if (cur.thumbnailUrl.isEmpty() && !detail.thumbnailUrl.isEmpty()) {
        cur.thumbnailUrl = detail.thumbnailUrl;
        changed = true;
    }
    if (cur.viewCount == 0 && detail.viewCount > 0) {
        cur.viewCount = detail.viewCount;
        changed = true;
    }
    // The detail's date (/next dateText) is applied too. It was missing: the
    // queue item stayed without a date even if the detail brought one, and its
    // "A continuación" row (and the page meta) came out without it.
    if (cur.publishedAt.isEmpty() && !detail.publishedAt.isEmpty()) {
        cur.publishedAt = detail.publishedAt;
        changed = true;
    }
    if (changed)
        emit metadataChanged();
}

// Overwrites the current item's title with the /next translation
// (only if the id matches). Also updates the snapshots if the item
// is stored in them, so the queue/overlay UI shows the translated
// title without rebuilding the list.
void PlayerController::renameCurrent(const QString &videoId,
                                     const QString &title)
{
    if (m_index < 0 || m_index >= m_queue.size())
        return;
    if (title.isEmpty())
        return;
    VideoInfo &cur = m_queue[m_index];
    if (cur.id != videoId || cur.title == title)
        return;
    cur.title = title;
    emit metadataChanged();
}

void PlayerController::next()
{
    const int n = nextPlayableIndex(m_index + 1);
    if (n >= 0) {
        playIndex(n);
        return;
    }
    if (shouldRequestShortsNext(m_shortsSession, m_shortsLoading,
                                hasNext())) {
        emit shortsNextRequested(current());
        return;
    }
    if (!m_repeat || m_queue.isEmpty())
        return;
    const int first = nextPlayableIndex(0);
    if (first >= 0)
        playIndex(first);
}

bool shortsSessionSelfTest()
{
    // "Siguiente" is requested ONLY inside a Shorts session that is still
    // loading and has no next item queued. Outside a session, while not
    // loading, or when the queue already has a next item, the request must
    // not go out: that is what keeps normal playback and the manual advance
    // from fighting each other.
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::printf("  SHORTS-SESSION %s: %s\n", cond ? "OK" : "FAIL", what);
        ok = ok && cond;
    };
    check(!shouldRequestShortsNext(false, true, false),
          "sin sesion Shorts no se pide Siguiente");
    check(!shouldRequestShortsNext(true, false, false),
          "sin carga pendiente no se pide Siguiente");
    check(!shouldRequestShortsNext(true, true, true),
          "con siguiente en cola no se pide Siguiente");
    check(shouldRequestShortsNext(true, true, false),
          "en sesion cargando y sin siguiente se pide Siguiente");

    // Shorts do not outlive their surface: no mini player and no OS media
    // session, unlike a normal video (models.h).
    check(!videoKeepsBackgroundSession(true),
          "un Short no pasa al mini player ni a la sesion multimedia");
    check(videoKeepsBackgroundSession(false),
          "un video normal conserva mini player y sesion multimedia");

    PlayerController pc(nullptr, nullptr, nullptr);
    VideoInfo s1;
    s1.id = QStringLiteral("SHORT_CUR_1");
    s1.isShort = true;
    VideoInfo s2;
    s2.id = QStringLiteral("SHORT_NXT_2");
    s2.isShort = true;
    pc.playQueue(QVector<VideoInfo>{s1, s2}, 0, 1500);
    pc.setShortsPrevAvailable(true);
    check(pc.shortsCanRequestPrev() && pc.previousAvailable(),
          "en indice 0 con prev disponible se habilita Anterior");
    QString prevReqId;
    QObject::connect(&pc, &PlayerController::shortsPrevRequested,
                     [&prevReqId](const VideoInfo &cur) { prevReqId = cur.id; });
    pc.previousTrack();
    check(prevReqId == QLatin1String("SHORT_CUR_1"),
          "previousTrack en indice 0 emite shortsPrevRequested");

    VideoInfo p1;
    p1.id = QStringLiteral("SHORT_PRV_1");
    p1.isShort = true;
    VideoInfo p2;
    p2.id = QStringLiteral("SHORT_PRV_2");
    p2.isShort = true;
    pc.prependVideos(QVector<VideoInfo>{p1, s1, p2, p1});
    check(pc.queue().size() == 4
              && pc.queue().at(0).id == QLatin1String("SHORT_PRV_1")
              && pc.queue().at(1).id == QLatin1String("SHORT_PRV_2")
              && pc.queue().at(2).id == QLatin1String("SHORT_CUR_1")
              && pc.index() == 2
              && pc.current().id == QLatin1String("SHORT_CUR_1")
              && pc.hasPrevious() && !pc.shortsCanRequestPrev(),
          "prependVideos antepone sin duplicar y desplaza el indice actual");
    pc.stop();
    check(!pc.shortsSession() && !pc.shortsCanRequestPrev(),
          "stop() limpia shortsPrevAvailable");

    // Leaving the Player page keeps the Shorts TAB feed (so returning resumes
    // the same Short) but releases a channel Short (no resume path, no mini
    // player) and never touches a normal video (mini player, as before).
    check(shortsKeepsFeedOnLeave(true, true, true),
          "salir de la pestana Shorts conserva el feed");
    check(!shortsKeepsFeedOnLeave(true, true, false),
          "sin sesion Shorts no hay nada que conservar");
    check(!shortsKeepsFeedOnLeave(true, false, true),
          "un Short de canal fuera del feed se libera al salir");
    check(!shortsKeepsFeedOnLeave(false, true, true),
          "en la propia pagina del reproductor no se toca el feed");

    // Feed memory filter: "No me interesa" wins by id, "Ocultar canal" by
    // channel; neither touches an unrelated Short.
    {
        const QSet<QString> notInterested{QStringLiteral("NI")};
        const QSet<QString> hiddenChannels{QStringLiteral("CH_HIDDEN")};
        check(shortsEntryHidden(QStringLiteral("NI"), QString(), notInterested,
                                hiddenChannels),
              "un Short marcado no me interesa se filtra");
        check(shortsEntryHidden(QStringLiteral("X"), QStringLiteral("CH_HIDDEN"),
                                notInterested, hiddenChannels),
              "un Short de un canal oculto se filtra");
        check(!shortsEntryHidden(QStringLiteral("X"), QStringLiteral("CH_OK"),
                                 notInterested, hiddenChannels),
              "un Short normal no se filtra");
    }

    // "No me interesa" removes the playing Short and advances to the next one;
    // "Ocultar canal" removes every queued Short of that channel as well, and
    // an emptied queue stops instead of leaving a dangling index.
    {
        PlayerController d(nullptr, nullptr, nullptr);
        VideoInfo a;
        a.id = QStringLiteral("A");
        a.isShort = true;
        a.channelId = QStringLiteral("CH9");
        VideoInfo b;
        b.id = QStringLiteral("B");
        b.isShort = true;
        b.channelId = QStringLiteral("CH2");
        VideoInfo c;
        c.id = QStringLiteral("C");
        c.isShort = true;
        c.channelId = QStringLiteral("CH1");
        VideoInfo e;
        e.id = QStringLiteral("E");
        e.isShort = true;
        e.channelId = QStringLiteral("CH3");
        d.playQueue(QVector<VideoInfo>{a, b, c, e}, 1);
        d.dropCurrentAndAdvance(QString());
        check(d.queue().size() == 3 && d.current().id == QLatin1String("C"),
              "no me interesa quita el Short actual y avanza al siguiente");
        d.dropCurrentAndAdvance(QStringLiteral("CH1"));
        check(d.queue().size() == 2 && d.current().id == QLatin1String("E"),
              "ocultar canal quita todos los Shorts del canal y avanza");
        d.playQueue(QVector<VideoInfo>{c}, 0);
        d.dropCurrentAndAdvance(QString());
        check(d.queue().isEmpty() && !d.isActive(),
              "quitar el unico Short de la cola detiene el reproductor");
    }

    std::printf("SHORTS-SESSION SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

int PlayerController::nextPlayableIndex(int from) const
{
    for (int i = qMax(0, from); i < m_queue.size(); ++i) {
        if (!m_queue.at(i).isPlaylistEntry())
            return i;
    }
    return -1;
}

int PlayerController::prevPlayableIndex(int from) const
{
    for (int i = qMin(from, m_queue.size() - 1); i >= 0; --i) {
        if (!m_queue.at(i).isPlaylistEntry())
            return i;
    }
    return -1;
}

bool PlayerController::hasNext() const
{
    return m_index >= 0 && nextPlayableIndex(m_index + 1) >= 0;
}

bool PlayerController::hasPrevious() const
{
    return m_index > 0 && prevPlayableIndex(m_index - 1) >= 0;
}

void PlayerController::previous()
{
    // YouTube behavior: if the current video is already ahead (past the
    // threshold), "Anterior" restarts the current video; only if it is at the
    // beginning does it jump to the previous video in the queue.
    if (m_position > kPrevRestartThreshold) {
        seek(0.0);
        return;
    }
    previousTrack();
}

void PlayerController::previousTrack()
{
    const int p = prevPlayableIndex(m_index - 1);
    if (p >= 0) {
        playIndex(p);
        return;
    }
    if (shortsCanRequestPrev())
        emit shortsPrevRequested(current());
}

// Shuffle: randomly reorders ONLY the queue ahead of the video being
// played; the current one does not move (like YouTube). Fisher-Yates with
// QRandomGenerator::global. Resume positions are keyed by INDEX and the
// reordering invalidates those of the indices that move, so all are
// discarded except the current one (which stays where it was). Re-enabling the mode
// shuffles whatever remains.
void PlayerController::setShuffle(bool on)
{
    if (m_shuffle == on)
        return;
    m_shuffle = on;
    const int tail = (m_index >= 0) ? m_queue.size() - (m_index + 1) : 0;
    if (!on || tail <= 1)
        return;
    QVector<VideoInfo> cola = m_queue.mid(m_index + 1);
    for (int i = cola.size() - 1; i > 0; --i) {
        const int j = QRandomGenerator::global()->bounded(i + 1);
        if (j != i)
            cola.swapItemsAt(i, j);
    }
    for (int i = m_index + 1; i < m_queue.size(); ++i)
        m_queue[i] = cola.at(i - m_index - 1);
    for (auto it = m_indexStartMs.begin(); it != m_indexStartMs.end();) {
        if (it.key() != m_index)
            it = m_indexStartMs.erase(it);
        else
            ++it;
    }
    emit queueChanged();
    emit playbackModesChanged(m_shuffle, m_repeat);
}

void PlayerController::setRepeat(bool on)
{
    if (m_repeat == on)
        return;
    m_repeat = on;
    NT_DEBUG("E2E repeat=%d\n", m_repeat ? 1 : 0);
    emit playbackModesChanged(m_shuffle, m_repeat);
}

void PlayerController::savePosition()
{
    const VideoInfo cur = current();
    const bool active = m_phase == QLatin1String("playing")
                        || m_phase == QLatin1String("paused");
    // A LOCAL file (a download) does not go to the history: that is about
    // YouTube videos, and the downloads table keeps its own position.
    if (!m_history || !active || cur.id.isEmpty() || m_isLocalFile)
        return;
    const qlonglong posMs = qRound(m_position * 1000.0);
    // Discards the write if it is the SAME video and the position barely
    // moved (flush with the video paused, or identical position). With the
    // short interval (20 s) this is what keeps the cost at one INSERT
    // per 2 s of real playback.
    if (cur.id == m_lastSavedId
        && qAbs(posMs - m_lastSavedMs) < kPositionFlushMinDeltaMs)
        return;
    m_lastSavedId = cur.id;
    m_lastSavedMs = posMs;
    m_history->add(cur.id, posMs);
}

void PlayerController::playPause()
{
    if (m_index < 0)
        return;
    if (m_phase == QLatin1String("playing")) {
        m_player->setPaused(true);
        setPhase(QStringLiteral("paused"));
        savePosition();
    } else {
        m_player->setPaused(false);
        m_seekBack = m_position;
        setPhase(QStringLiteral("playing"));
    }
}

void PlayerController::toggleMute()
{
    m_muted = !m_muted;
    m_player->setVolume(m_muted ? 0.0 : m_volume);
    emit volumeChanged();
}

void PlayerController::setMuted(bool muted)
{
    m_muted = muted;
    m_player->setVolume(muted ? 0.0 : m_volume);
    emit volumeChanged();
}

void PlayerController::setVolume(double volume)
{
    m_volume = qBound(0.0, volume, double(m_volumeMax));
    if (m_volume > 0.0)
        m_muted = false;
    const int muted = m_muted ? 1 : 0;
    m_player->setProperty("volume_muted", muted);
    m_player->setVolume(m_volume);
    emit volumeChanged();
}

void PlayerController::setVolumeMax(double maxPercent)
{
    m_volumeMax = qBound(100, int(qRound(maxPercent)), 200);
    // The current volume may sit above the new cap: clamp it.
    if (m_volume > double(m_volumeMax))
        m_volume = double(m_volumeMax);
    m_player->setVolumeMax(double(m_volumeMax));
    m_player->setVolume(m_volume);
    emit volumeChanged();
}

void PlayerController::seek(double seconds)
{
    m_player->seek(seconds);
}

void PlayerController::switchQuality()
{
    if (m_index < 0 || m_isLocalFile)
        return;
    const double target = m_position;
    savePosition();
    m_seekBack = target;
    m_firstFrameLogged = false;
    m_resolveTimer.start();
    NT_DEBUG("E2E switchQuality target=%.1f seekBack=%.1f\n", target,
             m_seekBack);
    m_player->stop();
    setPhase(QStringLiteral("loading"));
    startResolve(/*forceRefresh*/ false, /*allowConsumed*/ true);
}

void PlayerController::reloadCurrent()
{
    if (m_index < 0)
        return;
    const double target = m_position;
    savePosition();
    m_seekBack = target;
    m_firstFrameLogged = false;
    m_resolveTimer.start();
    NT_DEBUG("E2E reloadCurrent target=%.1f seekBack=%.1f\n", target, m_seekBack);
    m_player->stop();
    setPhase(QStringLiteral("loading"));
    startResolve(/*forceRefresh*/ true, /*allowConsumed*/ false);
}

void PlayerController::onStreamStalled()
{
    if (m_index < 0)
        return;
    // A stall with playback stabilized long enough does not count
    // against the attempt limit (normal case: URL budget drained
    // after a long stretch).
    if (m_stableSince.isValid() && m_stableSince.elapsed() > kRecoverBudgetResetMs)
        m_recoverAttempts = 0;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Rapid relapse (<8s since the last attempt): the local micro-seek was
    // not enough -> symptom of real network trouble (URL expired/cut/gated session). Here
    // the budget IS spent and it re-resolves with fresh URLs via
    // reloadCurrent(); it only gives up when the budget is exhausted.
    const bool rapidRelapse = m_lastRecoverMs > 0
                              && now - m_lastRecoverMs < 8000;
    if (rapidRelapse) {
        if (m_recoverAttempts >= 3) {
            // Budget exhausted: give up. The app restarts with the last
            // video (MainWindow listens for it) because restarting gets out of
            // the gated session.
            setPhase(QStringLiteral("error"));
            m_errorMessage = nt::tr("error.recoveryFailed");
            emit recoveryExhausted();
            return;
        }
        ++m_recoverAttempts;
        m_lastRecoverMs = now;
        // Relapse with gated-session symptoms: rotate the session (new
        // visitorData) before re-resolving, or the re-resolution inside the
        // same session fails again (the gate is per session, not per URL).
        m_yt->rotateStreamSession();
        NT_DEBUG("E2E streamStalled -> reloadCurrent intento=%d pos=%.1f\n",
                 m_recoverAttempts, m_player->position());
        reloadCurrent();
        return;
    }
    // First stall detected: mpv's audio buffer ran dry but the video
    // keeps going (HW); as the user verified, a micro-seek to the current
    // position revives the track instantly without re-resolving the network (reloadCurrent() would have
    // taken 8-25s re-downloading URLs). It is local and cheap: it does not count against the
    // network attempt budget. mpv can emit streamStalled repeatedly
    // while the demuxer re-primes; if it relapses before 8s the previous branch
    // decides it is real network trouble and re-resolves spending budget.
    m_lastRecoverMs = now;
    NT_DEBUG("E2E streamStalled -> micro-seek local pos=%.1f\n",
             m_player->position());
    m_player->seek(m_player->position());
    return;
}

// Playback interruption (premature EOF from a gated URL session with 403, or
// an external audio track that never opened): unlike the stall
// (local micro-seek, cheap), here the stream is already finished or running without audio, so
// the recovery is to rotate the session (the gate is per session, not per URL) and
// re-resolve with fresh URLs in a NEW session, resuming at the current
// position. Bounded by the same attempt budget.
void PlayerController::onStreamInterrupted()
{
    if (m_index < 0)
        return;
    // Stable playback long enough: resets the attempt
    // counter (a one-off interruption every many seconds must not
    // drain the budget accumulated from earlier cuts). 5 min, NOT 60 s:
    // the gated session dies at ~60 s and with 60 s the restart wiped the
    // budget right before each death → endless reload loop.
    if (m_stableSince.isValid() && m_stableSince.elapsed() > kRecoverBudgetResetMs)
        m_recoverAttempts = 0;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Rapid relapse (<8s since the last attempt) or budget exhausted:
    // the session is still gated -> give up (MainWindow listens for the signal and
    // restarts the app with the last video: restarting gets out of the session).
    if (m_recoverAttempts >= 3 || (m_lastRecoverMs > 0
                                   && now - m_lastRecoverMs < 8000)) {
        setPhase(QStringLiteral("error"));
        m_errorMessage = nt::tr("error.recoveryFailed");
        emit recoveryExhausted();
        return;
    }
    m_lastRecoverMs = now;
    ++m_recoverAttempts;
    // Rotate the session BEFORE re-resolving: with the new visitorData the
    // re-resolution leaves the gated session (if the new session does not
    // breathe either, the budget is exhausted in ≤3 attempts and the error is shown).
    m_yt->rotateStreamSession();
    NT_DEBUG("E2E streamInterrupted -> reloadCurrent intento=%d pos=%.1f\n",
             m_recoverAttempts, m_player->position());
    reloadCurrent();
}

void PlayerController::stop()
{
    savePosition();
    if (m_prefetchTimer)
        m_prefetchTimer->stop();
    m_lastPrefetchedNextId.clear();
    if (m_yt)
        m_yt->stopActiveStreams();
    if (m_player)
        m_player->stop();
    m_index = -1;
    m_queue.clear();
    m_shortsSession = false;
    m_shortsLoading = false;
    m_shortsPrevAvailable = false;
    m_seekBack = 0.0;
    setPhase(QStringLiteral("stopped"));
    emit currentChanged();
    emit queueChanged();
}
