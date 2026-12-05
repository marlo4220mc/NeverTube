#include "sabr_session.h"

#include <QDateTime>
#include <QHostAddress>
#include <QHostInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QPointer>
#include <QSslSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QtMath>

#include <algorithm>
#include <utility>

#include "../debug.h"
#include "../stall_watchdog.h"
#include "../yt_innertube.h"
#include "proto_wire.h"

namespace sabr {

namespace {

constexpr int kSabrTimeoutMs = 15000;
constexpr qint64 kMaxCachedMediaBytes = 48 * 1024 * 1024;
constexpr qint64 kDnsTtlMs = 300000;

struct SabrDnsEntry
{
    QHostAddress ipv4;
    qint64 expiresAtMs = 0;
};

QMutex &sabrDnsMutex()
{
    static QMutex mtx;
    return mtx;
}

QHash<QByteArray, SabrDnsEntry> &sabrDnsMap()
{
    static QHash<QByteArray, SabrDnsEntry> map;
    return map;
}

bool lookupSabrIpv4(const QByteArray &host, QHostAddress *out)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QMutexLocker lock(&sabrDnsMutex());
    const auto it = sabrDnsMap().constFind(host);
    if (it == sabrDnsMap().constEnd() || now >= it->expiresAtMs)
        return false;
    if (out)
        *out = it->ipv4;
    return true;
}

void storeSabrIpv4(const QByteArray &host, const QHostAddress &addr)
{
    if (host.isEmpty() || addr.isNull())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QMutexLocker lock(&sabrDnsMutex());
    sabrDnsMap().insert(host, SabrDnsEntry{addr, now + kDnsTtlMs});
}

QByteArray encodeFormatId(int itag, quint64 lmt, const QString &xtags)
{
    ProtoWriter w;
    w.writeInt32(1, itag);
    if (lmt > 0)
        w.writeUInt64(2, lmt);
    if (!xtags.isEmpty())
        w.writeString(3, xtags);
    return w.take();
}

void parseFormatId(const QByteArray &bytes, int *itagOut, quint64 *lmtOut,
                   QString *xtagsOut)
{
    ProtoReader r(bytes);
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::Varint) {
            qint32 v = 0;
            if (r.readInt32(&v) && itagOut)
                *itagOut = v;
        } else if (field == 2 && wt == WireType::Varint) {
            quint64 v = 0;
            if (r.readUInt64(&v) && lmtOut)
                *lmtOut = v;
        } else if (field == 3 && wt == WireType::LengthDelimited) {
            QString s;
            if (r.readString(&s) && xtagsOut)
                *xtagsOut = s;
        } else {
            r.skipField(wt);
        }
    }
}

void parseRange(const QByteArray &bytes, qint64 *startOut, qint64 *endOut)
{
    ProtoReader r(bytes);
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::Varint) {
            qint64 v = 0;
            if (r.readInt64(&v) && startOut)
                *startOut = v;
        } else if (field == 2 && wt == WireType::Varint) {
            qint64 v = 0;
            if (r.readInt64(&v) && endOut)
                *endOut = v;
        } else {
            r.skipField(wt);
        }
    }
}

void parseTimeRange(const QByteArray &bytes, qint64 *startMsOut,
                    qint64 *durMsOut)
{
    qint64 startTicks = -1;
    qint64 durTicks = -1;
    qint32 timescale = 0;
    ProtoReader r(bytes);
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::Varint)
            r.readInt64(&startTicks);
        else if (field == 2 && wt == WireType::Varint)
            r.readInt64(&durTicks);
        else if (field == 3 && wt == WireType::Varint)
            r.readInt32(&timescale);
        else
            r.skipField(wt);
    }
    if (timescale > 0) {
        if (startTicks >= 0 && startMsOut)
            *startMsOut = (startTicks * 1000) / timescale;
        if (durTicks >= 0 && durMsOut)
            *durMsOut = (durTicks * 1000) / timescale;
    }
}

QString extractCodecsAttr(const QString &mimeType)
{
    const int pos = mimeType.indexOf(QLatin1String("codecs=\""));
    if (pos < 0)
        return QString();
    const int start = pos + 8;
    const int end = mimeType.indexOf(QLatin1Char('"'), start);
    return end > start ? mimeType.mid(start, end - start) : QString();
}

void rebuildConsumedRanges(TrackState &track)
{
    track.consumedRanges.clear();
    if (track.segments.isEmpty())
        return;
    QList<int> seqs = track.segments.keys();
    std::sort(seqs.begin(), seqs.end());

    ConsumedRange cur;
    bool have = false;
    for (int seq : seqs) {
        const qint64 sMs =
            (seq >= 1 && seq < track.segStartMs.size()) ? track.segStartMs[seq] : 0;
        const qint64 dMs =
            (seq >= 1 && seq < track.segDurMs.size()) ? track.segDurMs[seq] : 0;
        if (!have) {
            cur = ConsumedRange{seq, seq, sMs, dMs};
            have = true;
        } else if (seq == cur.endSeq + 1) {
            cur.endSeq = seq;
            cur.durationMs += dMs;
        } else {
            track.consumedRanges.append(cur);
            cur = ConsumedRange{seq, seq, sMs, dMs};
        }
    }
    if (have)
        track.consumedRanges.append(cur);
}

} // namespace

QByteArray SabrSession::decodeBase64Url(const QString &b64)
{
    QByteArray raw = b64.trimmed().toLatin1();
    raw.replace('-', '+');
    raw.replace('_', '/');
    while (raw.size() % 4 != 0)
        raw.append('=');
    return QByteArray::fromBase64(raw);
}

SabrSession::SabrSession(const SabrConfig &config, QObject *parent)
    : QObject(parent)
    , m_config(config)
    , m_timeout(new QTimer(this))
{
    m_video.itag = config.videoItag;
    m_video.lmt = config.videoLmt;
    m_video.xtags = config.videoXtags;

    m_audio.itag = config.audioItag;
    m_audio.lmt = config.audioLmt;
    m_audio.xtags = config.audioXtags;

    m_timeout->setSingleShot(true);
    m_timeout->setInterval(kSabrTimeoutMs);
    connect(m_timeout, &QTimer::timeout, this, [this]() {
        if (!m_inFlight)
            return;
        resetSocket();
        failSession(QStringLiteral("sabr timeout"));
    });
}

SabrSession::~SabrSession()
{
    stop();
}

void SabrSession::start()
{
    if (m_stopped || m_failed || m_inFlight)
        return;
    if (m_config.serverAbrStreamingUrl.isEmpty()
        || m_config.ustreamerConfig.isEmpty() || m_video.itag <= 0
        || m_audio.itag <= 0) {
        failSession(QStringLiteral("sabr config incomplete"));
        return;
    }
    NT_DEBUG("E2E sabr start id=%s v=%d a=%d\n",
             m_config.videoId.toUtf8().constData(), m_video.itag, m_audio.itag);
    sendAbrRequest();
}

void SabrSession::stop()
{
    m_stopped = true;
    m_timeout->stop();
    resetSocket();
    const auto waiters = std::move(m_waiters);
    m_waiters.clear();
    for (const Waiter &w : waiters) {
        if (w.cb)
            w.cb(false, QByteArray());
    }
}

void SabrSession::requestSegment(bool isVideo, int seq, SegmentCallback cb)
{
    nt::GuiPhaseScope phase("sabr::requestSegment");
    if (m_stopped || m_failed || seq <= 0) {
        if (cb)
            cb(false, QByteArray());
        return;
    }
    m_prefetchOnly = false;
    TrackState &track = isVideo ? m_video : m_audio;
    track.lastRequestedSeq = seq;
    const auto it = track.segments.constFind(seq);
    if (it != track.segments.constEnd()) {
        if (cb)
            cb(true, it.value());
        pump();
        return;
    }
    const QByteArray diskData =
        m_diskCache.get(m_config.videoId, track.itag, track.lmt, seq);
    if (!diskData.isEmpty()) {
        track.segments.insert(seq, diskData);
        recordConsumedSegment(track, seq, -1, -1);
        evictDistantSegments();
        if (cb)
            cb(true, diskData);
        pump();
        return;
    }
    m_emptyReadaheadStreak = 0;
    m_waiters.append(Waiter{isVideo, seq, std::move(cb)});
    pump();
}

QByteArray SabrSession::buildAbrRequestPayload() const
{
    ProtoWriter cabr;
    cabr.writeInt64(28, m_playerTimeMs);
    cabr.writeInt32(40, 0); // audio + video
    cabr.writeBool(46, true);
    cabr.writeBool(76, true);

    ProtoWriter ci;
    if (!m_config.hl.isEmpty())
        ci.writeString(1, m_config.hl);
    if (!m_config.gl.isEmpty())
        ci.writeString(2, m_config.gl);
    if (!m_config.deviceMake.isEmpty())
        ci.writeString(12, m_config.deviceMake);
    if (!m_config.deviceModel.isEmpty())
        ci.writeString(13, m_config.deviceModel);
    if (!m_config.visitorData.isEmpty())
        ci.writeString(14, m_config.visitorData);
    if (!m_config.userAgent.isEmpty())
        ci.writeString(15, m_config.userAgent);
    ci.writeInt32(16, m_config.clientName);
    if (!m_config.clientVersion.isEmpty())
        ci.writeString(17, m_config.clientVersion);
    if (!m_config.osName.isEmpty())
        ci.writeString(18, m_config.osName);
    if (!m_config.osVersion.isEmpty())
        ci.writeString(19, m_config.osVersion);
    if (m_config.androidSdkVersion > 0)
        ci.writeInt32(64, m_config.androidSdkVersion);

    ProtoWriter sc;
    sc.writeMessage(1, ci.take());
    if (!m_playbackCookie.isEmpty())
        sc.writeBytes(3, m_playbackCookie);
    for (qint32 ctxType : m_sabrContextsToSend) {
        const auto it = m_sabrContexts.constFind(ctxType);
        if (it != m_sabrContexts.constEnd()) {
            ProtoWriter ctx;
            ctx.writeInt32(1, ctxType);
            ctx.writeBytes(2, it.value());
            sc.writeMessage(5, ctx.take());
        } else {
            sc.writeInt32(6, ctxType);
        }
    }

    ProtoWriter req;
    req.writeMessage(1, cabr.take());
    if (m_audio.initialized)
        req.writeMessage(2, encodeFormatId(m_audio.itag, m_audio.lmt,
                                           m_audio.xtags));
    if (m_video.initialized)
        req.writeMessage(2, encodeFormatId(m_video.itag, m_video.lmt,
                                           m_video.xtags));

    auto writeBuffered = [&req](const TrackState &t) {
        const QByteArray fid = encodeFormatId(t.itag, t.lmt, t.xtags);
        for (const ConsumedRange &cr : t.consumedRanges) {
            ProtoWriter tr;
            tr.writeInt64(1, cr.startTimeMs);
            tr.writeInt64(2, cr.durationMs);
            tr.writeInt32(3, 1000);

            ProtoWriter br;
            br.writeMessage(1, fid);
            br.writeInt64(2, cr.startTimeMs);
            br.writeInt64(3, cr.durationMs);
            br.writeInt32(4, cr.startSeq);
            br.writeInt32(5, cr.endSeq);
            br.writeMessage(6, tr.take());
            req.writeMessage(3, br.take());
        }
    };
    writeBuffered(m_audio);
    writeBuffered(m_video);

    req.writeInt64(4, m_playerTimeMs);
    req.writeBytes(5, m_config.ustreamerConfig);
    req.writeMessage(16, encodeFormatId(m_audio.itag, m_audio.lmt,
                                        m_audio.xtags));
    req.writeMessage(17, encodeFormatId(m_video.itag, m_video.lmt,
                                        m_video.xtags));
    req.writeMessage(19, sc.take());
    return req.take();
}

void SabrSession::pump()
{
    nt::GuiPhaseScope phase("sabr::pump");
    if (m_inFlight || m_failed || m_stopped)
        return;

    if (!m_waiters.isEmpty()) {
        // Pick the earliest missing waiter by start time.
        qint64 bestStart = -1;
        for (const Waiter &w : m_waiters) {
            const TrackState &t = w.isVideo ? m_video : m_audio;
            const qint64 s = segmentStartMs(t, w.seq);
            if (bestStart < 0 || s < bestStart)
                bestStart = s;
        }
        const qint64 vEnd = contiguousEndMs(m_video, m_playerTimeMs);
        const qint64 aEnd = contiguousEndMs(m_audio, m_playerTimeMs);
        const qint64 minEnd = qMin(vEnd, aEnd);
        if (bestStart >= m_playerTimeMs && bestStart <= minEnd + 15000
            && minEnd > m_playerTimeMs)
            m_playerTimeMs = minEnd;
        else
            m_playerTimeMs = qMax<qint64>(0, bestStart);
        sendAbrRequest();
        return;
    }

    if (!m_readyEmitted || m_prefetchOnly || m_emptyReadaheadStreak >= 2)
        return;
    if (m_video.totalSegments > 0 && m_audio.totalSegments > 0
        && m_video.segments.size() >= m_video.totalSegments
        && m_audio.segments.size() >= m_audio.totalSegments)
        return;

    const qint64 playheadMs = qMax(
        segmentStartMs(m_video, m_video.lastRequestedSeq),
        segmentStartMs(m_audio, m_audio.lastRequestedSeq));
    const qint64 vEnd = contiguousEndMs(m_video, playheadMs);
    const qint64 aEnd = contiguousEndMs(m_audio, playheadMs);
    const qint64 minEnd = qMin(vEnd, aEnd);
    const qint64 maxEnd = qMin(
        m_video.endTimeMs > 0 ? m_video.endTimeMs
                              : qint64(m_config.durationSeconds) * 1000,
        m_audio.endTimeMs > 0 ? m_audio.endTimeMs
                              : qint64(m_config.durationSeconds) * 1000);
    const qint64 targetAhead = qBound(
        8000, qMin(m_targetAudioReadaheadMs, m_targetVideoReadaheadMs), 20000);
    if (maxEnd > 0 && minEnd < maxEnd && (minEnd - playheadMs) < targetAhead) {
        m_playerTimeMs = minEnd;
        sendAbrRequest();
    }
}

void SabrSession::sendAbrRequest()
{
    if (m_inFlight || m_failed || m_stopped)
        return;
    nt::GuiPhaseScope phase("sabr::sendAbrRequest");

    QUrl url(m_config.serverAbrStreamingUrl);
    if (!url.isValid() || url.scheme() != QLatin1String("https")) {
        failSession(QStringLiteral("invalid sabr url"));
        return;
    }
    QUrlQuery q(url);
    q.removeAllQueryItems(QStringLiteral("rn"));
    q.addQueryItem(QStringLiteral("rn"), QString::number(++m_requestNumber));
    url.setQuery(q);

    m_reqHost = url.host().toUtf8();
    QString path = url.path(QUrl::FullyEncoded);
    if (url.hasQuery())
        path += QLatin1Char('?') + url.query(QUrl::FullyEncoded);
    m_reqPath = path.toUtf8();
    m_reqBody = buildAbrRequestPayload();

    m_inFlight = true;
    m_newSegmentsInReq = 0;
    m_redirected = false;
    m_partialSegments.clear();
    m_ump.reset();
    m_httpBuf.clear();
    m_httpHeaderSize = -1;
    m_httpStatus = 0;
    m_httpChunked = false;
    m_httpContentLength = -1;
    m_httpBodyRead = 0;
    m_chunkPos = 0;
    m_chunkRemaining = -1;
    m_chunkDone = false;
    m_timeout->start();

    if (m_socket && m_socket->state() == QAbstractSocket::ConnectedState
        && m_socket->isEncrypted() && m_keepAliveHost == m_reqHost) {
        m_reusedSocket = true;
        onSocketEncrypted(m_socket);
        return;
    }

    m_reusedSocket = false;
    resetSocket();
    m_socket = new QSslSocket(this);
    const QSslSocket *current = m_socket;
    connect(m_socket, &QSslSocket::encrypted, this,
            [this, current]() { onSocketEncrypted(current); });
    connect(m_socket,
            QOverload<QAbstractSocket::SocketError>::of(
                &QAbstractSocket::errorOccurred),
            this, [this, current](QAbstractSocket::SocketError) {
                onSocketError(current);
            });
    connect(m_socket, &QIODevice::readyRead, this,
            [this, current]() { onSocketReadyRead(current); });
    connect(m_socket, &QAbstractSocket::disconnected, this,
            [this, current]() { onSocketDisconnected(current); });

    QHostAddress cachedIp;
    if (lookupSabrIpv4(m_reqHost, &cachedIp)) {
        m_keepAliveHost = m_reqHost;
        m_socket->setPeerVerifyName(QString::fromUtf8(m_reqHost));
        m_socket->connectToHostEncrypted(cachedIp.toString(), 443);
        return;
    }

    const QByteArray hostCopy = m_reqHost;
    QHostInfo::lookupHost(
        QString::fromUtf8(m_reqHost), this,
        [this, current, hostCopy](const QHostInfo &info) {
            if (current != m_socket || !m_inFlight)
                return;
            QHostAddress ipv4;
            for (const QHostAddress &a : info.addresses()) {
                if (a.protocol() == QAbstractSocket::IPv4Protocol) {
                    ipv4 = a;
                    break;
                }
            }
            if (ipv4.isNull()) {
                for (const QHostAddress &a : info.addresses()) {
                    if (a.protocol() == QAbstractSocket::IPv6Protocol) {
                        ipv4 = a;
                        break;
                    }
                }
            }
            if (ipv4.isNull()) {
                failSession(QStringLiteral("sabr dns failed"));
                return;
            }
            if (ipv4.protocol() == QAbstractSocket::IPv4Protocol)
                storeSabrIpv4(hostCopy, ipv4);
            m_keepAliveHost = hostCopy;
            m_socket->setPeerVerifyName(QString::fromUtf8(hostCopy));
            m_socket->connectToHostEncrypted(ipv4.toString(), 443);
        });
}

void SabrSession::onSocketEncrypted(const QSslSocket *current)
{
    if (current != m_socket || !m_inFlight)
        return;
    if (m_socket->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray req = QByteArrayLiteral("POST ") + m_reqPath
        + QByteArrayLiteral(" HTTP/1.1\r\nHost: ") + m_reqHost
        + QByteArrayLiteral(
            "\r\nConnection: keep-alive\r\n"
            "Content-Type: application/x-protobuf\r\n"
            "Accept: application/vnd.yt-ump\r\n"
            "Accept-Encoding: identity\r\n"
            "Content-Length: ")
        + QByteArray::number(m_reqBody.size()) + QByteArrayLiteral("\r\n\r\n")
        + m_reqBody;
    NT_DEBUG("E2E sabr -> POST rn=%d ptime=%lld body=%d\n", m_requestNumber,
             static_cast<long long>(m_playerTimeMs), m_reqBody.size());
    m_socket->write(req);
    m_socket->flush();
}

void SabrSession::onSocketReadyRead(const QSslSocket *current)
{
    if (current != m_socket || !m_inFlight)
        return;
    nt::GuiPhaseScope phase("sabr::onReadyRead");
    m_httpBuf.append(m_socket->readAll());

    if (m_httpHeaderSize < 0) {
        const int end = m_httpBuf.indexOf("\r\n\r\n");
        if (end < 0)
            return;
        m_httpHeaderSize = end + 4;
        const QByteArray head = m_httpBuf.left(m_httpHeaderSize);
        const QByteArray firstLine = head.left(head.indexOf('\n'));
        const int sp1 = firstLine.indexOf(' ');
        const int sp2 = firstLine.indexOf(' ', sp1 + 1);
        m_httpStatus = sp1 >= 0
            ? (sp2 > sp1 ? firstLine.mid(sp1 + 1, sp2 - sp1 - 1)
                         : firstLine.mid(sp1 + 1))
                  .toInt()
            : 0;
        const QByteArray lower = head.toLower();
        m_httpChunked = lower.contains("transfer-encoding: chunked");
        const int clIdx = lower.indexOf("content-length:");
        if (clIdx >= 0) {
            const int clEnd = lower.indexOf('\n', clIdx);
            bool ok = false;
            const qint64 cl =
                lower.mid(clIdx + 15, (clEnd >= 0 ? clEnd : lower.size()) - clIdx - 15)
                    .trimmed()
                    .toLongLong(&ok);
            if (ok && cl >= 0)
                m_httpContentLength = cl;
        }
        m_chunkPos = m_httpHeaderSize;
    }

    if (m_httpStatus != 200) {
        failSession(QStringLiteral("sabr HTTP %1").arg(m_httpStatus));
        return;
    }

    if (!m_httpChunked) {
        const int avail = m_httpBuf.size() - m_chunkPos;
        if (avail > 0) {
            const int take = m_httpContentLength >= 0
                ? static_cast<int>(qMin<qint64>(
                      avail, m_httpContentLength - m_httpBodyRead))
                : avail;
            if (take > 0) {
                m_ump.feed(
                    QByteArray::fromRawData(m_httpBuf.constData() + m_chunkPos,
                                            take),
                    [this](quint32 id, const char *d, int sz) {
                        handleUmpPart(id, d, sz);
                    });
                m_chunkPos += take;
                m_httpBodyRead += take;
            }
        }
        if (m_httpContentLength >= 0 && m_httpBodyRead >= m_httpContentLength)
            finishHttpResponse(/*canKeepAlive=*/true);
        return;
    }

    while (!m_chunkDone && m_inFlight) {
        if (m_chunkRemaining < 0) {
            const int eol = m_httpBuf.indexOf('\n', m_chunkPos);
            if (eol < 0)
                break;
            int sizeEnd = eol;
            if (sizeEnd > m_chunkPos && m_httpBuf.at(sizeEnd - 1) == '\r')
                --sizeEnd;
            const int ext = m_httpBuf.indexOf(';', m_chunkPos);
            if (ext >= m_chunkPos && ext < sizeEnd)
                sizeEnd = ext;
            bool ok = false;
            const int sz =
                m_httpBuf.mid(m_chunkPos, sizeEnd - m_chunkPos).trimmed().toInt(&ok, 16);
            if (!ok || sz < 0) {
                failSession(QStringLiteral("sabr bad chunk"));
                return;
            }
            const int afterLine = eol + 1;
            if (sz == 0) {
                if (afterLine >= m_httpBuf.size())
                    break;
                if (m_httpBuf.at(afterLine) == '\n'
                    || (afterLine + 1 < m_httpBuf.size()
                        && m_httpBuf.at(afterLine) == '\r'
                        && m_httpBuf.at(afterLine + 1) == '\n')
                    || m_httpBuf.indexOf("\r\n\r\n", afterLine) >= 0) {
                    m_chunkDone = true;
                    finishHttpResponse(/*canKeepAlive=*/true);
                    return;
                }
                break;
            }
            m_chunkRemaining = sz;
            m_chunkPos = afterLine;
        }

        if (m_chunkRemaining > 0) {
            const int avail = m_httpBuf.size() - m_chunkPos;
            if (avail <= 0)
                break;
            const int take = qMin(avail, m_chunkRemaining);
            m_ump.feed(
                QByteArray::fromRawData(m_httpBuf.constData() + m_chunkPos,
                                        take),
                [this](quint32 id, const char *d, int sz) {
                    handleUmpPart(id, d, sz);
                });
            m_chunkPos += take;
            m_chunkRemaining -= take;
        }

        if (m_chunkRemaining == 0) {
            if (m_chunkPos >= m_httpBuf.size())
                break;
            if (m_httpBuf.at(m_chunkPos) == '\r') {
                if (m_chunkPos + 1 >= m_httpBuf.size())
                    break;
                m_chunkPos += 2;
            } else if (m_httpBuf.at(m_chunkPos) == '\n') {
                m_chunkPos += 1;
            }
            m_chunkRemaining = -1;
        }
    }

    if (m_chunkPos > 65536) {
        m_httpBuf.remove(0, m_chunkPos);
        m_chunkPos = 0;
    }
}

void SabrSession::onSocketDisconnected(const QSslSocket *current)
{
    if (current != m_socket)
        return;
    if (!m_inFlight) {
        resetSocket();
        return;
    }
    if (m_reusedSocket && m_httpBuf.isEmpty()) {
        resetSocket();
        m_inFlight = false;
        --m_requestNumber;
        sendAbrRequest();
        return;
    }
    if (m_httpHeaderSize >= 0 && !m_httpChunked && m_httpContentLength < 0) {
        finishHttpResponse(/*canKeepAlive=*/false);
        return;
    }
    failSession(QStringLiteral("sabr disconnected"));
}

void SabrSession::onSocketError(const QSslSocket *current)
{
    if (current != m_socket)
        return;
    if (!m_inFlight) {
        resetSocket();
        return;
    }
    if (m_reusedSocket && m_httpBuf.isEmpty()) {
        resetSocket();
        m_inFlight = false;
        --m_requestNumber;
        sendAbrRequest();
        return;
    }
    failSession(QStringLiteral("sabr socket error: %1")
                    .arg(m_socket->errorString()));
}

void SabrSession::finishHttpResponse(bool canKeepAlive)
{
    m_timeout->stop();
    m_inFlight = false;
    m_reusedSocket = false;

    const QByteArray head =
        m_httpHeaderSize > 0 ? m_httpBuf.left(m_httpHeaderSize).toLower()
                             : QByteArray();
    const bool serverClose = head.contains("connection: close");
    if (!canKeepAlive || serverClose || !m_socket
        || m_socket->state() != QAbstractSocket::ConnectedState
        || !m_socket->isEncrypted()) {
        resetSocket();
    }
    m_httpBuf.clear();

    if (m_failed || m_stopped)
        return;

    if (m_redirected) {
        m_redirected = false;
        resetSocket();
        sendAbrRequest();
        return;
    }

    if (m_newSegmentsInReq == 0 && !m_waiters.isEmpty()) {
        if (++m_emptyStreak >= 3) {
            const auto waiters = std::move(m_waiters);
            m_waiters.clear();
            for (const Waiter &w : waiters) {
                if (w.cb)
                    w.cb(false, QByteArray());
            }
            return;
        }
    } else {
        m_emptyStreak = 0;
    }
    if (m_newSegmentsInReq == 0 && m_waiters.isEmpty())
        ++m_emptyReadaheadStreak;
    else if (m_newSegmentsInReq > 0)
        m_emptyReadaheadStreak = 0;

    maybeBuildPlaylistsAndEmitReady();
    fulfillWaiters();
    pump();
}

void SabrSession::resetSocket()
{
    m_keepAliveHost.clear();
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
}

void SabrSession::handleUmpPart(quint32 partId, const char *data, int size)
{
    if (m_failed || m_stopped)
        return;
    switch (static_cast<UmpPartId>(partId)) {
    case UmpPartId::MediaHeader:
        handleMediaHeader(data, size);
        break;
    case UmpPartId::Media:
        handleMedia(data, size);
        break;
    case UmpPartId::MediaEnd:
        handleMediaEnd(data, size);
        break;
    case UmpPartId::FormatInitializationMetadata:
        handleFormatInitMeta(data, size);
        break;
    case UmpPartId::NextRequestPolicy:
        handleNextRequestPolicy(data, size);
        break;
    case UmpPartId::SabrRedirect:
        handleSabrRedirect(data, size);
        break;
    case UmpPartId::SabrError:
    case UmpPartId::ReloadPlayerResponse:
        handleSabrError(data, size);
        break;
    case UmpPartId::StreamProtectionStatus:
        handleStreamProtectionStatus(data, size);
        break;
    case UmpPartId::SabrContextUpdate:
        handleSabrContextUpdate(data, size);
        break;
    case UmpPartId::SabrContextSendingPolicy:
        handleSabrContextSendingPolicy(data, size);
        break;
    default:
        break;
    }
}

void SabrSession::handleMediaHeader(const char *data, int size)
{
    ProtoReader r(data, size);
    quint32 headerId = 0;
    PartialSegment seg;
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::Varint) {
            quint64 v = 0;
            if (r.readUInt64(&v))
                headerId = static_cast<quint32>(v);
        } else if (field == 3 && wt == WireType::Varint) {
            r.readInt32(&seg.itag);
        } else if (field == 8 && wt == WireType::Varint) {
            r.readBool(&seg.isInit);
        } else if (field == 9 && wt == WireType::Varint) {
            qint64 v = 0;
            if (r.readInt64(&v))
                seg.seq = static_cast<int>(v);
        } else if (field == 11 && wt == WireType::Varint) {
            qint32 v = 0;
            if (r.readInt32(&v))
                seg.startMs = v;
        } else if (field == 12 && wt == WireType::Varint) {
            qint32 v = 0;
            if (r.readInt32(&v))
                seg.durMs = v;
        } else if (field == 13 && wt == WireType::LengthDelimited) {
            QByteArray fid;
            if (r.readBytes(&fid) && seg.itag == 0)
                parseFormatId(fid, &seg.itag, nullptr, nullptr);
        } else if (field == 14 && wt == WireType::Varint) {
            qint64 clen = 0;
            if (r.readInt64(&clen) && clen > 0 && clen < 32 * 1024 * 1024)
                seg.data.reserve(static_cast<int>(clen));
        } else if (field == 15 && wt == WireType::LengthDelimited) {
            QByteArray tr;
            if (r.readBytes(&tr))
                parseTimeRange(tr, &seg.startMs, &seg.durMs);
        } else {
            r.skipField(wt);
        }
    }
    m_partialSegments.insert(headerId, std::move(seg));
}

void SabrSession::handleMedia(const char *data, int size)
{
    int consumed = 0;
    quint32 headerId = 0;
    if (!umpReadVarint(data, size, &consumed, &headerId))
        return;
    auto it = m_partialSegments.find(headerId);
    if (it == m_partialSegments.end())
        return;
    if (size > consumed)
        it->data.append(data + consumed, size - consumed);
}

void SabrSession::handleMediaEnd(const char *data, int size)
{
    int consumed = 0;
    quint32 headerId = 0;
    if (!umpReadVarint(data, size, &consumed, &headerId))
        return;
    auto it = m_partialSegments.find(headerId);
    if (it == m_partialSegments.end())
        return;
    PartialSegment seg = std::move(it.value());
    m_partialSegments.erase(it);

    TrackState *track = nullptr;
    if (seg.itag == m_video.itag)
        track = &m_video;
    else if (seg.itag == m_audio.itag)
        track = &m_audio;
    if (!track)
        return;

    if (seg.isInit) {
        track->initSegment = std::move(seg.data);
        track->initialized = true;
        finalizeTrackTiming(*track);
        maybeBuildPlaylistsAndEmitReady();
        return;
    }

    if (seg.seq <= 0)
        return;
    if (!track->segments.contains(seg.seq))
        ++m_newSegmentsInReq;
    m_diskCache.put(m_config.videoId, track->itag, track->lmt, seg.seq,
                    seg.data);
    track->segments.insert(seg.seq, std::move(seg.data));
    recordConsumedSegment(*track, seg.seq, seg.startMs, seg.durMs);
    evictDistantSegments();
    fulfillWaiters();
}

void SabrSession::handleFormatInitMeta(const char *data, int size)
{
    ProtoReader r(data, size);
    int itag = 0;
    qint32 endTimeMs = 0;
    qint32 totalSegs = 0;
    qint64 idxStart = -1;
    qint64 idxEnd = -1;
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 2 && wt == WireType::LengthDelimited) {
            QByteArray fid;
            if (r.readBytes(&fid))
                parseFormatId(fid, &itag, nullptr, nullptr);
        } else if (field == 3 && wt == WireType::Varint) {
            r.readInt32(&endTimeMs);
        } else if (field == 4 && wt == WireType::Varint) {
            r.readInt32(&totalSegs);
        } else if (field == 7 && wt == WireType::LengthDelimited) {
            QByteArray rng;
            if (r.readBytes(&rng))
                parseRange(rng, &idxStart, &idxEnd);
        } else {
            r.skipField(wt);
        }
    }
    TrackState *track = nullptr;
    if (itag == m_video.itag)
        track = &m_video;
    else if (itag == m_audio.itag)
        track = &m_audio;
    if (!track)
        return;
    if (endTimeMs > 0)
        track->endTimeMs = endTimeMs;
    if (totalSegs > 0)
        track->totalSegments = totalSegs;
    if (idxStart >= 0 && idxEnd > idxStart) {
        track->indexStart = idxStart;
        track->indexEnd = idxEnd;
    }
    if (track->initialized)
        finalizeTrackTiming(*track);
    maybeBuildPlaylistsAndEmitReady();
}

void SabrSession::handleNextRequestPolicy(const char *data, int size)
{
    ProtoReader r(data, size);
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::Varint) {
            qint32 v = 0;
            if (r.readInt32(&v) && v > 0)
                m_targetAudioReadaheadMs = v;
        } else if (field == 2 && wt == WireType::Varint) {
            qint32 v = 0;
            if (r.readInt32(&v) && v > 0)
                m_targetVideoReadaheadMs = v;
        } else if (field == 7 && wt == WireType::LengthDelimited) {
            r.readBytes(&m_playbackCookie);
        } else {
            r.skipField(wt);
        }
    }
}

void SabrSession::handleSabrRedirect(const char *data, int size)
{
    ProtoReader r(data, size);
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::LengthDelimited) {
            QString url;
            if (r.readString(&url) && !url.isEmpty()) {
                m_config.serverAbrStreamingUrl = url;
                m_redirected = true;
                NT_DEBUG("E2E sabr redirect -> %s\n",
                         url.left(80).toUtf8().constData());
            }
        } else {
            r.skipField(wt);
        }
    }
}

void SabrSession::handleSabrError(const char *data, int size)
{
    Q_UNUSED(data);
    Q_UNUSED(size);
    failSession(QStringLiteral("sabr server error"));
}

void SabrSession::handleStreamProtectionStatus(const char *data, int size)
{
    ProtoReader r(data, size);
    qint32 status = 0;
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::Varint)
            r.readInt32(&status);
        else
            r.skipField(wt);
    }
    if (status == 3)
        failSession(QStringLiteral("sabr attestation required"));
}

void SabrSession::handleSabrContextUpdate(const char *data, int size)
{
    ProtoReader r(data, size);
    qint32 type = 0;
    QByteArray val;
    bool sendByDefault = false;
    qint32 writePolicy = 0;
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::Varint)
            r.readInt32(&type);
        else if (field == 3 && wt == WireType::LengthDelimited)
            r.readBytes(&val);
        else if (field == 4 && wt == WireType::Varint)
            r.readBool(&sendByDefault);
        else if (field == 5 && wt == WireType::Varint)
            r.readInt32(&writePolicy);
        else
            r.skipField(wt);
    }
    if (type == 0)
        return;
    if (writePolicy == 2 && m_sabrContexts.contains(type))
        return;
    m_sabrContexts.insert(type, val);
    if (sendByDefault)
        m_sabrContextsToSend.insert(type);
}

void SabrSession::handleSabrContextSendingPolicy(const char *data, int size)
{
    ProtoReader r(data, size);
    QVector<qint32> startIds, stopIds, discardIds;
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1)
            r.readPackedInt32(wt, &startIds);
        else if (field == 2)
            r.readPackedInt32(wt, &stopIds);
        else if (field == 3)
            r.readPackedInt32(wt, &discardIds);
        else
            r.skipField(wt);
    }
    for (qint32 id : startIds)
        m_sabrContextsToSend.insert(id);
    for (qint32 id : stopIds)
        m_sabrContextsToSend.remove(id);
    for (qint32 id : discardIds) {
        m_sabrContextsToSend.remove(id);
        m_sabrContexts.remove(id);
    }
}

void SabrSession::finalizeTrackTiming(TrackState &track)
{
    if (track.initSegment.isEmpty())
        return;
    if (track.sidxFragments.isEmpty()) {
        QByteArray box = track.initSegment;
        if (track.indexStart >= 0 && track.indexEnd > track.indexStart
            && track.indexEnd < track.initSegment.size()) {
            box = track.initSegment.mid(
                static_cast<int>(track.indexStart),
                static_cast<int>(track.indexEnd - track.indexStart + 1));
        }
        qint64 firstOff = 0;
        track.sidxFragments = Innertube::parseAv1Sidx(box, &firstOff);
    }
    const int n = qMax(track.totalSegments, track.sidxFragments.size());
    if (n <= 0)
        return;
    track.totalSegments = n;
    track.segStartMs.resize(n + 1);
    track.segDurMs.resize(n + 1);
    if (track.sidxFragments.size() == n) {
        qint64 curMs = 0;
        for (int i = 0; i < n; ++i) {
            const qint64 dMs =
                qMax<qint64>(1, qRound64(track.sidxFragments[i].duration * 1000.0));
            track.segStartMs[i + 1] = curMs;
            track.segDurMs[i + 1] = dMs;
            curMs += dMs;
        }
        if (track.endTimeMs <= 0)
            track.endTimeMs = curMs;
    } else {
        const qint64 totalMs = track.endTimeMs > 0
            ? track.endTimeMs
            : qMax<qint64>(1000, qint64(m_config.durationSeconds) * 1000);
        const qint64 perSeg = qMax<qint64>(1000, totalMs / n);
        for (int i = 1; i <= n; ++i) {
            track.segStartMs[i] = qint64(i - 1) * perSeg;
            track.segDurMs[i] =
                (i == n) ? qMax<qint64>(1, totalMs - track.segStartMs[i]) : perSeg;
        }
    }
    rebuildConsumedRanges(track);
}

void SabrSession::recordConsumedSegment(TrackState &track, int seq,
                                        qint64 startMs, qint64 durMs)
{
    if (seq >= 1 && seq < track.segStartMs.size()) {
        if (startMs >= 0)
            track.segStartMs[seq] = startMs;
        if (durMs > 0)
            track.segDurMs[seq] = durMs;
    }
    rebuildConsumedRanges(track);
}

qint64 SabrSession::segmentStartMs(const TrackState &track, int seq) const
{
    if (seq >= 1 && seq < track.segStartMs.size())
        return track.segStartMs[seq];
    if (track.totalSegments > 0 && track.endTimeMs > 0 && seq >= 1)
        return (qint64(seq - 1) * track.endTimeMs) / track.totalSegments;
    return 0;
}

qint64 SabrSession::contiguousEndMs(const TrackState &track,
                                    qint64 fromMs) const
{
    for (const ConsumedRange &cr : track.consumedRanges) {
        const qint64 end = cr.startTimeMs + cr.durationMs;
        if (fromMs >= cr.startTimeMs - 500 && fromMs <= end)
            return end;
    }
    return fromMs;
}

void SabrSession::evictDistantSegments()
{
    auto totalBytes = [this]() -> qint64 {
        qint64 sum = 0;
        for (const QByteArray &b : m_video.segments)
            sum += b.size();
        for (const QByteArray &b : m_audio.segments)
            sum += b.size();
        return sum;
    };
    if (totalBytes() <= kMaxCachedMediaBytes)
        return;

    auto evictTrack = [&](TrackState &t) {
        QList<int> keys = t.segments.keys();
        std::sort(keys.begin(), keys.end(), [&](int a, int b) {
            return qAbs(a - t.lastRequestedSeq) > qAbs(b - t.lastRequestedSeq);
        });
        for (int seq : keys) {
            if (totalBytes() <= kMaxCachedMediaBytes)
                break;
            if (seq >= t.lastRequestedSeq - 1 && seq <= t.lastRequestedSeq + 8)
                continue;
            t.segments.remove(seq);
        }
        rebuildConsumedRanges(t);
    };
    evictTrack(m_video);
    evictTrack(m_audio);
}

void SabrSession::maybeBuildPlaylistsAndEmitReady()
{
    if (m_readyEmitted || m_failed || m_stopped)
        return;
    if (!m_video.initialized || !m_audio.initialized)
        return;
    if (m_video.totalSegments <= 0 || m_audio.totalSegments <= 0)
        return;

    auto buildTrackPlaylist = [](const TrackState &t, const char *prefix) {
        int targetDur = 1;
        for (int i = 1; i <= t.totalSegments; ++i) {
            const double sec =
                (i < t.segDurMs.size() ? double(t.segDurMs[i]) : 5000.0)
                / 1000.0;
            targetDur = qMax(targetDur, qCeil(sec));
        }
        QByteArray out;
        out += "#EXTM3U\n#EXT-X-VERSION:7\n#EXT-X-PLAYLIST-TYPE:VOD\n";
        out += "#EXT-X-TARGETDURATION:" + QByteArray::number(targetDur) + '\n';
        out += QByteArrayLiteral("#EXT-X-MAP:URI=\"") + prefix
            + QByteArrayLiteral("_init.mp4\"\n");
        for (int i = 1; i <= t.totalSegments; ++i) {
            const double sec =
                (i < t.segDurMs.size() ? double(t.segDurMs[i]) : 5000.0)
                / 1000.0;
            out += "#EXTINF:" + QByteArray::number(sec, 'f', 3) + ",\n";
            out += QByteArray(prefix) + '_' + QByteArray::number(i)
                + QByteArrayLiteral(".m4s\n");
        }
        out += "#EXT-X-ENDLIST\n";
        return out;
    };

    m_videoPlaylist = buildTrackPlaylist(m_video, "v");
    m_audioPlaylist = buildTrackPlaylist(m_audio, "a");

    const QString vCodec = extractCodecsAttr(m_config.videoCodecs);
    const QString aCodec = extractCodecsAttr(m_config.audioCodecs);
    QString codecsAttr;
    if (!vCodec.isEmpty() && !aCodec.isEmpty())
        codecsAttr = vCodec + QLatin1Char(',') + aCodec;
    else if (!vCodec.isEmpty())
        codecsAttr = vCodec;

    const int bw = qMax(128000, m_config.videoBitrate + m_config.audioBitrate);
    QByteArray master;
    master += "#EXTM3U\n";
    master += "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud\",NAME=\"Audio\","
              "DEFAULT=YES,AUTOSELECT=YES,URI=\"audio.m3u8\"\n";
    master += "#EXT-X-STREAM-INF:BANDWIDTH=" + QByteArray::number(bw);
    if (m_config.videoWidth > 0 && m_config.videoHeight > 0) {
        master += ",RESOLUTION=" + QByteArray::number(m_config.videoWidth) + 'x'
            + QByteArray::number(m_config.videoHeight);
    }
    if (!codecsAttr.isEmpty())
        master += ",CODECS=\"" + codecsAttr.toUtf8() + '"';
    master += ",AUDIO=\"aud\"\nvideo.m3u8\n";
    m_masterPlaylist = master;

    m_readyEmitted = true;
    NT_DEBUG("E2E sabr ready id=%s vSegs=%d aSegs=%d\n",
             m_config.videoId.toUtf8().constData(), m_video.totalSegments,
             m_audio.totalSegments);
    emit ready();
}

void SabrSession::fulfillWaiters()
{
    if (m_waiters.isEmpty())
        return;
    QVector<Waiter> remaining;
    for (const Waiter &w : m_waiters) {
        const TrackState &t = w.isVideo ? m_video : m_audio;
        const auto it = t.segments.constFind(w.seq);
        if (it != t.segments.constEnd()) {
            if (w.cb)
                w.cb(true, it.value());
        } else {
            remaining.append(w);
        }
    }
    m_waiters = std::move(remaining);
}

void SabrSession::failSession(const QString &reason)
{
    if (m_failed)
        return;
    m_failed = true;
    m_inFlight = false;
    m_timeout->stop();
    resetSocket();
    const auto waiters = std::move(m_waiters);
    m_waiters.clear();
    for (const Waiter &w : waiters) {
        if (w.cb)
            w.cb(false, QByteArray());
    }
    NT_DEBUG("E2E sabr failed id=%s reason=%s\n",
             m_config.videoId.toUtf8().constData(),
             reason.toUtf8().constData());
    emit failed(reason);
}

} // namespace sabr
