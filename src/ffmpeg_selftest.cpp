#include "ffmpeg_selftest.h"

// <cstdio> is needed in BOTH branches of the guard: the selftest body uses
// std::snprintf/std::fprintf and the skip branch (#else) uses std::fprintf. It
// was inside the #ifdef and MSVC (unlike libstdc++) does not include it
// transitively -> C2039 in builds without FFmpeg (e.g. Windows x64).
#include <cstdio>

#ifdef NEVERTUBE_HAS_FFMPEG_BACKEND

// Offline self-test of the FfmpegBackend (Phases 2-4): decodes in bench mode the
// embedded clips (av1.mkv / vp9.webm / h264.mp4, the same ones hwprobe uses)
// and checks the demux -> decode -> swscale chain:
//   - base case per clip: natural EOF, frames>0, correct codec, size
//     (with VAAPI/DXVA2, h264 comes out through HW copy-back; the device is
//     printed in the report, it is not an assert: it depends on the GPU);
//   - fine sync (Phase 3): hot SEEK (decoder flush + master clock
//     re-base: the final position must go past the target)
//     and PAUSE/resume (the clock does not rewind: it goes on to a natural EOF).

#include <QEventLoop>
#include <QFile>
#include <QSize>
#include <QTemporaryDir>
#include <QTimer>

#include <clocale>
#include <cstring>

#include "ffmpeg_backend.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
}

namespace {

// Can this build decode AV1 in SOFTWARE? FFmpeg 9's NATIVE `av1` decoder does
// NOT decode in software: with no active av1 hwaccel it aborts the whole clip
// with ENOSYS ("Your platform doesn't support hardware accelerated
// AV1 decoding", av1dec.c). The vendored i686 package brings neither libdav1d
// nor libaom (sw) nor an av1 hwaccel -> AV1 is impossible on x86, and the x86
// app never asks for it (h264-hw profile): the clip is skipped instead of
// failing. Where there IS a sw AV1 decoder (Linux/x64 with libdav1d/libaom) it
// is checked like the rest. (A build without sw but with a usable av1 hwaccel
// would fall outside this heuristic; distro packages ship libdav1d anyway.)
bool av1SoftwareDecodable()
{
    return avcodec_find_decoder_by_name("libdav1d") != nullptr ||
           avcodec_find_decoder_by_name("libaom-av1") != nullptr;
}

struct Clip {
    const char *resource;
    const char *file;
    const char *codec; // expected codec (avcodec_get_name)
};

const Clip kClips[] = {
    { ":/clips/av1.mkv", "av1.mkv", "av1" },
    { ":/clips/vp9.webm", "vp9.webm", "vp9" },
    { ":/clips/h264.mp4", "h264.mp4", "h264" },
};

// Extracts an embedded clip to a temporary file. Empty on failure.
QString extractClip(const QTemporaryDir &tmp, const char *resource,
                    const char *file)
{
    QFile in(QString::fromLatin1(resource));
    if (!in.open(QIODevice::ReadOnly))
        return QString();
    const QString outPath = tmp.filePath(QString::fromLatin1(file));
    QFile out(outPath);
    if (!out.open(QIODevice::WriteOnly))
        return QString();
    out.write(in.readAll());
    out.close();
    return outPath;
}

struct EofInfo {
    bool timedOut = false;
    PlaybackBackend::EndReason reason = PlaybackBackend::EndReason::Quit;
    double duration = -1.0;
    double lastPos = 0.0;
};

// Connects the backend's signals of interest (once per scenario).
void watch(FfmpegBackend &be, QEventLoop &loop, EofInfo &info)
{
    QObject::connect(
        &be, &PlaybackBackend::endFile, &loop,
        [&](PlaybackBackend::EndReason r, const QString &) {
            info.reason = r;
            loop.quit();
        });
    QObject::connect(
        &be, &PlaybackBackend::durationUpdated, &loop,
        [&](double d) { info.duration = d; });
    QObject::connect(
        &be, &PlaybackBackend::positionUpdated, &loop,
        [&](double p) { info.lastPos = p; });
}

// Runs the event loop for `ms` milliseconds (or until an endFile).
void waitMs(QEventLoop &loop, int ms)
{
    QTimer t;
    t.setSingleShot(true);
    t.setInterval(ms);
    QObject::connect(&t, &QTimer::timeout, &loop, [&] { loop.quit(); });
    t.start();
    loop.exec();
}

// Waits for the final EOF (or timeout): the end quits the loop.
void waitEofPhase(QEventLoop &loop, EofInfo &info, int timeoutMs)
{
    QTimer to;
    to.setSingleShot(true);
    to.setInterval(timeoutMs);
    QObject::connect(&to, &QTimer::timeout, &loop,
                     [&] {
                         info.timedOut = true;
                         loop.quit();
                     });
    to.start();
    loop.exec();
}

void report(const char *label, bool ok, const char *extra)
{
    std::fprintf(stderr, "SELFTEST ffmpeg %-22s -> %s%s\n", label,
                 ok ? "OK" : "FAIL", extra);
}

// Builds a multi-GOP H.264 MP4 by repeating `srcPath` packets with shifted
// timestamps (keyframes at 0s, 1s, 2s, ...). Uses only mov demuxer + mp4 muxer.
bool buildMultiGopVideo(const QString &srcPath, const QString &dstPath,
                        int repeats)
{
    AVFormatContext *in = nullptr;
    if (avformat_open_input(&in, srcPath.toUtf8().constData(), nullptr,
                            nullptr) < 0)
        return false;
    if (avformat_find_stream_info(in, nullptr) < 0) {
        avformat_close_input(&in);
        return false;
    }
    const int vs =
        av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vs < 0) {
        avformat_close_input(&in);
        return false;
    }
    const AVStream *inSt = in->streams[vs];
    const int64_t clipDur = inSt->duration > 0
        ? inSt->duration
        : av_rescale_q(AV_TIME_BASE, AV_TIME_BASE_Q, inSt->time_base);

    QVector<AVPacket *> pkts;
    AVPacket *pkt = av_packet_alloc();
    while (av_read_frame(in, pkt) >= 0) {
        if (pkt->stream_index == vs) {
            AVPacket *copy = av_packet_clone(pkt);
            if (copy)
                pkts.append(copy);
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);

    AVFormatContext *out = nullptr;
    if (avformat_alloc_output_context2(&out, nullptr, "mp4",
                                       dstPath.toUtf8().constData()) < 0 ||
        !out) {
        for (AVPacket *p : pkts)
            av_packet_free(&p);
        avformat_close_input(&in);
        return false;
    }
    AVStream *outSt = avformat_new_stream(out, nullptr);
    if (!outSt || avcodec_parameters_copy(outSt->codecpar, inSt->codecpar) < 0) {
        for (AVPacket *p : pkts)
            av_packet_free(&p);
        avformat_free_context(out);
        avformat_close_input(&in);
        return false;
    }
    outSt->codecpar->codec_tag = 0;
    outSt->time_base = inSt->time_base;

    if (!(out->oformat->flags & AVFMT_NOFILE) &&
        avio_open(&out->pb, dstPath.toUtf8().constData(), AVIO_FLAG_WRITE) < 0) {
        for (AVPacket *p : pkts)
            av_packet_free(&p);
        avformat_free_context(out);
        avformat_close_input(&in);
        return false;
    }
    if (avformat_write_header(out, nullptr) < 0) {
        for (AVPacket *p : pkts)
            av_packet_free(&p);
        if (!(out->oformat->flags & AVFMT_NOFILE))
            avio_closep(&out->pb);
        avformat_free_context(out);
        avformat_close_input(&in);
        return false;
    }

    for (int rep = 0; rep < repeats; ++rep) {
        const int64_t off = static_cast<int64_t>(rep) * clipDur;
        for (const AVPacket *srcPkt : pkts) {
            AVPacket *wp = av_packet_clone(srcPkt);
            if (!wp)
                continue;
            wp->stream_index = outSt->index;
            if (wp->pts != AV_NOPTS_VALUE)
                wp->pts += off;
            if (wp->dts != AV_NOPTS_VALUE)
                wp->dts += off;
            av_packet_rescale_ts(wp, inSt->time_base, outSt->time_base);
            av_interleaved_write_frame(out, wp);
            av_packet_free(&wp);
        }
    }
    av_write_trailer(out);
    for (AVPacket *p : pkts)
        av_packet_free(&p);
    if (!(out->oformat->flags & AVFMT_NOFILE))
        avio_closep(&out->pb);
    avformat_free_context(out);
    avformat_close_input(&in);
    return true;
}

// Builds a silent AAC M4A file of `seconds` duration using FFmpeg's native AAC
// encoder + mp4 muxer (both enabled in the vendored i686 build).
bool buildSilentAacM4a(const QString &dstPath, double seconds)
{
    const AVCodec *enc = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!enc)
        return false;
    AVFormatContext *out = nullptr;
    if (avformat_alloc_output_context2(&out, nullptr, "mp4",
                                       dstPath.toUtf8().constData()) < 0 ||
        !out)
        return false;
    AVStream *st = avformat_new_stream(out, nullptr);
    AVCodecContext *cc = avcodec_alloc_context3(enc);
    if (!st || !cc) {
        avcodec_free_context(&cc);
        avformat_free_context(out);
        return false;
    }
    cc->sample_rate = 44100;
    cc->sample_fmt = AV_SAMPLE_FMT_FLTP;
    cc->bit_rate = 64000;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
    av_channel_layout_default(&cc->ch_layout, 2);
#else
    cc->channels = 2;
    cc->channel_layout = AV_CH_LAYOUT_STEREO;
#endif
    cc->time_base = AVRational{ 1, cc->sample_rate };
    if (out->oformat->flags & AVFMT_GLOBALHEADER)
        cc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(cc, enc, nullptr) < 0 ||
        avcodec_parameters_from_context(st->codecpar, cc) < 0) {
        avcodec_free_context(&cc);
        avformat_free_context(out);
        return false;
    }
    st->time_base = cc->time_base;
    if (!(out->oformat->flags & AVFMT_NOFILE) &&
        avio_open(&out->pb, dstPath.toUtf8().constData(), AVIO_FLAG_WRITE) < 0) {
        avcodec_free_context(&cc);
        avformat_free_context(out);
        return false;
    }
    if (avformat_write_header(out, nullptr) < 0) {
        if (!(out->oformat->flags & AVFMT_NOFILE))
            avio_closep(&out->pb);
        avcodec_free_context(&cc);
        avformat_free_context(out);
        return false;
    }

    AVFrame *f = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    const int frameSamples = cc->frame_size > 0 ? cc->frame_size : 1024;
    f->nb_samples = frameSamples;
    f->format = cc->sample_fmt;
    f->sample_rate = cc->sample_rate;
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(57, 28, 100)
    av_channel_layout_copy(&f->ch_layout, &cc->ch_layout);
#else
    f->channels = cc->channels;
    f->channel_layout = cc->channel_layout;
#endif
    av_frame_get_buffer(f, 0);
    for (int ch = 0; ch < 2; ++ch) {
        if (f->data[ch])
            std::memset(f->data[ch], 0,
                        static_cast<size_t>(frameSamples) * sizeof(float));
    }

    const int64_t targetSamples = static_cast<int64_t>(seconds * cc->sample_rate);
    int64_t pts = 0;
    while (pts < targetSamples) {
        f->pts = pts;
        pts += frameSamples;
        if (avcodec_send_frame(cc, f) >= 0) {
            while (avcodec_receive_packet(cc, pkt) == 0) {
                av_packet_rescale_ts(pkt, cc->time_base, st->time_base);
                pkt->stream_index = st->index;
                av_interleaved_write_frame(out, pkt);
                av_packet_unref(pkt);
            }
        }
    }
    avcodec_send_frame(cc, nullptr);
    while (avcodec_receive_packet(cc, pkt) == 0) {
        av_packet_rescale_ts(pkt, cc->time_base, st->time_base);
        pkt->stream_index = st->index;
        av_interleaved_write_frame(out, pkt);
        av_packet_unref(pkt);
    }
    av_write_trailer(out);
    av_frame_free(&f);
    av_packet_free(&pkt);
    if (!(out->oformat->flags & AVFMT_NOFILE))
        avio_closep(&out->pb);
    avcodec_free_context(&cc);
    avformat_free_context(out);
    return true;
}

} // namespace

bool ffmpegSelfTest()
{
    QTemporaryDir tmp;
    if (!tmp.isValid()) {
        std::fprintf(stderr, "SELFTEST ffmpeg -> no se pudo crear tmpdir\n");
        return false;
    }

    int failures = 0;

    // --- base case per clip (demux->decode->swscale chain) ---
    for (const Clip &clip : kClips) {
        // AV1 in builds without a software decoder (i686 package): impossible
        // to decode (see av1SoftwareDecodable). On x86 the app does not use it.
        if (std::strcmp(clip.codec, "av1") == 0 && !av1SoftwareDecodable()) {
            std::fprintf(stderr,
                         "SELFTEST ffmpeg %-22s -> skip (sin decoder AV1 de "
                         "software en este build)\n",
                         clip.file);
            continue;
        }
        const QString outPath = extractClip(tmp, clip.resource, clip.file);
        if (outPath.isEmpty()) {
            std::fprintf(stderr, "SELFTEST ffmpeg -> falta %s\n",
                         clip.resource);
            ++failures;
            continue;
        }

        FfmpegBackend be;
        be.setBenchMode(true); // no audio sink, no render, just count
        QEventLoop loop;
        EofInfo info;
        watch(be, loop, info);
        be.playUrl(outPath, 0.0, QString());
        waitEofPhase(loop, info, 15000);

        const int frames = be.framesDecoded();
        const QSize size = be.videoSize();
        const int maxH = be.probeMaxVideoHeight();
        const bool ok = !info.timedOut &&
                        info.reason == PlaybackBackend::EndReason::Eof &&
                        frames > 0 &&
                        be.videoCodec() == QLatin1String(clip.codec) &&
                        size.width() > 0 && size.height() > 0 && maxH > 0;
        char buf[96];
        std::snprintf(buf, sizeof buf, " (hw=%s)",
                      be.hwdecCurrent().toUtf8().constData());
        report(clip.file, ok, buf);
        if (!ok)
            ++failures;
        be.shutdown();
    }

    // --- fine sync (Phase 3) on h264.mp4 ---
    const QString h264 = extractClip(tmp, kClips[2].resource, kClips[2].file);
    if (h264.isEmpty()) {
        std::fprintf(stderr, "SELFTEST ffmpeg -> falta %s\n",
                     kClips[2].resource);
        ++failures;
    } else {
        // Hot SEEK: seek to 50% and check that it ends with a natural EOF
        // having advanced past the target.
        {
            FfmpegBackend be;
            be.setBenchMode(true);
            QEventLoop loop;
            EofInfo info;
            watch(be, loop, info);
            be.playUrl(h264, 0.0, QString());
            waitMs(loop, 400); // let the clip duration arrive
            const double target =
                info.duration > 0 ? info.duration / 2 : 0.4;
            be.seek(target);
            waitEofPhase(loop, info, 10000);
            const bool ok = !info.timedOut &&
                            info.reason == PlaybackBackend::EndReason::Eof &&
                            be.framesDecoded() > 0 &&
                            info.lastPos >= target - 0.3;
            char buf[96];
            std::snprintf(buf, sizeof buf,
                          " (target=%.2f pos=%.2f frames=%d)", target,
                          info.lastPos, be.framesDecoded());
            report("seek en caliente", ok, buf);
            be.shutdown();
            if (!ok)
                ++failures;
        }

        // PAUSE/resume: freeze ~350 ms halfway and check that playback ends
        // with a natural EOF (the clock does not rewind).
        {
            FfmpegBackend be;
            be.setBenchMode(true);
            QEventLoop loop;
            EofInfo info;
            watch(be, loop, info);
            be.playUrl(h264, 0.0, QString());
            QTimer pauseT;
            pauseT.setSingleShot(true);
            pauseT.setInterval(250);
            QObject::connect(&pauseT, &QTimer::timeout, &be,
                             [&] { be.setPaused(true); });
            QTimer resumeT;
            resumeT.setSingleShot(true);
            resumeT.setInterval(600);
            QObject::connect(&resumeT, &QTimer::timeout, &be,
                             [&] { be.setPaused(false); });
            pauseT.start();
            resumeT.start();
            waitEofPhase(loop, info, 10000);
            const bool ok = !info.timedOut &&
                            info.reason == PlaybackBackend::EndReason::Eof &&
                            be.framesDecoded() > 0 &&
                            be.videoSize().width() > 0;
            char buf[80];
            std::snprintf(buf, sizeof buf, " (frames=%d)", be.framesDecoded());
            report("pausa/reanuda", ok, buf);
            be.shutdown();
            if (!ok)
                ++failures;
        }

        // External audio (edge mode) + mid-GOP seek (keyframe at 2.0s, seek to
        // 2.6s > kFrameBehindToleranceSec) + comma-decimal LC_NUMERIC HLS.
        const QString video6s = tmp.filePath(QStringLiteral("video6s.mp4"));
        const QString audio6s = tmp.filePath(QStringLiteral("audio6s.m4a"));
        if (!buildMultiGopVideo(h264, video6s, 6) ||
            !buildSilentAacM4a(audio6s, 6.0)) {
            report("audio externo / seek", false, " (no se pudo generar clip 6s)");
            ++failures;
        } else {
            // 1) External audio playback (extAudio = true).
            {
                FfmpegBackend be;
                be.setBenchMode(true);
                QEventLoop loop;
                EofInfo info;
                watch(be, loop, info);
                be.playUrl(video6s, 0.0, audio6s);
                waitEofPhase(loop, info, 10000);
                const bool ok = !info.timedOut &&
                                info.reason == PlaybackBackend::EndReason::Eof &&
                                be.hasActiveAudio() &&
                                be.framesDecoded() >= 50 &&
                                info.lastPos >= 5.0;
                char buf[96];
                std::snprintf(buf, sizeof buf,
                              " (audio=%d frames=%d pos=%.2f)",
                              be.hasActiveAudio() ? 1 : 0, be.framesDecoded(),
                              info.lastPos);
                report("audio externo", ok, buf);
                be.shutdown();
                if (!ok)
                    ++failures;
            }

            // 2) Mid-GOP seek (keyframe at 2.0s, target 2.6s): preroll +
            // audioClockBase sync must decode frames after seek instead of
            // dropping every frame forever.
            {
                FfmpegBackend be;
                be.setBenchMode(true);
                QEventLoop loop;
                EofInfo info;
                watch(be, loop, info);
                bool sought = false;
                int framesAtSeek = 0;
                QObject::connect(
                    &be, &PlaybackBackend::videoWidthUpdated, &loop,
                    [&](qint64) {
                        if (!sought) {
                            sought = true;
                            framesAtSeek = be.framesDecoded();
                            be.seek(2.6);
                        }
                    });
                be.playUrl(video6s, 0.0, audio6s);
                waitEofPhase(loop, info, 10000);
                const int framesAfter = be.framesDecoded() - framesAtSeek;
                const bool ok = sought && !info.timedOut &&
                                info.reason == PlaybackBackend::EndReason::Eof &&
                                be.hasActiveAudio() &&
                                framesAfter >= 25 &&
                                info.lastPos >= 5.0;
                char buf[96];
                std::snprintf(buf, sizeof buf,
                              " (after=%d pos=%.2f audio=%d)", framesAfter,
                              info.lastPos, be.hasActiveAudio() ? 1 : 0);
                report("seek mid-GOP", ok, buf);
                be.shutdown();
                if (!ok)
                    ++failures;
            }
        }

        // 3) Fractional #EXTINF HLS under comma-decimal LC_NUMERIC locale.
        {
            const QString hlsPath = tmp.filePath(QStringLiteral("frac.m3u8"));
            QFile m3u(hlsPath);
            if (m3u.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                m3u.write("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:2\n"
                          "#EXTINF:1.500,\nh264.mp4\n"
                          "#EXTINF:1.500,\nh264.mp4\n"
                          "#EXTINF:1.500,\nh264.mp4\n"
                          "#EXTINF:1.500,\nh264.mp4\n"
                          "#EXT-X-ENDLIST\n");
                m3u.close();
            }
            const char *prevLoc = std::setlocale(LC_NUMERIC, nullptr);
            const QByteArray savedLoc = prevLoc ? QByteArray(prevLoc) : QByteArray("C");
            for (const char *loc : { "es_ES.UTF-8", "es_PE.UTF-8", "de_DE.UTF-8",
                                     "fr_FR.UTF-8" }) {
                if (std::setlocale(LC_NUMERIC, loc))
                    break;
            }
            FfmpegBackend be;
            be.setBenchMode(true);
            QEventLoop loop;
            EofInfo info;
            watch(be, loop, info);
            be.playUrl(hlsPath, 0.0, QString());
            waitEofPhase(loop, info, 10000);
            const bool ok = !info.timedOut &&
                            info.reason == PlaybackBackend::EndReason::Eof &&
                            info.duration >= 5.5;
            char buf[80];
            std::snprintf(buf, sizeof buf, " (dur=%.2f)", info.duration);
            report("HLS locale coma", ok, buf);
            be.shutdown();
            std::setlocale(LC_NUMERIC, savedLoc.constData());
            if (!ok)
                ++failures;
        }
    }

    report("ffmpeg (global)", failures == 0, "");
    return failures == 0;
}

#else // !NEVERTUBE_HAS_FFMPEG_BACKEND

// Build without FFmpeg (e.g. x64 Linux without libav): skip, not a failure.
bool ffmpegSelfTest()
{
    std::fprintf(stderr,
                 "SELFTEST ffmpeg -> skip (FFmpeg no compilado en este build)\n");
    return true;
}

#endif