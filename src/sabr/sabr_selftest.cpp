#include "sabr_selftest.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QMouseEvent>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QWidget>

#include <cstdio>

#include "../db/repositories.h"
#include "../player_controller.h"
#include "../playerwidget.h"
#include "../ui/thumbnail_cache.h"
#include "../ui/video_list_view.h"
#include "../yt.h"
#include "proto_wire.h"
#include "sabr_cache.h"
#include "sabr_session.h"
#include "ump_parser.h"

namespace sabr {

bool umpSelfTest()
{
    std::fprintf(stderr, "UMP SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "UMP %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond)
            ok = false;
    };

    const quint32 vals[] = {
        0u, 1u, 127u, 128u, 16383u, 16384u, 2097151u, 2097152u,
        268435455u, 268435456u, 0x7FFFFFFFu,
    };
    bool varintOk = true;
    for (quint32 v : vals) {
        QByteArray enc;
        umpWriteVarint(enc, v);
        int consumed = 0;
        quint32 dec = 0;
        if (!umpReadVarint(enc.constData(), enc.size(), &consumed, &dec)
            || consumed != enc.size() || dec != v) {
            varintOk = false;
            break;
        }
    }
    check(varintOk, "varint 1..5 byte round-trip across all boundaries");

    QByteArray stream;
    auto appendPart = [&stream](quint32 id, const QByteArray &payload) {
        umpWriteVarint(stream, id);
        umpWriteVarint(stream, static_cast<quint32>(payload.size()));
        stream.append(payload);
    };
    appendPart(20, QByteArrayLiteral("hdr"));
    appendPart(999, QByteArray(300, 'x')); // unknown part > 127 bytes
    QByteArray mediaPayload;
    umpWriteVarint(mediaPayload, 7);
    mediaPayload.append("moofmdat");
    appendPart(21, mediaPayload);
    QByteArray endPayload;
    umpWriteVarint(endPayload, 7);
    appendPart(22, endPayload);

    // Feed 3 bytes at a time to verify incremental reassembly.
    UmpStreamParser parser;
    QVector<QPair<quint32, QByteArray>> got;
    for (int i = 0; i < stream.size(); i += 3) {
        parser.feed(stream.mid(i, 3),
                    [&got](quint32 id, const char *d, int sz) {
                        got.append(qMakePair(id, QByteArray(d, sz)));
                    });
    }
    check(!parser.hasPendingBytes(), "no trailing bytes left in parser");
    check(got.size() == 4, "all 4 parts parsed across 3-byte chunks");
    if (got.size() == 4) {
        check(got[0].first == 20 && got[0].second == QByteArrayLiteral("hdr"),
              "part 20 payload intact");
        check(got[1].first == 999 && got[1].second.size() == 300,
              "unknown part 999 skipped cleanly without desync");
        int c = 0;
        quint32 hid = 0;
        const bool hOk = umpReadVarint(got[2].second.constData(),
                                       got[2].second.size(), &c, &hid);
        check(got[2].first == 21 && hOk && hid == 7
                  && got[2].second.mid(c) == QByteArrayLiteral("moofmdat"),
              "part 21 header_id + media bytes intact");
        check(got[3].first == 22, "part 22 MEDIA_END intact");
    }

    std::fprintf(stderr, "UMP SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

bool sabrProtoSelfTest()
{
    std::fprintf(stderr, "SABR-PROTO SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "SABR-PROTO %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond)
            ok = false;
    };

    ProtoWriter w;
    w.writeInt32(1, -42);
    w.writeInt64(2, 1234567890123LL);
    w.writeBool(3, true);
    w.writeString(4, QStringLiteral("VISIONOS"));
    w.writeBytes(5, QByteArrayLiteral("\x01\x02\x03"));
    // Packed repeated int32 on field 6.
    ProtoWriter packed;
    packed.writeVarint(10);
    packed.writeVarint(20);
    w.writeBytes(6, packed.take());

    ProtoReader r(w.data());
    qint32 f1 = 0;
    qint64 f2 = 0;
    bool f3 = false;
    QString f4;
    QByteArray f5;
    QVector<qint32> f6;
    quint32 field = 0;
    WireType wt = WireType::Varint;
    while (r.nextField(&field, &wt)) {
        if (field == 1)
            r.readInt32(&f1);
        else if (field == 2)
            r.readInt64(&f2);
        else if (field == 3)
            r.readBool(&f3);
        else if (field == 4)
            r.readString(&f4);
        else if (field == 5)
            r.readBytes(&f5);
        else if (field == 6)
            r.readPackedInt32(wt, &f6);
        else
            r.skipField(wt);
    }
    check(!r.hasError() && f1 == -42 && f2 == 1234567890123LL && f3
              && f4 == QLatin1String("VISIONOS")
              && f5 == QByteArrayLiteral("\x01\x02\x03")
              && f6 == QVector<qint32>({10, 20}),
          "ProtoWriter/ProtoReader round-trip");

    SabrConfig cfg;
    cfg.videoId = QStringLiteral("dQw4w9WgXcQ");
    cfg.serverAbrStreamingUrl =
        QStringLiteral("https://rr1---sn-test.googlevideo.com/videoplayback");
    cfg.ustreamerConfig = QByteArrayLiteral("ustreamer-bytes");
    cfg.clientName = 101;
    cfg.clientVersion = QStringLiteral("1.02");
    cfg.videoItag = 399;
    cfg.videoLmt = 1700000000ULL;
    cfg.audioItag = 140;
    cfg.audioLmt = 1700000001ULL;

    SabrSession sess(cfg);
    const QByteArray payload = sess.buildAbrRequestPayload();
    ProtoReader pr(payload);
    bool sawCabr = false;
    bool sawUcfg = false;
    bool sawPrefA = false;
    bool sawPrefV = false;
    bool sawCtx = false;
    while (pr.nextField(&field, &wt)) {
        if (field == 1 && wt == WireType::LengthDelimited) {
            QByteArray sub;
            pr.readBytes(&sub);
            sawCabr = !sub.isEmpty();
        } else if (field == 5 && wt == WireType::LengthDelimited) {
            QByteArray u;
            pr.readBytes(&u);
            sawUcfg = (u == cfg.ustreamerConfig);
        } else if (field == 16 && wt == WireType::LengthDelimited) {
            QByteArray sub;
            pr.readBytes(&sub);
            ProtoReader fr(sub);
            quint32 ff = 0;
            WireType fwt = WireType::Varint;
            while (fr.nextField(&ff, &fwt)) {
                if (ff == 1) {
                    qint32 itag = 0;
                    fr.readInt32(&itag);
                    sawPrefA = (itag == 140);
                } else {
                    fr.skipField(fwt);
                }
            }
        } else if (field == 17 && wt == WireType::LengthDelimited) {
            QByteArray sub;
            pr.readBytes(&sub);
            ProtoReader fr(sub);
            quint32 ff = 0;
            WireType fwt = WireType::Varint;
            while (fr.nextField(&ff, &fwt)) {
                if (ff == 1) {
                    qint32 itag = 0;
                    fr.readInt32(&itag);
                    sawPrefV = (itag == 399);
                } else {
                    fr.skipField(fwt);
                }
            }
        } else if (field == 19 && wt == WireType::LengthDelimited) {
            QByteArray sub;
            pr.readBytes(&sub);
            sawCtx = !sub.isEmpty();
        } else {
            pr.skipField(wt);
        }
    }
    check(!pr.hasError() && sawCabr && sawUcfg && sawPrefA && sawPrefV
              && sawCtx,
          "VideoPlaybackAbrRequest encodes all required SABR fields");

    // Readahead must stop once all segments are cached (even if endTimeMs
    // exceeds consumedRanges by a few ms, as seen on 61s Shorts) or after 2
    // empty readahead responses.
    sess.m_readyEmitted = true;
    sess.m_video.totalSegments = 2;
    sess.m_video.endTimeMs = 61033;
    sess.m_video.segments.insert(1, QByteArrayLiteral("v1"));
    sess.m_video.segments.insert(2, QByteArrayLiteral("v2"));
    sess.m_video.consumedRanges.append(ConsumedRange{1, 2, 0, 61030});
    sess.m_audio.totalSegments = 2;
    sess.m_audio.endTimeMs = 61033;
    sess.m_audio.segments.insert(1, QByteArrayLiteral("a1"));
    sess.m_audio.segments.insert(2, QByteArrayLiteral("a2"));
    sess.m_audio.consumedRanges.append(ConsumedRange{1, 2, 0, 61030});
    sess.pump();
    check(sess.m_requestNumber == 0 && !sess.m_inFlight,
          "pump() does not loop when all segments are cached despite 3ms tail");

    sess.m_video.segments.remove(2);
    sess.m_emptyReadaheadStreak = 2;
    sess.pump();
    check(sess.m_requestNumber == 0 && !sess.m_inFlight,
          "pump() stops readahead after 2 empty responses");

    std::fprintf(stderr, "SABR-PROTO SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

bool sabrCacheSelfTest()
{
    std::fprintf(stderr, "SABR-CACHE SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "SABR-CACHE %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond)
            ok = false;
    };

    QTemporaryDir tmp;
    check(tmp.isValid(), "temp dir created");
    if (!tmp.isValid())
        return false;

    SabrMediaCache cache(tmp.path(), 1000);
    const QByteArray seg1(400, 'A');
    const QByteArray seg2(400, 'B');
    const QByteArray seg3(400, 'C');
    const QByteArray seg1NewLmt(120, 'D');

    cache.put(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 1, seg1);
    QThread::msleep(20);
    cache.put(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 2, seg2);
    check(cache.get(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 1) == seg1,
          "segment 1 stored and read back");
    check(cache.totalBytes() == 800, "totalBytes tracks stored segments");

    // Touch seg1 via get() above, then insert seg3 -> exceeds 1000 B cap,
    // so oldest (seg2) should be evicted while seg1 and seg3 remain.
    QThread::msleep(20);
    cache.put(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 3, seg3);
    check(cache.totalBytes() <= 1000, "LRU cap enforced");
    check(cache.get(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 3) == seg3,
          "newest segment retained");
    cache.put(QStringLiteral("dQw4w9WgXcQ"), 399, 200ULL, 1, seg1NewLmt);
    check(cache.get(QStringLiteral("dQw4w9WgXcQ"), 399, 200ULL, 1)
              == seg1NewLmt,
          "different lmt stored separately without collision");
    check(cache.get(QStringLiteral("bad/id"), 399, 100ULL, 1).isEmpty(),
          "unsafe videoId rejected");

    cache.clearAll();
    check(cache.totalBytes() == 0, "clearAll removes all cached segments");

    // Non-ASCII directory path (Windows UTF-16 rename safety) + incremental
    // totalBytes tracking across put/evict/clearAll.
    const QString utfDir = tmp.path() + QStringLiteral("/caché_ñ");
    SabrMediaCache utfCache(utfDir, 700);
    utfCache.put(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 1, seg1);
    QThread::msleep(20);
    utfCache.put(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 2, seg2);
    check(utfCache.totalBytes() <= 700
              && utfCache.get(QStringLiteral("dQw4w9WgXcQ"), 399, 100ULL, 2)
                     == seg2,
          "UTF-8 path rename and incremental LRU cap work");
    utfCache.clearAll();
    check(utfCache.totalBytes() == 0, "UTF-8 cache clearAll resets totalBytes");

    std::fprintf(stderr, "SABR-CACHE SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

bool sabrLiveSelfTest()
{
    std::fprintf(stderr, "SABR-LIVE SELFTEST start\n");
    qputenv("NEVERTUBE_SABR", "1");
    Yt yt;
    yt.setCodecProfile(Yt::CodecProfile::Modern);

    QString masterUrl;
    QString err;
    bool done = false;
    QObject::connect(&yt, &Yt::streamReady, [&](const StreamInfo &s) {
        masterUrl = s.url;
        done = true;
    });
    QObject::connect(&yt, &Yt::resolveError, [&](const QString &msg) {
        err = msg;
        done = true;
    });

    QElapsedTimer timer;
    timer.start();
    yt.resolveStream(QStringLiteral("dQw4w9WgXcQ"), 1080, true, false);

    QTimer timeout;
    timeout.setSingleShot(true);
    QEventLoop loop;
    QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
    QObject::connect(&yt, &Yt::streamReady, &loop, &QEventLoop::quit);
    QObject::connect(&yt, &Yt::resolveError, &loop, &QEventLoop::quit);
    timeout.start(25000);
    if (!done)
        loop.exec();

    if (masterUrl.isEmpty() || !masterUrl.contains(QLatin1String("/sabr/"))) {
        std::fprintf(stderr, "SABR-LIVE FAIL: url='%s' err='%s'\n",
                     masterUrl.toUtf8().constData(),
                     err.toUtf8().constData());
        return false;
    }
    std::fprintf(stderr, "SABR-LIVE resolved in %lld ms -> %s\n",
                 static_cast<long long>(timer.elapsed()),
                 masterUrl.toUtf8().constData());

    QNetworkAccessManager nam;
    auto fetchLocal = [&nam](const QString &url) -> QByteArray {
        QNetworkReply *rep = nam.get(QNetworkRequest(QUrl(url)));
        QEventLoop l;
        QTimer t;
        t.setSingleShot(true);
        QObject::connect(&t, &QTimer::timeout, &l, &QEventLoop::quit);
        QObject::connect(rep, &QNetworkReply::finished, &l, &QEventLoop::quit);
        t.start(15000);
        l.exec();
        QByteArray out;
        if (rep->isFinished() && rep->error() == QNetworkReply::NoError)
            out = rep->readAll();
        rep->deleteLater();
        return out;
    };

    const QString base = masterUrl.left(masterUrl.lastIndexOf('/') + 1);
    const QByteArray master = fetchLocal(masterUrl);
    const QByteArray vPl = fetchLocal(base + QStringLiteral("video.m3u8"));
    const QByteArray aPl = fetchLocal(base + QStringLiteral("audio.m3u8"));
    const QByteArray vInit = fetchLocal(base + QStringLiteral("v_init.mp4"));
    const QByteArray aInit = fetchLocal(base + QStringLiteral("a_init.mp4"));
    const QByteArray vSeg1 = fetchLocal(base + QStringLiteral("v_1.m4s"));
    const QByteArray aSeg1 = fetchLocal(base + QStringLiteral("a_1.m4s"));
    const QByteArray vSeg15 = fetchLocal(base + QStringLiteral("v_15.m4s"));
    const QByteArray aSeg8 = fetchLocal(base + QStringLiteral("a_8.m4s"));

    const bool ok = master.contains("#EXTM3U") && vPl.contains("v_1.m4s")
        && aPl.contains("a_1.m4s") && vInit.contains("ftyp")
        && aInit.contains("ftyp") && vSeg1.contains("moof")
        && aSeg1.contains("moof") && vSeg15.contains("moof")
        && aSeg8.contains("moof");
    std::fprintf(stderr,
                 "SABR-LIVE master=%d vPl=%d aPl=%d vInit=%d aInit=%d "
                 "vSeg1=%d aSeg1=%d vSeg15=%d aSeg8=%d -> %s\n",
                 master.size(), vPl.size(), aPl.size(), vInit.size(),
                 aInit.size(), vSeg1.size(), aSeg1.size(), vSeg15.size(),
                 aSeg8.size(), ok ? "OK" : "FAIL");
    return ok;
}

bool playbackBenchSelfTest()
{
    std::fprintf(stderr, "PLAYBACK-BENCH start (sabr=%s)\n",
                 qEnvironmentVariable("NEVERTUBE_SABR").toUtf8().constData());
    QWidget host;
    host.resize(640, 360);
    auto *player = new PlayerWidget(&host);
    player->setGeometry(0, 0, 640, 360);
    host.show();

    Yt yt;
    yt.setCodecProfile(Yt::CodecProfile::Modern);
    PlayerController ctrl(&yt, player, nullptr);
    ctrl.setMaxHeight(1080);

    auto runVideo = [&](const QString &vid, const char *label) -> bool {
        QElapsedTimer t;
        t.start();
        qint64 resolveMs = -1;
        qint64 firstFrameMs = -1;
        bool failed = false;

        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        auto c1 = QObject::connect(&yt, &Yt::streamReady, [&](const StreamInfo &) {
            if (resolveMs < 0)
                resolveMs = t.elapsed();
        });
        auto c2 = QObject::connect(player, &PlayerWidget::videoSizeChanged,
                                   [&](int w, int h) {
                                       if (w > 0 && h > 0 && firstFrameMs < 0) {
                                           firstFrameMs = t.elapsed();
                                           loop.quit();
                                       }
                                   });
        auto c3 = QObject::connect(&ctrl, &PlayerController::phaseChanged,
                                   [&](const QString &ph) {
                                       if (ph == QLatin1String("error")) {
                                           failed = true;
                                           loop.quit();
                                       }
                                   });

        VideoInfo v;
        v.id = vid;
        ctrl.playQueue(QVector<VideoInfo>{v}, 0, 0);
        timeout.start(25000);
        loop.exec();

        QObject::disconnect(c1);
        QObject::disconnect(c2);
        QObject::disconnect(c3);
        ctrl.stop();

        std::fprintf(stderr,
                     "BENCH %-12s id=%s resolve=%lldms firstFrame=%lldms %s\n",
                     label, vid.toUtf8().constData(),
                     static_cast<long long>(resolveMs),
                     static_cast<long long>(firstFrameMs),
                     (!failed && firstFrameMs >= 0) ? "OK" : "FAIL");
        return !failed && firstFrameMs >= 0;
    };

    const bool ok1 = runVideo(QStringLiteral("dQw4w9WgXcQ"), "cold");

    // Quality switch test (1080p -> 360p) reusing cached player response.
    bool okSwitch = false;
    {
        VideoInfo v;
        v.id = QStringLiteral("dQw4w9WgXcQ");
        ctrl.setMaxHeight(360);
        QElapsedTimer t;
        t.start();
        qint64 swRes = -1;
        qint64 swFf = -1;
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        auto c1 = QObject::connect(&yt, &Yt::streamReady, [&](const StreamInfo &) {
            if (swRes < 0)
                swRes = t.elapsed();
        });
        auto c2 = QObject::connect(player, &PlayerWidget::videoSizeChanged,
                                   [&](int w, int h) {
                                       if (w > 0 && h > 0 && swFf < 0) {
                                           swFf = t.elapsed();
                                           loop.quit();
                                       }
                                   });
        ctrl.playQueue(QVector<VideoInfo>{v}, 0, 0);
        timeout.start(15000);
        loop.exec();
        QObject::disconnect(c1);
        QObject::disconnect(c2);
        if (swFf >= 0) {
            t.restart();
            swRes = -1;
            swFf = -1;
            ctrl.setMaxHeight(1080);
            QEventLoop loop2;
            QTimer timeout2;
            timeout2.setSingleShot(true);
            QObject::connect(&timeout2, &QTimer::timeout, &loop2,
                             &QEventLoop::quit);
            auto s1 = QObject::connect(&yt, &Yt::streamReady,
                                       [&](const StreamInfo &) {
                                           if (swRes < 0)
                                               swRes = t.elapsed();
                                       });
            auto s2 = QObject::connect(player, &PlayerWidget::videoSizeChanged,
                                       [&](int w, int h) {
                                           if (w > 0 && h > 0 && swFf < 0) {
                                               swFf = t.elapsed();
                                               loop2.quit();
                                           }
                                       });
            ctrl.switchQuality();
            timeout2.start(15000);
            loop2.exec();
            QObject::disconnect(s1);
            QObject::disconnect(s2);
            okSwitch = (swFf >= 0);
            std::fprintf(stderr,
                         "BENCH %-12s id=dQw4w9WgXcQ resolve=%lldms "
                         "firstFrame=%lldms %s\n",
                         "switch1080", static_cast<long long>(swRes),
                         static_cast<long long>(swFf),
                         okSwitch ? "OK" : "FAIL");
        }
        ctrl.stop();
        ctrl.setMaxHeight(1080);
    }

    // Prefetch second video, wait for prefetch to settle, then play it.
    yt.prefetchStream(QStringLiteral("jNQXAC9IVRw"), 1080);
    {
        QEventLoop waitLoop;
        QTimer::singleShot(2500, &waitLoop, &QEventLoop::quit);
        waitLoop.exec();
    }
    const bool ok2 = runVideo(QStringLiteral("jNQXAC9IVRw"), "prefetched");
    return ok1 && okSwitch && ok2;
}

bool functionalOfflineSelfTest()
{
    std::fprintf(stderr, "FUNCTIONAL-OFFLINE SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "FUNC-OFFLINE %s: %s\n", cond ? "OK" : "FAIL",
                     what);
        if (!cond)
            ok = false;
    };

    ThumbnailCache thumbs(QStringLiteral("func_test"), 1024 * 1024);
    VideoListView view(&thumbs);
    view.resize(420, 320);
    QVector<VideoInfo> vids;
    for (int i = 0; i < 3; ++i) {
        VideoInfo v;
        v.id = QStringLiteral("vid0000000%1").arg(i);
        v.title = QStringLiteral("Video %1").arg(i);
        vids.append(v);
    }
    view.showVideos(vids, VideoListView::ListMode);
    view.show();
    QCoreApplication::processEvents();

    QStringList hovered;
    QObject::connect(&view, &VideoListView::videoHovered,
                     [&hovered](const VideoInfo &v) { hovered.append(v.id); });

    const QPoint row1Pos =
        view.visualRect(view.model()->index(1, 0)).center();
    QMouseEvent move1(QEvent::MouseMove, row1Pos, Qt::NoButton, Qt::NoButton,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(view.viewport(), &move1);

    auto waitMs = [](int ms) {
        QEventLoop l;
        QTimer::singleShot(ms, &l, &QEventLoop::quit);
        l.exec();
    };

    waitMs(100);
    check(hovered.isEmpty(), "hover does not fire before 250 ms debounce");
    waitMs(250);
    check(hovered.size() == 1 && hovered.first() == QLatin1String("vid00000001"),
          "hover fires once after 250 ms with hovered row");

    const QPoint row2Pos =
        view.visualRect(view.model()->index(2, 0)).center();
    QMouseEvent move2(QEvent::MouseMove, row2Pos, Qt::NoButton, Qt::NoButton,
                      Qt::NoModifier);
    QCoreApplication::sendEvent(view.viewport(), &move2);
    waitMs(50);
    QEvent leaveEv(QEvent::Leave);
    QCoreApplication::sendEvent(&view, &leaveEv);
    waitMs(300);
    check(hovered.size() == 1, "leaveEvent cancels pending hover prefetch");

    std::fprintf(stderr, "FUNCTIONAL-OFFLINE SELFTEST %s\n",
                 ok ? "OK" : "FAIL");
    return ok;
}

bool functionalLiveSelfTest()
{
    std::fprintf(stderr, "FUNCTIONAL-LIVE SELFTEST start\n");
    bool ok = true;
    const auto check = [&ok](bool cond, const char *what) {
        std::fprintf(stderr, "FUNC-LIVE %s: %s\n", cond ? "OK" : "FAIL", what);
        if (!cond)
            ok = false;
    };

    QWidget host;
    host.resize(640, 420);
    auto *player = new PlayerWidget(&host);
    player->setGeometry(0, 0, 640, 360);
    auto *miniHost = new QWidget(&host);
    miniHost->setGeometry(0, 360, 112, 63);
    host.show();

    Yt yt;
    yt.setCodecProfile(Yt::CodecProfile::Modern);
    PlayerController ctrl(&yt, player, nullptr);
    ctrl.setMaxHeight(360);

    VideoInfo v1;
    v1.id = QStringLiteral("dQw4w9WgXcQ");
    VideoInfo v2;
    v2.id = QStringLiteral("jNQXAC9IVRw");

    // 1) Start 2-video queue and wait for first frame.
    bool gotFirstFrame = false;
    {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        auto c = QObject::connect(player, &PlayerWidget::videoSizeChanged,
                                  [&](int w, int h) {
                                      if (w > 0 && h > 0) {
                                          gotFirstFrame = true;
                                          loop.quit();
                                      }
                                  });
        ctrl.playQueue(QVector<VideoInfo>{v1, v2}, 0, 0);
        timeout.start(20000);
        loop.exec();
        QObject::disconnect(c);
    }
    check(gotFirstFrame, "initial SABR playback decoded first frame");

    // 2) Concurrent downloader adaptiveFormats request while SABR plays.
    bool gotFormats = false;
    {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        auto c = QObject::connect(
            &yt, &Yt::adaptiveFormatsReady,
            [&](const QString &vid, const QJsonArray &fmts) {
                if (vid == v1.id && fmts.size() > 5) {
                    gotFormats = true;
                    loop.quit();
                }
            });
        yt.requestAdaptiveFormats(v1.id, false);
        timeout.start(10000);
        loop.exec();
        QObject::disconnect(c);
    }
    check(gotFormats, "downloader adaptiveFormats works during SABR playback");

    // 3) Seek to 60s during active SABR playback and verify playback advances.
    ctrl.seek(60.0);
    bool seekReached = false;
    {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        auto c = QObject::connect(
            &ctrl, &PlayerController::positionChanged,
            [&](double pos, double) {
                if (pos >= 60.5) {
                    seekReached = true;
                    loop.quit();
                }
            });
        timeout.start(12000);
        loop.exec();
        QObject::disconnect(c);
    }
    check(seekReached, "SABR seek to 60s advanced >= 60.5s");

    // 4) Mini-player reparent within same top-level window preserves GL/playback.
    player->setParent(miniHost);
    player->setGeometry(miniHost->rect());
    player->show();
    {
        QEventLoop l;
        QTimer::singleShot(300, &l, &QEventLoop::quit);
        l.exec();
    }
    player->setParent(&host);
    player->setGeometry(0, 0, 640, 360);
    player->show();
    check(player->renderContextReady()
              && ctrl.phase() == QLatin1String("playing"),
          "mini-player reparent preserves render context and playing state");

    // 5) Wait for queue prefetch (3.5s timer + rn=1) then advance with next().
    {
        QEventLoop l;
        QTimer::singleShot(4500, &l, &QEventLoop::quit);
        l.exec();
    }
    QElapsedTimer nextTimer;
    nextTimer.start();
    qint64 nextResolveMs = -1;
    qint64 nextFfMs = -1;
    {
        QEventLoop loop;
        QTimer timeout;
        timeout.setSingleShot(true);
        QObject::connect(&timeout, &QTimer::timeout, &loop, &QEventLoop::quit);
        auto c1 = QObject::connect(&yt, &Yt::streamReady, [&](const StreamInfo &) {
            if (nextResolveMs < 0)
                nextResolveMs = nextTimer.elapsed();
        });
        auto c2 = QObject::connect(player, &PlayerWidget::videoSizeChanged,
                                   [&](int w, int h) {
                                       if (w > 0 && h > 0 && nextFfMs < 0) {
                                           nextFfMs = nextTimer.elapsed();
                                           loop.quit();
                                       }
                                   });
        ctrl.next();
        timeout.start(15000);
        loop.exec();
        QObject::disconnect(c1);
        QObject::disconnect(c2);
    }
    std::fprintf(stderr, "FUNC-LIVE next() resolve=%lldms firstFrame=%lldms\n",
                 static_cast<long long>(nextResolveMs),
                 static_cast<long long>(nextFfMs));
    check(nextResolveMs >= 0 && nextResolveMs <= 50 && nextFfMs >= 0,
          "queue prefetch makes ctrl.next() resolve in <= 50 ms");

    ctrl.stop();
    std::fprintf(stderr, "FUNCTIONAL-LIVE SELFTEST %s\n", ok ? "OK" : "FAIL");
    return ok;
}

} // namespace sabr
