#pragma once

#include <QColor>
#include <QPainter>
#include <QWidget>

#include "../../models.h"
#include "../theme.h"

namespace nt {

// Thin segmented progress bar over the Shorts surface. It mirrors the phone
// app's ShortsPlayerProgressPresenter: one segment per Short of the reel
// sequence (windowed to kMaxSegments when the feed is longer), the segments
// before the current one filled in the accent, the current one filled up to
// the playback fraction and the rest dimmed.
//
// It is NOT interactive and takes no mouse events: the sequence position is
// not a seek target. Scrubbing a Short is a separate gesture on the video
// surface. Header-only and callback-free, so it needs no moc and no new source
// file.
class ShortsProgressBar : public QWidget
{
public:
    explicit ShortsProgressBar(QWidget *parent = nullptr)
        : QWidget(parent)
    {
        setObjectName(QStringLiteral("shortsProgress"));
        setAttribute(Qt::WA_TranslucentBackground, true);
        setAttribute(Qt::WA_TransparentForMouseEvents, true);
        setFixedHeight(18);
    }

    // `total` Shorts in the reel sequence, `current` index (0-based) and the
    // playback `fraction` (0..1) of the current Short.
    void setSequence(int total, int current, double fraction)
    {
        const int t = qMax(0, total);
        const int c = t > 0 ? qBound(0, current, t - 1) : 0;
        const double f = qBound(0.0, fraction, 1.0);
        if (t == m_total && c == m_current
            && qFuzzyCompare(f + 1.0, m_fraction + 1.0))
            return;
        m_total = t;
        m_current = c;
        m_fraction = f;
        update();
    }

protected:
    void paintEvent(QPaintEvent *) override
    {
        if (m_total <= 0)
            return;
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);
        const ShortsProgressWindow win =
            shortsProgressWindow(m_total, m_current, kMaxSegments);
        const qreal y = (height() - kBarH) / 2.0;
        const qreal gap = 2.0;
        const qreal segW = (width() - gap * (win.count - 1)) / qreal(win.count);
        if (segW <= 0.0)
            return;
        const QColor accent(nt::accentHex());
        const QColor future(255, 255, 255, 64);
        qreal x = 0.0;
        for (int i = 0; i < win.count; ++i) {
            const int feed = win.first + i;
            const QRectF r(x, y, qMax(1.0, segW), kBarH);
            p.setBrush(feed < m_current ? accent : future);
            p.drawRoundedRect(r, kBarH / 2.0, kBarH / 2.0);
            if (feed == m_current && m_fraction > 0.0) {
                QRectF fill = r;
                fill.setWidth(qMax(0.0, r.width() * m_fraction));
                p.setBrush(accent);
                p.drawRoundedRect(fill, kBarH / 2.0, kBarH / 2.0);
            }
            x += segW + gap;
        }
    }

private:
    static constexpr int kMaxSegments = 100;
    static constexpr qreal kBarH = 3.0;
    int m_total = 0;
    int m_current = 0;
    double m_fraction = 0.0;
};

} // namespace nt
