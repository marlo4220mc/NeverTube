#include "subtitle_overlay.h"

#include <QNetworkReply>
#include <QEvent>
#include "../debug.h"
#include <QPainter>
#include <QPainterPath>
#include <QRegularExpression>
#include <QStringList>
#include <QFontMetrics>

// ─────────────────────────────────────────────────────────────────────────────
// WebVTT parser — pure, so --selftest-subtitles can cover it offline.
// Handles the subset YouTube delivers.
// ─────────────────────────────────────────────────────────────────────────────

static double parseVttTimeMs(const QStringRef &token)
{
    // Accepts "HH:MM:SS.mmm", "MM:SS.mmm" and "SS.mmm".
    const QStringList parts = token.toString().split(QLatin1Char('.'));
    if (parts.size() < 2)
        return -1.0;
    double ms = parts.at(1).leftJustified(3, QLatin1Char('0')).left(3).toDouble();
    const QStringList hms = parts.at(0).split(QLatin1Char(':'));
    double secs = 0.0;
    for (const QString &p : hms)
        secs = secs * 60.0 + p.trimmed().toDouble();
    return secs * 1000.0 + ms;
}

namespace vtt {

QVector<Cue> parse(const QByteArray &data)
{
    const QString text = QString::fromUtf8(data);
    const QStringList lines = text.split(QLatin1Char('\n'));

    // Regex to detect a cue-timing line: "HH:MM:SS.mmm --> HH:MM:SS.mmm ..."
    // We accept optional settings after the arrow.
    static const QRegularExpression reTiming(
        QStringLiteral("^(\\S+)\\s+-->\\s+(\\S+)"));

    QVector<Cue> result;
    Cue cur;
    bool inCue = false;
    QStringList cueLines;

    auto flushCue = [&]() {
        if (!inCue)
            return;
        inCue = false;
        if (!cueLines.isEmpty()) {
            // YouTube's WebVTT marks the instant each fragment is spoken
            // (`<00:00:01.500><c> word</c>`), so the caption is "built up" word
            // by word. Walk the cue keeping those marks: text before the first
            // mark belongs to the cue start, the text after each mark belongs to
            // that time. Formatting tags (`<c>`, `<b>`, …) are dropped; spacing
            // inside the fragments is preserved so the pieces join seamlessly.
            QVector<CueSegment> segs;
            double atMs = cur.startMs;
            QString buf;
            auto flushSeg = [&]() {
                if (!buf.isEmpty()) {
                    CueSegment seg;
                    seg.startMs = atMs;
                    seg.text = buf;
                    segs.append(seg);
                    buf.clear();
                }
            };
            for (int li = 0; li < cueLines.size(); ++li) {
                if (li > 0)
                    buf += QLatin1Char(' ');  // join cue lines with one space
                const QString &l = cueLines.at(li);
                for (int i = 0; i < l.size();) {
                    if (l.at(i) == QLatin1Char('<')) {
                        const int close = l.indexOf(QLatin1Char('>'), i);
                        if (close < 0)
                            break;
                        const QString tag = l.mid(i + 1, close - i - 1).trimmed();
                        const double t = parseVttTimeMs(QStringRef(&tag));
                        if (t >= 0.0) {
                            flushSeg();
                            atMs = t;
                        }
                        i = close + 1;
                    } else {
                        buf += l.at(i);
                        ++i;
                    }
                }
            }
            flushSeg();
            if (!segs.isEmpty()) {
                QString full;
                for (const CueSegment &s : segs)
                    full += s.text;
                cur.text = full.simplified();
                cur.segments = segs;
                result.append(cur);
            }
        }
        cueLines.clear();
    };

    for (const QString &raw : lines) {
        const QString line = raw.trimmed();

        if (inCue) {
            if (line.isEmpty()) {
                flushCue();
            } else {
                cueLines << line;
            }
            continue;
        }

        // Look for a timing line.
        const QRegularExpressionMatch m = reTiming.match(line);
        if (m.hasMatch()) {
            flushCue();
            cur.startMs = parseVttTimeMs(m.capturedRef(1));
            cur.endMs   = parseVttTimeMs(m.capturedRef(2));
            if (cur.startMs >= 0 && cur.endMs > cur.startMs) {
                inCue = true;
                cueLines.clear();
            }
        }
    }
    flushCue();
    return result;
}

int cueAt(const QVector<Cue> &cues, double posMs)
{
    for (int i = 0; i < cues.size(); ++i) {
        if (posMs >= cues.at(i).startMs && posMs < cues.at(i).endMs)
            return i;
    }
    return -1;
}

QString visibleTextAt(const Cue &cue, double posMs)
{
    // Without per-word marks the whole cue is shown at once. With them, only the
    // fragments already spoken are shown, in order — the caption "builds up".
    if (cue.segments.isEmpty())
        return cue.text;
    QString shown;
    for (const CueSegment &s : cue.segments) {
        if (s.startMs > posMs)
            break;              // segments are in chronological order
        shown += s.text;
    }
    return shown.simplified();
}

QVector<QString> wrapText(const QString &text, int maxWidth,
                          const std::function<int(const QString &)> &advance)
{
    QVector<QString> lines;
    const QString simplified = text.simplified();
    if (simplified.isEmpty())
        return lines;
    if (maxWidth <= 0) {
        lines.append(simplified);
        return lines;
    }

    const QStringList words =
        simplified.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    QString cur;
    auto flush = [&]() {
        if (!cur.isEmpty()) {
            lines.append(cur);
            cur.clear();
        }
    };

    for (const QString &word : words) {
        // A word that cannot fit even on its own line: break it by characters
        // (StaticLayout's WrapAtWordBoundaryOrAnywhere) so nothing is lost.
        if (advance(word) > maxWidth) {
            flush();
            QString piece;
            for (const QChar ch : word) {
                const QString next = piece + ch;
                if (!piece.isEmpty() && advance(next) > maxWidth) {
                    lines.append(piece);
                    piece = ch;
                } else {
                    piece = next;
                }
            }
            cur = piece;
            continue;
        }
        const QString candidate =
            cur.isEmpty() ? word : cur + QLatin1Char(' ') + word;
        if (!cur.isEmpty() && advance(candidate) > maxWidth) {
            lines.append(cur);
            cur = word;
        } else {
            cur = candidate;
        }
    }
    flush();
    return lines;
}

QVector<QString> splitTwoLines(const QString &text, int maxWidth,
                               const std::function<int(const QString &)> &advance)
{
    const QStringList words =
        text.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (words.isEmpty())
        return {};
    if (words.size() == 1)
        return {words.at(0), QString()};

    const int n = words.size();
    auto line = [&words](int from, int to) {
        return QStringList(words.mid(from, to - from)).join(QLatin1Char(' '));
    };
    // First half keeps the extra word when the count is odd ("the first half").
    const int ideal = (n + 1) / 2;

    // Search outwards from the ideal break (as even as possible) for the first
    // one where BOTH lines fit the width. With no usable width constraint, the
    // pure midpoint is used.
    if (maxWidth <= 0)
        return {line(0, ideal), line(ideal, n)};

    for (int d = 0; d < n; ++d) {
        for (int sign = -1; sign <= 1; sign += 2) {
            const int k = ideal + d * sign;
            if (k < 1 || k >= n)
                continue;
            if (advance(line(0, k)) <= maxWidth
                && advance(line(k, n)) <= maxWidth)
                return {line(0, k), line(k, n)};
        }
    }

    // Nothing fit in two lines: use the most balanced break by width, which is
    // still exactly two lines.
    int best = ideal;
    int bestMax = -1;
    for (int k = 1; k < n; ++k) {
        const int w = qMax(advance(line(0, k)), advance(line(k, n)));
        if (bestMax < 0 || w < bestMax) {
            bestMax = w;
            best = k;
        }
    }
    return {line(0, best), line(best, n)};
}

int captionFontPx(int width, int height)
{
    // YouTube (Android SubtitleWindowView.l()) sizes captions at 6.25% of the
    // shorter side in landscape / 5.56% in portrait, but that reads too large
    // here; we sit a bit under it (≈1/24 landscape, ≈1/26 portrait), never
    // below 12 px.
    const int shortSide = qMin(width, height);
    const int px = (width < height) ? shortSide / 26 : shortSide / 24;
    return qMax(12, px);
}

double captionScaleForSize(const QString &size)
{
    if (size == QLatin1String("small"))
        return 0.85;
    if (size == QLatin1String("large"))
        return 1.2;
    return 1.0;   // "normal" and anything unknown
}

int captionWrapWidth(int width, int height)
{
    if (width <= 0 || height <= 0)
        return qMax(1, width);
    const int shortSide = qMin(width, height);
    // YouTube's own caption font: 6.25% of the shorter side in landscape,
    // 5.56% (1/18) in portrait.
    const double ytFont = (width < height) ? shortSide / 18.0
                                           : shortSide * 0.0625;
    const double ourFont = captionFontPx(width, height);
    if (ytFont <= 0.0)
        return width;
    // Same characters per line as YouTube => same line breaks / line count.
    const int w = int(width * (ourFont / ytFont));
    return qBound(1, w, width);
}

}  // namespace vtt

// ─────────────────────────────────────────────────────────────────────────────

SubtitleOverlay::SubtitleOverlay(QWidget *parent)
    : QWidget(parent)
{
    setAttribute(Qt::WA_TransparentForMouseEvents);
    setAttribute(Qt::WA_TranslucentBackground);
    setStyleSheet(QStringLiteral("background: transparent;"));
    if (parent)
        parent->installEventFilter(this);

    m_timer.setInterval(100);
    connect(&m_timer, &QTimer::timeout, this, &SubtitleOverlay::onTick);
}

void SubtitleOverlay::loadUrl(const QString &url, const QString &fallbackUrl)
{
    m_cues.clear();
    m_activeCue = -1;
    m_currentText.clear();
    m_fullText.clear();
    m_fallbackUrl = fallbackUrl;
    m_timer.stop();
    update();

    QNetworkRequest req(url);
    req.setRawHeader("Accept-Language", "es-ES,es;q=0.9");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);
    QNetworkReply *reply = m_nam.get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply, url]() {
        reply->deleteLater();
        bool ok = (reply->error() == QNetworkReply::NoError);
        if (ok) {
            m_cues = vtt::parse(reply->readAll());
        } else if (!m_fallbackUrl.isEmpty() && m_fallbackUrl != url) {
            // Translation was rate-limited (YouTube 429): fall back to the
            // original track so subtitles still show. Do not hammer the
            // translated endpoint again — that makes the block worse.
            const QString fallback = m_fallbackUrl;
            m_fallbackUrl.clear();
            NT_DEBUG("E2E SubtitleOverlay translated failed, falling back\n");
            loadUrl(fallback);
            return;
        }
        NT_DEBUG("E2E SubtitleOverlay download ok=%d cues=%d\n", int(ok), int(m_cues.size()));
        emit downloadFinished(ok);
        if (ok && m_show && !m_cues.isEmpty())
            m_timer.start();
    });
}

void SubtitleOverlay::clear()
{
    m_timer.stop();
    m_cues.clear();
    m_activeCue = -1;
    m_currentText.clear();
    m_fullText.clear();
    m_show = false;
    setVisible(false);
}

void SubtitleOverlay::setVisible(bool v)
{
    m_show = v;
    if (!v) {
        m_timer.stop();
        m_activeCue = -1;
        m_currentText.clear();
        m_fullText.clear();
        update();
        QWidget::setVisible(false);
        return;
    }
    QWidget::setVisible(true);
    if (!m_cues.isEmpty())
        m_timer.start();
}

void SubtitleOverlay::setPosition(double positionSecs)
{
    m_posMs = positionSecs * 1000.0;
    // Do not call onTick here: the timer drives updates so we don't do
    // extra work on every position signal from the player.
}

void SubtitleOverlay::setCaptionFontScale(double scale)
{
    if (scale <= 0.0 || qFuzzyCompare(scale, m_fontScale))
        return;
    m_fontScale = scale;
    update();
}

void SubtitleOverlay::setCaptionBackground(bool on)
{
    if (on == m_background)
        return;
    m_background = on;
    update();
}

void SubtitleOverlay::onTick()
{
    const int idx = vtt::cueAt(m_cues, m_posMs);
    m_activeCue = idx;
    const QString full = (idx >= 0) ? m_cues.at(idx).text : QString();
    // Reveal only the fragments whose spoken time has arrived (YouTube marks
    // every word), so the caption builds up while the speaker talks instead of
    // appearing whole.
    const QString shown = (idx >= 0)
        ? vtt::visibleTextAt(m_cues.at(idx), m_posMs) : QString();
    if (full == m_fullText && shown == m_currentText)
        return;                     // nothing new to show — skip the repaint
    m_fullText = full;
    m_currentText = shown;
    update();
}

void SubtitleOverlay::paintEvent(QPaintEvent *)
{
    if (m_currentText.isEmpty())
        return;

    QPainter p(this);
    p.setRenderHint(QPainter::TextAntialiasing);
    p.setRenderHint(QPainter::Antialiasing);

    QFont f = font();
    f.setPixelSize(qMax(1, int(vtt::captionFontPx(width(), height())
                              * m_fontScale)));
    f.setBold(false);
    p.setFont(f);

    const QFontMetrics fm(f);
    const int px = f.pixelSize();

    // Fixed two-line layout: line 1 = the first half of the cue (the "older",
    // already-spoken words), line 2 = the second half (the words being spoken).
    // Split once on the FULL cue so the layout is stable, then reveal the
    // spoken prefix across both slots.
    const int availW = vtt::captionWrapWidth(width(), height());
    const QVector<QString> lines = vtt::splitTwoLines(
        m_fullText, availW,
        [&fm](const QString &s) { return fm.horizontalAdvance(s); });
    if (lines.isEmpty() || lines.at(0).isEmpty())
        return;

    const QString line1 = lines.at(0);
    const QString line2 = lines.size() > 1 ? lines.at(1) : QString();

    // Reveal: m_currentText is a prefix of the full text, so line 1 shows the
    // visible slice of its own text and line 2 the rest (the +1 is the joining
    // space between the two halves).
    const int visLen = m_currentText.length();
    const int vis1 = qBound(0, visLen, line1.length());
    const int vis2 = qBound(0, visLen - (line1.length() + 1), line2.length());

    const int lineH = fm.height();
    const int gap = qMax(2, px / 6);
    const int bottomMargin = height() / 12;
    const int pad = qMax(2, px / 8);
    // Bottom-anchored, both slots reserved: line 1 always sits directly above
    // line 2, so the block never jumps while it fills in.
    const int top1 = height() - bottomMargin - 2 * lineH - gap;
    const int top2 = height() - bottomMargin - lineH;

    auto drawLine = [&](const QString &full, int vis, int top) {
        QString shown = (vis > 0) ? full.left(vis) : QString();
        while (shown.endsWith(QLatin1Char(' ')))
            shown.chop(1);                  // no dangling space
        if (shown.isEmpty())
            return;
        const int textW = fm.horizontalAdvance(shown);
        const int x = (width() - textW) / 2;

        if (m_background) {
            // Optional (settings): light black box per line, like YouTube's
            // background style.
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(8, 8, 8, 150));
            const int radius = qMax(2, px / 10);
            p.drawRoundedRect(
                QRect(x - pad, top - pad, textW + 2 * pad, lineH + 2 * pad),
                radius, radius);
            p.setBrush(Qt::NoBrush);
        }

        // White text so it stays readable on any video. With the background box
        // ON we just add a light drop shadow. With the box OFF we use YouTube's
        // own "outline" edge style: a black outline around each glyph, stroke
        // width = font size / 16 (APK `athc`: this.p = 0.0625f * textSize), drawn
        // under the white fill.
        if (!m_background) {
            QPainterPath path;
            path.addText(x, top + fm.ascent(), f, shown);
            QPen pen(Qt::black);
            pen.setWidthF(qMax(1.0, px / 16.0));   // YouTube: textSize * 0.0625
            pen.setJoinStyle(Qt::RoundJoin);
            p.setPen(pen);
            p.setBrush(Qt::NoBrush);
            p.drawPath(path);
            p.setPen(Qt::NoPen);
            p.setBrush(Qt::white);
            p.drawPath(path);
            p.setBrush(Qt::NoBrush);
            return;
        }

        const int so = qMax(1, px / 16);
        p.setPen(QColor(0, 0, 0, 165));
        p.drawText(x + so, top + fm.ascent() + so, shown);

        p.setPen(Qt::white);
        p.drawText(x, top + fm.ascent(), shown);
    };

    drawLine(line1, vis1, top1);
    drawLine(line2, vis2, top2);
}

// ─────────────────────────────────────────────────────────────────────────────

bool SubtitleOverlay::eventFilter(QObject *obj, QEvent *ev)
{
    if (obj == parent() && ev->type() == QEvent::Resize) {
        if (auto *pw = qobject_cast<QWidget *>(parentWidget()))
            setGeometry(pw->rect());
    }
    return QWidget::eventFilter(obj, ev);
}
