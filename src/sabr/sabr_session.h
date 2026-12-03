#pragma once

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QString>
#include <QVector>

#include <functional>

#include "../models.h"
#include "sabr_cache.h"
#include "ump_parser.h"

class QSslSocket;
class QTimer;

namespace sabr {

struct SabrConfig
{
    QString videoId;
    QString serverAbrStreamingUrl;
    QByteArray ustreamerConfig;
    QString visitorData;
    QString hl = QStringLiteral("en");
    QString gl = QStringLiteral("US");
    int clientName = 101;
    QString clientVersion = QStringLiteral("1.02");
    QString userAgent;
    QString deviceMake;
    QString deviceModel;
    QString osName;
    QString osVersion;
    int androidSdkVersion = 0;

    int videoItag = 0;
    quint64 videoLmt = 0;
    QString videoXtags;
    int videoWidth = 0;
    int videoHeight = 0;
    int videoBitrate = 0;
    QString videoCodecs;

    int audioItag = 0;
    quint64 audioLmt = 0;
    QString audioXtags;
    int audioBitrate = 0;
    QString audioCodecs;

    int durationSeconds = 0;
};

struct ConsumedRange
{
    int startSeq = 0;
    int endSeq = 0;
    qint64 startTimeMs = 0;
    qint64 durationMs = 0;
};

struct TrackState
{
    int itag = 0;
    quint64 lmt = 0;
    QString xtags;
    bool initialized = false;
    int totalSegments = 0;
    qint64 endTimeMs = 0;
    qint64 indexStart = -1;
    qint64 indexEnd = -1;
    QByteArray initSegment;
    QVector<Av1Fragment> sidxFragments;
    QVector<qint64> segStartMs;
    QVector<qint64> segDurMs;
    QHash<int, QByteArray> segments;
    QVector<ConsumedRange> consumedRanges;
    int lastRequestedSeq = 1;
};

class SabrSession : public QObject
{
    Q_OBJECT

public:
    using SegmentCallback = std::function<void(bool ok, const QByteArray &data)>;

    explicit SabrSession(const SabrConfig &config, QObject *parent = nullptr);
    ~SabrSession() override;

    void start();
    void stop();
    void setPrefetchOnly(bool on) { m_prefetchOnly = on; }

    bool isReady() const { return m_readyEmitted; }
    bool hasFailed() const { return m_failed; }
    QString videoId() const { return m_config.videoId; }
    int videoHeight() const { return m_config.videoHeight; }
    const SabrConfig &config() const { return m_config; }

    QByteArray masterPlaylist() const { return m_masterPlaylist; }
    QByteArray videoPlaylist() const { return m_videoPlaylist; }
    QByteArray audioPlaylist() const { return m_audioPlaylist; }
    QByteArray videoInitSegment() const { return m_video.initSegment; }
    QByteArray audioInitSegment() const { return m_audio.initSegment; }

    void requestSegment(bool isVideo, int seq, SegmentCallback cb);

    // Pure helpers exposed for offline selftests.
    QByteArray buildAbrRequestPayload() const;
    static QByteArray decodeBase64Url(const QString &b64);

signals:
    void ready();
    void failed(const QString &reason);

private:
    struct PartialSegment
    {
        int itag = 0;
        bool isInit = false;
        int seq = 0;
        qint64 startMs = -1;
        qint64 durMs = -1;
        QByteArray data;
    };

    struct Waiter
    {
        bool isVideo = true;
        int seq = 0;
        SegmentCallback cb;
    };

    void pump();
    void sendAbrRequest();
    void onSocketEncrypted(const QSslSocket *current);
    void onSocketReadyRead(const QSslSocket *current);
    void onSocketDisconnected(const QSslSocket *current);
    void onSocketError(const QSslSocket *current);
    void finishHttpResponse(bool canKeepAlive);
    void resetSocket();
    void handleUmpPart(quint32 partId, const char *data, int size);
    void handleMediaHeader(const char *data, int size);
    void handleMedia(const char *data, int size);
    void handleMediaEnd(const char *data, int size);
    void handleFormatInitMeta(const char *data, int size);
    void handleNextRequestPolicy(const char *data, int size);
    void handleSabrRedirect(const char *data, int size);
    void handleSabrError(const char *data, int size);
    void handleStreamProtectionStatus(const char *data, int size);
    void handleSabrContextUpdate(const char *data, int size);
    void handleSabrContextSendingPolicy(const char *data, int size);

    void finalizeTrackTiming(TrackState &track);
    void recordConsumedSegment(TrackState &track, int seq, qint64 startMs,
                               qint64 durMs);
    qint64 segmentStartMs(const TrackState &track, int seq) const;
    qint64 contiguousEndMs(const TrackState &track, qint64 fromMs) const;
    void evictDistantSegments();
    void maybeBuildPlaylistsAndEmitReady();
    void fulfillWaiters();
    void failSession(const QString &reason);

    SabrConfig m_config;
    TrackState m_video;
    TrackState m_audio;

    QByteArray m_masterPlaylist;
    QByteArray m_videoPlaylist;
    QByteArray m_audioPlaylist;

    QByteArray m_playbackCookie;
    QHash<qint32, QByteArray> m_sabrContexts;
    QSet<qint32> m_sabrContextsToSend;
    int m_targetAudioReadaheadMs = 15000;
    int m_targetVideoReadaheadMs = 15000;

    qint64 m_playerTimeMs = 0;
    int m_requestNumber = 0;
    int m_emptyStreak = 0;
    int m_emptyReadaheadStreak = 0;
    int m_newSegmentsInReq = 0;
    bool m_redirected = false;
    bool m_readyEmitted = false;
    bool m_failed = false;
    bool m_stopped = false;
    bool m_prefetchOnly = false;

    QHash<quint32, PartialSegment> m_partialSegments;
    QVector<Waiter> m_waiters;

    // Streaming HTTP/1.1 IPv4 keep-alive transport for UMP responses.
    QSslSocket *m_socket = nullptr;
    QTimer *m_timeout = nullptr;
    QByteArray m_keepAliveHost;
    QByteArray m_reqHost;
    QByteArray m_reqPath;
    QByteArray m_reqBody;
    QByteArray m_httpBuf;
    int m_httpHeaderSize = -1;
    int m_httpStatus = 0;
    bool m_httpChunked = false;
    qint64 m_httpContentLength = -1;
    qint64 m_httpBodyRead = 0;
    int m_chunkPos = 0;
    int m_chunkRemaining = -1;
    bool m_chunkDone = false;
    bool m_inFlight = false;
    bool m_reusedSocket = false;
    UmpStreamParser m_ump;
    SabrMediaCache m_diskCache;
    friend bool sabrProtoSelfTest();
};

} // namespace sabr
