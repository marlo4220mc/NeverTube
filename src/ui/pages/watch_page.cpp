#include "watch_page.h"
#include "../../subtitle_track.h"

#include "../../downloader/download_settings.h"

#include <QApplication>
#include <QAction>
#include <QByteArray>
#include <QClipboard>
#include <QCursor>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QEvent>
#include <QFontMetrics>
#include <QKeyEvent>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>
#include <QPixmap>
#include <QPushButton>
#include <QResizeEvent>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSlider>
#include <QStackedWidget>
#include <QTimer>
#include <QToolTip>
#include <QVBoxLayout>
#include <QWheelEvent>

#include <functional>

#include "../../db/repositories.h"
#include "../../debug.h"
#include "../../stall_watchdog.h"
#include "../../downloader/download_dialog.h"
#include "../../i18n.h"
#include "../../models.h"
#include "../../player_controller.h"
#include "../../playerwidget.h"
#include "../../reels_filter.h"
#include "../../yt.h"
#include "../comment_list.h"
#include "../format.h"
#include "../icons.h"
#include "../player_glyphs.h"
#include "../confirm_dialog.h"
#include "../flow_layout.h"
#include "../row_menu.h"
#include "../subtitle_overlay.h"
#include "../theme.h"
#include "../thumbnail_cache.h"
#include "../video_list_view.h"

// Player menu resolutions, from lowest to highest. SINGLE source of
// truth: the menu indices (m_qualityItems), idxToQuality,
// qualityIndexForHeight and the height requested from Yt come from here. It
// must match the quality options of Settings (settings_page.cpp).
namespace {
const int kQualityHeights[] = {144, 240, 360, 480, 720, 1080, 1440, 2160};
constexpr int kQualityCount =
    static_cast<int>(sizeof(kQualityHeights) / sizeof(kQualityHeights[0]));

// Label for a resolution in the gear menu: appends "HD" to 720p and
// 1080p (and above) and "4K" to 2160p, like YouTube. Single source: used by the
// resolution menu.
// Maximum height of the video area (PlayerContainer). On the page with a
// single scroll, an uncapped video would take width/aspect (768+ px in large
// and maximized windows) and description + "A continuación" would be pushed out
// of view. The cap bites when the aspect cap exceeds 560 px: in small
// windows width/aspect rules and this changes nothing. Pure layout: it does not
// touch render or repaint.
constexpr int kMaxPlayerHeight = 560;

// Rest time before a press over a Short becomes a hold (pause while held),
// following Qt's own press-and-hold feel. Below it the press is still a tap.
constexpr int kShortsHoldMs = 500;

// Video widths below which the control row trims
// elements, from least to most priority (like YouTube: first the volume
// slider, then the clock chip). The sums come from the code, not by eye
// (the iconBtn buttons are 36 px; capsules have 2-4 px margins + 2 px gaps;
// the clock chip ~108 px at 12 px: "0:00 / 18:41" plus 28 QSS padding):
//   transport capsule (prev/play/next)                       120
//   gap                                                        8
//   volume capsule (mute 36 + slider 65)                     115  (< kCtrlWithVolMinW; 40 without slider)
//   gap                                                        8
//   clock chip (one clickable pill)                         ~108  (< kCtrlWithTimeMinW)
//   center stretch (minimum)                                  12
//   right actions capsule (6 buttons)                        234
//   side margins of barLay (2 x 16)                           32
// The capsules stay separated over the bottom gradient scrim; the thresholds
// leave slack so the fixed-width volume slider never clips the capsules.
constexpr int kCtrlWithVolMinW = 640;
constexpr int kCtrlWithTimeMinW = 562;

// Video area inside the overlay. gl1 (the layout that carries the box) used
// contentsMargins 0, so the box took the whole width with no separator. This
// class paints nothing: it only reports that width, which is what decides whether
// the row fits. No Q_OBJECT on purpose so as not to put a class with signals in
// the anonymous namespace: a std::function assigned on the fly.
class OverlayHost : public QWidget
{
public:
    explicit OverlayHost(QWidget *parent = nullptr) : QWidget(parent) {}
    std::function<void(int)> onWidth;

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        if (onWidth)
            onWidth(width());
    }
};
} // namespace

class PlayerContainer : public QWidget
{
public:
    PlayerContainer(PlayerWidget *player, QWidget *overlay, QWidget *parent = nullptr)
        : QWidget(parent)
        , m_overlay(overlay)
        , m_player(player)
    {
        // The background comes from the global QSS (QWidget#playerArea): pure
        // black, not kBg, because it is the letterbox bands' background and it
        // must be truly black so the frame is not noticeable. It used to be an inline setStyleSheet.
        player->setParent(this);
        overlay->setParent(player);
        overlay->setGeometry(player->rect());
        overlay->raise();
        overlay->show();

        m_lay = new QVBoxLayout(this);
        m_lay->setContentsMargins(0, 0, 0, 0);
        m_lay->setSpacing(0);
        m_lay->addWidget(player);

        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        setMinimumHeight(0);
        updateMaxHeight();
    }

    // Returns the PlayerWidget to this area after the mini player (it reparents
    // it and puts it back in the layout; the GL context is preserved because it
    // is the same window). The overlay stays a child of the player.
    void givePlayerBack()
    {
        m_player->setParent(this);
        if (m_lay->indexOf(m_player) < 0)
            m_lay->addWidget(m_player);
        m_player->show();
        m_overlay->setGeometry(m_player->rect());
        m_overlay->raise();
        updateMaxHeight();
    }

    QSize sizeHint() const override
    {
        if (m_aspect > 0.0)
            return QSize(320, qRound(320.0 / m_aspect));
        return QSize(320, 180);
    }

    void setVideoAspect(double aspect)
    {
        if (aspect <= 0.0)
            return;
        m_aspect = aspect;
        updateMaxHeight();
    }

    // Shorts (vertical playback): the area takes the WHOLE page height and
    // its width, instead of the aspect/560 px cap. mpv keeps the video's
    // aspect inside it, so a 9:16 reel comes out centered with black side
    // bands and a landscape window still uses its full height.
    void setFillHeight(bool on)
    {
        if (m_fillHeight == on)
            return;
        m_fillHeight = on;
        if (on) {
            setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
            m_player->setSizePolicy(QSizePolicy::Expanding,
                                    QSizePolicy::Expanding);
        }
        updateMaxHeight();
    }

    // Video-only fullscreen: the absolute height cap does NOT apply (or
    // the video would stay at 560 px with the screen full of black); only the
    // aspect cap rules, which was the original behavior.
    void setFullscreen(bool fullscreen)
    {
        if (m_fullscreen == fullscreen)
            return;
        m_fullscreen = fullscreen;
        updateMaxHeight();
    }

protected:
    void resizeEvent(QResizeEvent *event) override
    {
        QWidget::resizeEvent(event);
        m_overlay->setGeometry(m_player->rect());
        m_overlay->raise();
        updateMaxHeight();
        NT_DEBUG("E2E pc resize %dx%d\n", width(), height());
    }

private:
    void updateMaxHeight()
    {
        if (m_fillHeight) {
            // No height of its own: the page's layout gives it all the
            // viewport (Shorts).
            if (minimumHeight() != 0)
                setMinimumHeight(0);
            if (maximumHeight() != QWIDGETSIZE_MAX)
                setMaximumHeight(QWIDGETSIZE_MAX);
            return;
        }
        if (m_aspect <= 0.0)
            return;
        // The video keeps its ratio and also never exceeds the absolute
        // cap: on large/maximized screens the stretch (3:1) would make the
        // area grow to 3/4 of the window and description + "A continuación"
        // would be left with no space. In small windows the aspect cap
        // (width/aspect) is what rules and this cap changes nothing.
        // In FULLSCREEN the cap does not apply: the video must fill the
        // screen (only its aspect limits it).
        const int h = qRound(width() / m_aspect);
        // In FULLSCREEN the area has NO height of its own: it takes the
        // whole screen and mpv centers the VIDEO inside it (it is the one
        // that knows the aspect and draws the black bands).
        //
        // With a fixed height (width/aspect) the video was in the TOP half
        // of a screen that is not 21:9, and the control bar (a child of the
        // video) was in the middle of the screen instead of at its bottom.
        const int capped = m_fullscreen ? 0 : qMin(h, kMaxPlayerHeight);
        NT_DEBUG("E2E pc aspect=%.3f width=%d maxH=%d curMin=%d curMax=%d\n",
                 m_aspect, width(), capped, minimumHeight(), maximumHeight());
        if (capped == minimumHeight() && capped == maximumHeight())
            return;
        // min = max = cap: inside the page's single scroll the layout must
        // give the video EXACTLY its height (aspect or 560 px), neither stretched
        // by Expanding policies nor shrunk by the scrollable content.
        if (m_fullscreen) {
            setMinimumHeight(0);
            setMaximumHeight(QWIDGETSIZE_MAX);
        } else {
            setMinimumHeight(capped);
            setMaximumHeight(capped);
        }
    }

    QWidget *m_overlay;
    PlayerWidget *m_player;
    QVBoxLayout *m_lay = nullptr;
    double m_aspect = 0.0;
    // Fullscreen (video only): disables the kMaxPlayerHeight cap.
    bool m_fullscreen = false;
    // Shorts: the area fills the page (see setFillHeight).
    bool m_fillHeight = false;
};

// --- Overlay sliders (seek and volume), hand-painted -------------
// QSlider with Qt 5.15 QSS does NOT place the handle well: its center sits ~half
// a width to the LEFT of the real point and the sub-page (the fill) anchors to
// the WIDGET edge, not the track edge. Result at minimum value: the circle
// goes out past the left of the track and a red residue peeks out beside it (the "bit
// of red" at 0:00). Margins do not fix it (the handle offset and the
// fill anchor are coupled); that is why it is painted here, with the SAME
// look as the previous QSS: track #2F2F2F with a 1 px translucent border,
// accent fill and a 12 px white circle. Keys to the painting: the circle's
// center maps between radius and width-radius (it ALWAYS stays fully inside the
// widget) and the fill ends at the LEFT edge of the circle, so at
// 0:00 it measures zero and leaves no red in sight.
class OverlaySlider : public QSlider
{
public:
    explicit OverlaySlider(Qt::Orientation orientation, QWidget *parent = nullptr)
        : QSlider(orientation, parent)
    {
        setMinimumHeight(18);
        setMouseTracking(true);
    }

protected:
    static constexpr qreal kRadius = 6.0; // 12 px circle
    static constexpr qreal kTrackH = 6.0; // track fill

    // X center of the circle for a value: between [radius, width - radius]. Pure
    // function (only depends on the width and the range), shared by the painting and
    // the hover.
    static qreal handleCenterX(int widgetWidth, int value, int vmin, int vmax)
    {
        const int span = vmax - vmin;
        const qreal ratio = span > 0 ? qreal(value - vmin) / qreal(span) : 0.0;
        return kRadius
               + ratio * qMax(qreal(0.0), qreal(widgetWidth) - 2.0 * kRadius);
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);

        const qreal w = qreal(width());
        const qreal cy = qreal(height()) / 2.0;

        // Track: box of 8 px (6 fill + 1 border per side), radius 3,
        // like the previous #ovSeek/#ovVolume QSS.
        const qreal boxW = qMax(1.0, w - 1.0);
        p.setBrush(QColor(255, 255, 255, 71)); // @OVERLAY_EDGE@
        p.drawRoundedRect(QRectF(0.5, cy - 4.0, boxW, 8.0), 3.0, 3.0);
        const QRectF track(1.5, cy - kTrackH / 2.0, qMax(1.0, boxW - 2.0), kTrackH);
        p.setBrush(nt::kHandle);
        p.drawRoundedRect(track, 2.0, 2.0);

        // Fill: from the start of the track to the LEFT edge of the circle (at
        // 0:00, width zero). Discreet when the slider is disabled.
        const qreal cx = handleCenterX(width(), value(), minimum(), maximum());
        const qreal fillEnd = cx - kRadius;
        if (fillEnd > track.left() + 0.5) {
            p.setBrush(isEnabled() ? nt::kAccent : nt::kSelection);
            p.drawRoundedRect(QRectF(track.left(), cy - kTrackH / 2.0,
                                     fillEnd - track.left(), kTrackH),
                              2.0, 2.0);
        }

        // Circle: accent by default (like YouTube's scrubber handle and the
        // redesign mock), white while hovered or dragged so the interaction is
        // loud where the pointer is.
        p.setBrush(!isEnabled() ? nt::kDisabled
                  : (m_handleHot || isSliderDown()) ? nt::kText
                                                    : nt::kAccent);
        p.drawEllipse(QPointF(cx, cy), kRadius, kRadius);
    }

    void enterEvent(QEvent *event) override
    {
        updateHandleHover(mapFromGlobal(QCursor::pos()));
        QSlider::enterEvent(event);
    }

    void leaveEvent(QEvent *event) override
    {
        if (m_handleHot) {
            m_handleHot = false;
            update();
        }
        QSlider::leaveEvent(event);
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        updateHandleHover(event->pos());
        QSlider::mouseMoveEvent(event);
    }

private:
    // The hover only turns on with the cursor OVER the circle (like the
    // `::handle:hover` of the QSS it replaces), not anywhere on the widget.
    void updateHandleHover(const QPoint &pos)
    {
        const qreal cx = handleCenterX(width(), value(), minimum(), maximum());
        const qreal m = kRadius + 2.0;
        const QRectF hr(cx - m, qreal(height()) / 2.0 - m, m * 2.0, m * 2.0);
        const bool hot = hr.contains(QPointF(pos));
        if (hot != m_handleHot) {
            m_handleHot = hot;
            update();
        }
    }

protected:
    bool m_handleHot = false;
};

// Seek slider: a click anywhere on the track seeks there and
// dragging does not fight the position updates while it is held
// down. It emits the sought value (seek trigger) on every change.
// FreeTube / modern player style: full-width bar, loaded demuxer buffer,
// hover pre-seek glow and floating timestamp bubble.
class SeekSlider : public OverlaySlider
{
public:
    explicit SeekSlider(Qt::Orientation orientation, QWidget *parent = nullptr)
        : OverlaySlider(orientation, parent)
    {
        setFixedHeight(16);
        setTracking(true);
    }

    bool isSeeking() const { return m_dragging; }

    void setLive(bool live)
    {
        m_live = live;
        if (live && m_timeBubble)
            m_timeBubble->hide();
    }

    void setBufferedSeconds(double seconds)
    {
        if (qAbs(m_bufferedSeconds - seconds) > 0.5) {
            m_bufferedSeconds = qMax(0.0, seconds);
            update();
        }
    }

    void setTimeBubbleHost(QWidget *host)
    {
        m_bubbleHost = host;
    }

protected:
    static int valueFromPos(const QSlider *slider, int x)
    {
        const qreal w = qMax(qreal(1.0), qreal(slider->width()));
        const qreal r = qBound(qreal(0.0),
                               (qreal(x) - kRadius) / qMax(qreal(1.0), w - 2.0 * kRadius),
                               qreal(1.0));
        return slider->minimum()
               + qRound(qreal(slider->maximum() - slider->minimum()) * r);
    }

    void paintEvent(QPaintEvent *) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setPen(Qt::NoPen);

        const qreal w = qreal(width());
        const qreal cy = qreal(height()) / 2.0;

        const bool active = (m_hovering || m_dragging);
        const qreal trackH = active ? 6.0 : 4.5;
        const qreal handleR = active ? 6.0 : 5.0;

        // Base background track (#FFFFFF with alpha 50)
        const QRectF track(1.0, cy - trackH / 2.0, w - 2.0, trackH);
        p.setBrush(QColor(255, 255, 255, 50));
        p.drawRoundedRect(track, 2.0, 2.0);

        // Buffer / demuxer cache bar (YouTube/FreeTube loaded progress)
        const qreal span = maximum() - minimum();
        if (!m_live && m_bufferedSeconds > 0.0 && span > 0.0) {
            const qreal bufRatio = qBound(0.0, (m_bufferedSeconds - minimum()) / span, 1.0);
            const qreal bufEnd = track.left() + bufRatio * track.width();
            if (bufEnd > track.left() + 0.5) {
                p.setBrush(QColor(255, 255, 255, 90)); // buffer lighter gray
                p.drawRoundedRect(QRectF(track.left(), cy - trackH / 2.0,
                                         bufEnd - track.left(), trackH),
                                  2.0, 2.0);
            }
        }

        // Hover position preview
        if (m_hovering && !m_dragging && !m_live && span > 0.0) {
            const int hoverVal = valueFromPos(this, m_hoverX);
            const qreal hoverRatio = qBound(0.0, qreal(hoverVal - minimum()) / span, 1.0);
            const qreal hoverEnd = track.left() + hoverRatio * track.width();
            if (hoverEnd > track.left() + 0.5) {
                p.setBrush(QColor(255, 255, 255, 45));
                p.drawRoundedRect(QRectF(track.left(), cy - trackH / 2.0,
                                         hoverEnd - track.left(), trackH),
                                  2.0, 2.0);
            }
        }

        // Played fill
        const qreal cx = handleCenterX(width(), value(), minimum(), maximum());
        const qreal fillEnd = cx - handleR;
        if (fillEnd > track.left() + 0.5) {
            p.setBrush(isEnabled() ? nt::kAccent : nt::kSelection);
            p.drawRoundedRect(QRectF(track.left(), cy - trackH / 2.0,
                                     fillEnd - track.left(), trackH),
                              2.0, 2.0);
        }

        // Handle circle
        p.setBrush(!isEnabled() ? nt::kDisabled
                  : (m_handleHot || m_dragging) ? nt::kAccent
                                                : QColor(0xFF, 0xFF, 0xFF));
        p.drawEllipse(QPointF(cx, cy), handleR, handleR);
    }

    void enterEvent(QEvent *event) override
    {
        m_hovering = true;
        update();
        OverlaySlider::enterEvent(event);
    }

    void leaveEvent(QEvent *event) override
    {
        m_hovering = false;
        if (m_timeBubble)
            m_timeBubble->hide();
        update();
        OverlaySlider::leaveEvent(event);
    }

    void hideEvent(QHideEvent *event) override
    {
        m_hovering = false;
        if (m_timeBubble)
            m_timeBubble->hide();
        OverlaySlider::hideEvent(event);
    }

    void mousePressEvent(QMouseEvent *event) override
    {
        if (m_live) {
            event->accept();
            return;
        }
        if (event->button() == Qt::LeftButton) {
            m_dragging = true;
            m_hoverX = event->pos().x();
            updateTimeBubble(event->pos());
            const int v = valueFromPos(this, event->pos().x());
            setValue(v);
            emit sliderMoved(v);
            update();
            event->accept();
            return;
        }
        QSlider::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent *event) override
    {
        m_hovering = true;
        m_hoverX = event->pos().x();
        updateTimeBubble(event->pos());
        update();
        if (m_dragging) {
            const int v = valueFromPos(this, event->pos().x());
            setValue(v);
            emit sliderMoved(v);
            event->accept();
            return;
        }
        OverlaySlider::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent *event) override
    {
        if (m_dragging) {
            m_dragging = false;
            const int v = valueFromPos(this, event->pos().x());
            setValue(v);
            emit sliderMoved(v);
            update();
            event->accept();
            return;
        }
        QSlider::mouseReleaseEvent(event);
    }

    void wheelEvent(QWheelEvent *event) override
    {
        // The seek slider must NOT respond to the mouse wheel (only the volume
        // bar should respond to the wheel).
        event->ignore();
    }

private:
    void updateTimeBubble(const QPoint &pos)
    {
        if (m_live || !m_bubbleHost || maximum() <= minimum()) {
            if (m_timeBubble)
                m_timeBubble->hide();
            return;
        }
        if (!m_timeBubble) {
            m_timeBubble = new QLabel(m_bubbleHost);
            m_timeBubble->setObjectName(QStringLiteral("seekBubble"));
            m_timeBubble->setAttribute(Qt::WA_TransparentForMouseEvents, true);
        }
        const int val = valueFromPos(this, pos.x());
        m_timeBubble->setText(fmtTime(val));
        m_timeBubble->adjustSize();

        const QPoint globalPos = mapToGlobal(pos);
        const QPoint hostPos = m_bubbleHost->mapFromGlobal(globalPos);

        const int bw = m_timeBubble->width();
        const int bh = m_timeBubble->height();
        int bx = hostPos.x() - bw / 2;
        int by = hostPos.y() - bh - 10;

        bx = qBound(6, bx, m_bubbleHost->width() - bw - 6);
        by = qMax(4, by);

        m_timeBubble->move(bx, by);
        m_timeBubble->show();
        m_timeBubble->raise();
    }

    bool m_dragging = false;
    bool m_live = false;
    bool m_hovering = false;
    int m_hoverX = 0;
    double m_bufferedSeconds = 0.0;
    QWidget *m_bubbleHost = nullptr;
    QLabel *m_timeBubble = nullptr;
};

namespace {

// Avatar cropped into a circle for the player's channel row.
// The circular crop of the avatar is nt::circularAvatar (src/ui/icons.*), the
// same one used by the Channel sheet and the Library/Search card. This copy
// also stretched the pixmap to a square (drawing a "KeepAspectRatioByExpanding"
// scaled image into a size x size rect), so a non-square avatar
// came out deformed; the shared one crops the center.

// Channel icon with gap px of separation to the right of the circle, so
// that the name is not glued to the avatar.
QIcon avatarWithGap(const QPixmap &circular, int size, int gap)
{
    QPixmap canvas(size + gap, size);
    canvas.fill(Qt::transparent);
    QPainter p(&canvas);
    p.drawPixmap(0, 0, size, size, circular);
    return QIcon(canvas);
}

// Enables mouse tracking + event filter on a widget and all its children,
// so that WatchPage can show/hide the floating controls.
void enableOverlayTracking(QObject *filterObj, QWidget *root)
{
    if (!root)
        return;
    root->setMouseTracking(true);
    root->installEventFilter(filterObj);
    const auto children = root->findChildren<QWidget *>();
    for (QWidget *w : children) {
        w->setMouseTracking(true);
        w->installEventFilter(filterObj);
    }
}

} // namespace

WatchPage::WatchPage(Yt *yt, PlayerController *player, PlayerWidget *playerWidget,
                     VideoCacheRepo *cache, FavoritesRepo *favorites,
                     StarredRepo *starred, WatchLaterRepo *watchLater,
                     SubscriptionsRepo *subs, SettingsRepo *settings,
                     ThumbnailCache *thumbs, PlaylistsRepo *playlists,
                     QWidget *parent)
    : QWidget(parent)
    , m_yt(yt)
    , m_player(player)
    , m_playerWidget(playerWidget)
    , m_cache(cache)
    , m_favs(favorites)
    , m_starred(starred)
    , m_watchLater(watchLater)
    , m_subs(subs)
    , m_settings(settings)
    , m_thumbs(thumbs)
    , m_playlists(playlists)
{
    // Auto mode: read the saved quality preference (default auto at 360p)
    const QString savedQ = m_settings
                               ? m_settings->getString(QStringLiteral("quality"),
                                                       QStringLiteral("auto"))
                               : QStringLiteral("auto");
    if (savedQ == QStringLiteral("auto")) {
        m_autoQuality = true;
        m_autoHeight = m_settings
                           ? m_settings->getInt(QStringLiteral("quality_auto"), 360)
                           : 360;
    } else {
        m_autoQuality = false;
        int h = savedQ.toInt();
        m_autoHeight = (h > 0) ? h : 360;
    }
    // The menu button/index start at the quality actually requested (Auto =
    // the last memorized one), not at a fixed 720p that deceives.
    m_qualityIndex = qualityIndexForHeight(m_autoHeight);

    auto *splitOuter = new QVBoxLayout(this);
    splitOuter->setContentsMargins(0, 0, 0, 0);
    splitOuter->setSpacing(0);

    m_overlay = new QStackedWidget(this);
    m_overlay->setAttribute(Qt::WA_TranslucentBackground, true);
    // The two "background: transparent" here (the stack and OverlayHost) are NOT
    // theme inlines pending migration: they are structural. The stack has to
    // let the video behind it show through, and OverlayHost is a flat QWidget that
    // only exists to place the control box on top of the video. Moving them
    // to the global QSS does not change a single pixel (they are already "colorless"), and
    // if the selector failed the stack would paint its palette background on top of the video again.
    m_overlay->setStyleSheet(QStringLiteral("background: transparent;"));

    auto *gl = new OverlayHost;
    gl->setStyleSheet(QStringLiteral("background: transparent;"));
    auto *gl1 = new QVBoxLayout(gl);
    // Flush to the bottom of the video: #playerOverlay paints the soft bottom
    // gradient scrim, and the floating pills inside barLay carry the visual
    // separation (YouTube 2025 floating-capsule bar).
    gl1->setContentsMargins(0, 0, 0, 0);
    gl1->setSpacing(0);
    gl1->addStretch(1);

    m_ctrlBar = new QWidget(gl);
    m_ctrlBar->setObjectName(QStringLiteral("playerOverlay"));
    m_ctrlBar->setAttribute(Qt::WA_StyledBackground, true);
    auto *barLay = new QVBoxLayout(m_ctrlBar);
    barLay->setContentsMargins(16, 22, 16, 12);
    barLay->setSpacing(8);

    // Row 1: Full-width seek slider floating over the scrim
    m_ovSeek = new SeekSlider(Qt::Horizontal, m_ctrlBar);
    m_ovSeek->setObjectName(QStringLiteral("ovSeek"));
    m_ovSeek->setCursor(Qt::PointingHandCursor);
    m_ovSeek->setTimeBubbleHost(gl);
    connect(m_ovSeek, &QSlider::sliderMoved, this,
            [this](int value) { m_player->seek(value); });
    barLay->addWidget(m_ovSeek);

    // Row 2: Separate floating translucent capsules (left cluster, open
    // video center, right actions capsule)
    auto *btnRow = new QHBoxLayout;
    btnRow->setContentsMargins(0, 0, 0, 0);
    btnRow->setSpacing(8);

    auto makeCapsule = [](QWidget *parent, int leftMargin, int rightMargin) {
        auto *cap = new QWidget(parent);
        cap->setObjectName(QStringLiteral("ovCapsule"));
        cap->setAttribute(Qt::WA_StyledBackground, true);
        cap->setFixedHeight(40);
        auto *lay = new QHBoxLayout(cap);
        lay->setContentsMargins(leftMargin, 2, rightMargin, 2);
        lay->setSpacing(2);
        return cap;
    };

    auto makeIconBtn = [](QWidget *parent) {
        auto *b = new QPushButton(parent);
        b->setObjectName(QStringLiteral("iconBtn"));
        b->setCursor(Qt::PointingHandCursor);
        b->setFixedSize(36, 36);
        return b;
    };

    // Capsule 1 (left): Transport (Prev, Play, Next)
    QWidget *transportCap = makeCapsule(m_ctrlBar, 4, 4);
    auto *transportLay = static_cast<QHBoxLayout *>(transportCap->layout());

    m_ovPrevBtn = makeIconBtn(transportCap);
    nt::bindTooltip(m_ovPrevBtn, "player.prev");
    connect(m_ovPrevBtn, &QPushButton::clicked, this, [this]() {
        m_player->previous();
    });
    transportLay->addWidget(m_ovPrevBtn);

    m_ovPlayBtn = makeIconBtn(transportCap);
    m_ovPlayBtn->setObjectName(QStringLiteral("ovPlay"));
    nt::bindTooltip(m_ovPlayBtn, "player.playPause");
    connect(m_ovPlayBtn, &QPushButton::clicked, this,
            &WatchPage::onPlayPause);
    transportLay->addWidget(m_ovPlayBtn);

    m_ovNextBtn = makeIconBtn(transportCap);
    nt::bindTooltip(m_ovNextBtn, "player.next");
    connect(m_ovNextBtn, &QPushButton::clicked, this, [this]() {
        if (m_player->hasNext() || m_player->shortsCanRequestNext())
            m_player->next();
    });
    transportLay->addWidget(m_ovNextBtn);
    btnRow->addWidget(transportCap);

    // Capsule 2 (left): Volume (Mute + slider; shrinks to a 40x40 circle when
    // the slider hides on narrow widths)
    QWidget *volCap = makeCapsule(m_ctrlBar, 2, 10);
    auto *volLay = static_cast<QHBoxLayout *>(volCap->layout());

    m_ovMuteBtn = makeIconBtn(volCap);
    nt::bindTooltip(m_ovMuteBtn, "player.mute");
    connect(m_ovMuteBtn, &QPushButton::clicked, this,
            &WatchPage::onToggleMute);
    volLay->addWidget(m_ovMuteBtn);

    m_ovVolume = new OverlaySlider(Qt::Horizontal, volCap);
    m_ovVolume->setObjectName(QStringLiteral("ovVolume"));
    m_ovVolume->setRange(0, m_player->volumeMax());
    m_ovVolume->setValue(int(m_player->volume()));
    m_ovVolume->setSingleStep(5);
    m_ovVolume->setFixedSize(65, 36);
    m_ovVolume->setCursor(Qt::PointingHandCursor);
    connect(m_ovVolume, &QSlider::valueChanged, this, [this](int v) {
        m_player->setVolume(v);
        if (m_settings && v <= 100)
            m_settings->set(QStringLiteral("volume"), QString::number(v));
    });
    volLay->addWidget(m_ovVolume);
    btnRow->addWidget(volCap);

    // Capsule 3 (left): Clickable clock pill ("0:00 / 18:41")
    m_ovTime = new QPushButton(m_ctrlBar);
    m_ovTime->setObjectName(QStringLiteral("ovTime"));
    m_ovTime->setFixedHeight(40);
    m_ovTime->setCursor(Qt::PointingHandCursor);
    m_ovTime->setFocusPolicy(Qt::NoFocus);
    connect(m_ovTime, &QPushButton::clicked, this, [this]() {
        m_showRemaining = !m_showRemaining;
        updateClockChip();
    });
    updateClockChip();
    btnRow->addWidget(m_ovTime);

    // Open center over the video
    btnRow->addStretch(1);

    // Capsule 4 (right): All action buttons grouped in one translucent pill
    QWidget *actionsCap = makeCapsule(m_ctrlBar, 4, 4);
    auto *actionsLay = static_cast<QHBoxLayout *>(actionsCap->layout());

    m_ovShuffleBtn = makeIconBtn(actionsCap);
    nt::bindTooltip(m_ovShuffleBtn, "player.shuffle");
    connect(m_ovShuffleBtn, &QPushButton::clicked, this, [this]() {
        m_player->setShuffle(!m_player->shuffle());
        updateOverlayIcons();
    });
    actionsLay->addWidget(m_ovShuffleBtn);

    m_ovRepeatBtn = makeIconBtn(actionsCap);
    nt::bindTooltip(m_ovRepeatBtn, "player.repeat");
    connect(m_ovRepeatBtn, &QPushButton::clicked, this, [this]() {
        m_player->setRepeat(!m_player->repeat());
        updateOverlayIcons();
    });
    actionsLay->addWidget(m_ovRepeatBtn);

    m_ovSubsBtn = makeIconBtn(actionsCap);
    nt::bindTooltip(m_ovSubsBtn, "player.subtitles");
    connect(m_ovSubsBtn, &QPushButton::clicked, this, [this]() {
        if (!m_subtitleOverlay)
            return;
        if (m_subsVisible) {
            m_subsVisible = false;
            m_subtitleOverlay->setVisible(false);
            updateOverlayIcons();
            return;
        }
        if (!m_pendingSubtitleUrl.isEmpty()) {
            loadPendingSubtitles();
            return;
        }
        m_subsVisible = true;
        m_subtitleOverlay->setVisible(true);
        updateOverlayIcons();
    });
    actionsLay->addWidget(m_ovSubsBtn);

    m_ovPlaylistBtn = makeIconBtn(actionsCap);
    nt::bindTooltip(m_ovPlaylistBtn, "player.addToPlaylist");
    connect(m_ovPlaylistBtn, &QPushButton::clicked, this,
            &WatchPage::showPlaylistMenu);
    actionsLay->addWidget(m_ovPlaylistBtn);

    m_quality = makeIconBtn(actionsCap);
    refreshQualityTooltip();
    connect(m_quality, &QPushButton::clicked, this,
            &WatchPage::toggleQualityMenu);
    actionsLay->addWidget(m_quality);

    m_ovFsBtn = makeIconBtn(actionsCap);
    nt::bindTooltip(m_ovFsBtn, "player.fullscreen");
    connect(m_ovFsBtn, &QPushButton::clicked, this,
            &WatchPage::toggleFullscreen);
    actionsLay->addWidget(m_ovFsBtn);

    btnRow->addWidget(actionsCap);

    // Base icons of the row (nt::playerIcon)
    m_ovShuffleBtn->setIcon(
        nt::playerIcon(nt::PlayerIcon::Shuffle, nt::kText, 18));
    m_ovPrevBtn->setIcon(nt::playerIcon(nt::PlayerIcon::Prev, nt::kText, 18));
    m_ovPlayBtn->setIcon(nt::playerIcon(nt::PlayerIcon::Play, nt::kText, 22));
    m_ovNextBtn->setIcon(nt::playerIcon(nt::PlayerIcon::Next, nt::kText, 18));
    m_ovRepeatBtn->setIcon(
        nt::playerIcon(nt::PlayerIcon::Repeat, nt::kText, 18));
    m_ovMuteBtn->setIcon(nt::playerIcon(nt::PlayerIcon::Volume, nt::kText, 19));
    m_ovSubsBtn->setIcon(
        nt::playerIcon(nt::PlayerIcon::Captions, nt::kText, 18));
    m_ovSubsBtn->setEnabled(false);  // enabled by captionsReady when tracks exist
    m_ovPlaylistBtn->setIcon(
        nt::playerIcon(nt::PlayerIcon::PlaylistAdd, nt::kText, 18));
    m_quality->setIcon(nt::playerIcon(nt::PlayerIcon::Settings, nt::kText, 18));
    m_ovFsBtn->setIcon(
        nt::playerIcon(nt::PlayerIcon::Fullscreen, nt::kText, 18));

    barLay->addLayout(btnRow);
    gl1->addWidget(m_ctrlBar);
    m_ctrlBar->hide();

    // Responsive logic: if the video width does not fit the full row, the
    // volume slider is hidden first (the volume capsule shrinks to a 40x40
    // circle around mute) and then the clock chip. Connected to OverlayHost,
    // the widget that knows the real width.
    gl->onWidth = [this, volLay](int w) {
        if (!m_ovVolume)
            return;
        if (w <= 0) {
            if (m_ovVolume->isHidden()) {
                m_ovVolume->setVisible(true);
                volLay->setContentsMargins(2, 2, 10, 2);
            }
            if (m_ovTime->isHidden())
                m_ovTime->setVisible(true);
            return;
        }
        const bool showVol = (w >= kCtrlWithVolMinW);
        const bool showTime = (w >= kCtrlWithTimeMinW);
        // isHidden() and NOT isVisible(): the box is hidden almost all the time,
        // and isVisible() returns false as soon as the parent is hidden, so
        // with isVisible() the guard would never be met (nothing would ever be
        // hidden) and a relayout would be forced on every resize.
        if (m_ovVolume->isHidden() == showVol) {
            m_ovVolume->setVisible(showVol);
            volLay->setContentsMargins(2, 2, showVol ? 10 : 2, 2);
        }
        if (m_ovTime->isHidden() == showTime)
            m_ovTime->setVisible(showTime);
    };

    m_qualityMenu = new QFrame(gl);
    m_qualityMenu->setObjectName(QStringLiteral("qualityMenu"));
    m_qualityMenu->setAttribute(Qt::WA_StyledBackground, true);
    // The style lives in the global QSS (QFrame#qualityMenu): here it was an
    // inline setStyleSheet that repeated #1F1F1F and #2D2D2D, which are already tokens.
    auto *menuLay = new QVBoxLayout(m_qualityMenu);
    menuLay->setContentsMargins(4, 4, 4, 4);
    menuLay->setSpacing(1);
    // In the soft-all profile (CPU decoding, no HW) it makes no sense
    // to offer 1440p/2160p: the menu hides them so the user does not pick a
    // resolution a pure CPU cannot handle. The indices stay
    // aligned with idxToQuality(): they are only hidden, not removed.
    const bool softAll = m_settings
        && m_settings->getString(QStringLiteral("codec_profile"),
                                 QStringLiteral("av1-hw"))
               == QStringLiteral("soft-all");
    m_qualityItems.reserve(kQualityCount);
    for (int i = 0; i < kQualityCount; ++i) {
        auto *item =
            new QPushButton(resolutionLabel(kQualityHeights[i]), m_qualityMenu);
        item->setFixedWidth(90);
        // soft-all: CPU only, 1440p/2160p are not offered. Each item is
        // stored in m_qualityItems to hide it on the fly if mpv
        // reports a real lower ceiling (see applyQualityLimits).
        item->setVisible(!(softAll && kQualityHeights[i] >= 1440));
        const int idx = i;
        connect(item, &QPushButton::clicked, this, [this, idx]() {
            setQualityIndex(idx);
            m_qualityMenu->hide();
            m_qualityMenuActive = false;
        });
        menuLay->addWidget(item);
        m_qualityItems.append(item);
    }
    m_qualityMenu->adjustSize();
    m_qualityMenu->hide();

    m_qualityMenuAnchor = gl;

    m_overlay->addWidget(gl);
    auto *spinner = new QLabel(this);
    spinner->setAlignment(Qt::AlignCenter);
    spinner->setObjectName(QStringLiteral("ovSpinner"));
    nt::bindText(spinner, "common.loading");
    m_overlay->addWidget(spinner);

    m_errorLabel = new QLabel(this);
    m_errorLabel->setAlignment(Qt::AlignCenter);
    m_errorLabel->setWordWrap(true);
    m_errorLabel->setObjectName(QStringLiteral("ovError"));
    m_overlay->addWidget(m_errorLabel);
    m_overlay->setCurrentIndex(0);
    enableOverlayTracking(this, gl);

    // Hide the floating controls after mouse inactivity.
    m_overlayTimer = new QTimer(this);
    m_overlayTimer->setSingleShot(true);
    m_overlayTimer->setInterval(2500);
    connect(m_overlayTimer, &QTimer::timeout, this,
            &WatchPage::hideOverlayControls);

    auto *pc = new PlayerContainer(playerWidget, m_overlay, this);
    m_playerContainer = pc;
    pc->setObjectName(QStringLiteral("playerArea"));
    // PlayerContainer is a flat QWidget, not a QFrame: Qt only paints the background
    // the QSS gives it if the widget carries WA_StyledBackground. With the background in
    // the global stylesheet (instead of its own setStyleSheet) it has to be said
    // explicitly, or the letterbox bands stay in kBg (#0F0F0F) instead of
    // black and the frame around the video shows.
    pc->setAttribute(Qt::WA_StyledBackground, true);
    pc->ensurePolished();
    enableOverlayTracking(this, pc);
    connect(playerWidget, &PlayerWidget::videoAspectChanged, pc,
            &PlayerContainer::setVideoAspect);
    // No button-like focus frame when clicking the video.
    pc->setFocusPolicy(Qt::NoFocus);
    playerWidget->setFocusPolicy(Qt::NoFocus);
    m_overlay->setFocusPolicy(Qt::NoFocus);
    gl->setFocusPolicy(Qt::NoFocus);

    // SINGLE scroll of the whole page: video + description + "A continuación"
    // stacked and affected by the SAME scroll (YouTube style). On scrolling down, the
    // video leaves the screen and description/queue gain space. The height
    // of the video is set by PlayerContainer::updateMaxHeight (aspect cap
    // up to 560 px) inside the scrollable content.
    auto *topScroll = new QScrollArea(this);
    topScroll->setWidgetResizable(true);
    topScroll->setFrameShape(QFrame::NoFrame);
    topScroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_topScroll = topScroll;
    auto *topWidget = new QWidget;
    auto *top = new QVBoxLayout(topWidget);
    top->setContentsMargins(0, 0, 0, 0);
    top->setSpacing(0);
    topScroll->setWidget(topWidget);
    splitOuter->addWidget(topScroll, 1);

    // The player lives INSIDE the scroll (at the top of the content): it moves
    // with the page.
    top->addWidget(pc);

    // Middle row INSIDE the scroll: description on the left and "A
    // continuación" on the right, with NO vertical limit on the queue (it grows with
    // all its rows and the general scroll goes through it, with no internal scroll).
    auto *midRow = new QWidget;
    m_midRow = midRow;
    auto *midLay = new QHBoxLayout(midRow);
    midLay->setContentsMargins(0, 0, 0, 0);
    midLay->setSpacing(0);

    auto *infoWidget = new QWidget;
    infoWidget->setObjectName(QStringLiteral("watchBody"));
    m_watchBody = infoWidget;
    auto *infoLay = new QVBoxLayout(infoWidget);
    infoLay->setContentsMargins(16, 14, 16, 8);
    infoLay->setSpacing(6);

    m_title = new QLabel(this);
    m_title->setObjectName(QStringLiteral("watchTitle"));
    m_title->setWordWrap(true);
    infoLay->addWidget(m_title);

    m_meta = new QLabel(this);
    m_meta->setObjectName(QStringLiteral("watchMeta"));
    infoLay->addWidget(m_meta);

    m_channelBtn = new QPushButton(nt::tr("channel.title"), this);
    m_channelBtn->setObjectName(QStringLiteral("channelBtn"));
    m_channelBtn->setCursor(Qt::PointingHandCursor);
    m_channelBtn->setIconSize(QSize(43, 40));
    m_channelBtn->setIcon(nt::icon(nt::Icon::User, nt::kMuted, 20));
    // On purpose it is NOT #ghost: the button has an icon on the left and text on the
    // right, aligned, and needs 8px padding instead of the 6px of #ghost.
    m_channelBtn->setObjectName(QStringLiteral("channelBtn"));
    m_channelBtn->setMinimumHeight(56);
    m_channelBtn->setSizePolicy(QSizePolicy::Maximum, QSizePolicy::Preferred);

    m_subscribeBtn = new QPushButton(nt::tr("channel.subscribe"), this);
    m_subscribeBtn->setObjectName(QStringLiteral("subscribe"));
    m_subscribeBtn->setCursor(Qt::PointingHandCursor);
    m_subscribeBtn->setMinimumHeight(36);
    // No stylesheet of its own: the initial state (not subscribed, with accent) is given
    // by the QPushButton#subscribe rule, and the hover is the light variant of
    // @ACCENT@, so it follows the chosen color without re-applying anything.

    auto *channelRow = new QHBoxLayout;
    channelRow->setSpacing(8);
    channelRow->addWidget(m_channelBtn);
    channelRow->addStretch(1);
    channelRow->addWidget(m_subscribeBtn, 0, Qt::AlignVCenter);
    infoLay->addLayout(channelRow);

    // Action row. Height 44 px (WCAG 2.5.5, recommended touch target;
    // 40 px fell short) and 10 px of separation between contiguous targets.
    // The segmented group grows to the same height so the row is not stepped.
    auto *actionsRow = new FlowLayout(0, 10, 10);

    // Segmented Like / Dislike group. Both are icon-only: the text
    // of the 6 chips freed half a row and the FlowLayout wrapped. The
    // tooltip and the accessible name keep the label.
    auto *seg = new QWidget(this);
    seg->setObjectName(QStringLiteral("actionSeg"));
    seg->setFixedHeight(44);
    auto *segLay = new QHBoxLayout(seg);
    segLay->setContentsMargins(0, 0, 0, 0);
    segLay->setSpacing(0);
    auto makeSeg = [&](const QString &objName, nt::Icon icon, const char *key,
                       QPushButton **out, nt::Icon *iconOut) {
        auto *b = new QPushButton(seg);
        b->setObjectName(objName);
        b->setCursor(Qt::PointingHandCursor);
        b->setIcon(nt::icon(icon, nt::kMuted, 20));
        b->setIconSize(QSize(20, 20));
        b->setFixedSize(52, 44);
        // Live-bound: the button is icon-only, so the tooltip and the accessible
        // name ARE its text.
        nt::bindTooltip(b, key);
        nt::bindAccessibleName(b, key);
        *out = b;
        *iconOut = icon;
    };
    makeSeg(QStringLiteral("actionSegL"), nt::Icon::Thumb,
            "watch.like", &m_likeBtn, &m_likeIcon);
    makeSeg(QStringLiteral("actionSegR"), nt::Icon::ThumbDown,
            "watch.dislike", &m_dislikeBtn, &m_dislikeIcon);
    segLay->addWidget(m_likeBtn);
    segLay->addWidget(m_dislikeBtn);
    actionsRow->addWidget(seg);

    // Rest of the actions: circular icon-only pill, with tooltip. They are
    // added EXPLICITLY to actionsRow: creating the button is not enough, without
    // addWidget it stays out of the layout and is not visible.
    auto makeAction = [this, actionsRow](nt::Icon icon, const char *key,
                             QPushButton **out, nt::Icon *iconOut) {
        auto *b = new QPushButton(this);
        b->setObjectName(QStringLiteral("actionChip"));
        b->setCursor(Qt::PointingHandCursor);
        b->setIcon(nt::icon(icon, nt::kMuted, 20));
        b->setIconSize(QSize(20, 20));
        b->setFixedSize(44, 44);
        nt::bindTooltip(b, key);
        nt::bindAccessibleName(b, key);
        actionsRow->addWidget(b);
        *out = b;
        *iconOut = icon;
    };
    makeAction(nt::Icon::Share, "row.share",
               &m_shareBtn, &m_shareIcon);
    makeAction(nt::Icon::Star, "watch.favorite",
               &m_starBtn, &m_starIcon);
    makeAction(nt::Icon::WatchLater, "library.watchLater",
               &m_watchLaterBtn, &m_watchLaterIcon);
    makeAction(nt::Icon::ListAdd, "watch.addToPlaylist",
               &m_playlistBtn, &m_playlistIcon);
    connect(m_playlistBtn, &QPushButton::clicked, this,
            &WatchPage::showPlaylistMenu);
    // The download button: it queues the video that is on screen. The
    // icon-only button has no text, so its tooltip AND its accessible name
    // ARE its label (both are bound to the same key).
    makeAction(nt::Icon::Download, "watch.download",
               &m_downloadBtn, &m_downloadIcon);
    // The name is what the integration test looks for to press the button.
    m_downloadBtn->setObjectName(QStringLiteral("downloadButton"));
    connect(m_downloadBtn, &QPushButton::clicked, this,
            &WatchPage::showDownloadMenu);
    infoLay->addLayout(actionsRow);

    m_descLabel = new QLabel(this);
    m_descLabel->setWordWrap(true);
    m_descLabel->setTextFormat(Qt::RichText);
    m_descLabel->setTextInteractionFlags(Qt::LinksAccessibleByMouse
                                         | Qt::TextSelectableByMouse);
    m_descLabel->setOpenExternalLinks(true);
    m_descLabel->setObjectName(QStringLiteral("watchDesc"));
    // Description card: #181818 background with the COMPLETE text. There is no longer
    // a collapse to 3 lines or a "…más"/"…menos" control: the description shows
    // in full (the user asked for it).
    m_descCard = new QFrame(this);
    m_descCard->setObjectName(QStringLiteral("watchDescCard"));
    auto *descLay = new QVBoxLayout(m_descCard);
    descLay->setContentsMargins(12, 10, 12, 10);
    descLay->setSpacing(4);
    descLay->addWidget(m_descLabel);
    infoLay->addWidget(m_descCard);

    // Comments card, right under the description. It asks for the first page
    // only when the person presses "Ver comentarios" (see CommentList).
    m_comments = new CommentList(m_thumbs, this);
    infoLay->addWidget(m_comments);

    midLay->addWidget(infoWidget, 7);

    auto *bottomWidget = new QWidget;
    m_bottomWidget = bottomWidget;
    auto *bot = new QVBoxLayout(bottomWidget);
    bot->setContentsMargins(0, 8, 16, 8);
    bot->setSpacing(6);
    auto *quRow = new QHBoxLayout;
    quRow->setContentsMargins(0, 0, 0, 0);
    quRow->setSpacing(8);
    auto *quTitle = new QLabel(this);
    quTitle->setObjectName(QStringLiteral("queueTitle"));
    nt::bindText(quTitle, "watch.upNext");
    m_queueCount = new QLabel(this);
    m_queueCount->setObjectName(QStringLiteral("queueCount"));
    quRow->addWidget(quTitle);
    quRow->addStretch(1);
    quRow->addWidget(m_queueCount);
    m_nextUpList = new VideoListView(m_thumbs, this);
    m_nextUpList->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    m_nextUpList->setSizePolicy(QSizePolicy::Expanding,
                                QSizePolicy::Expanding);
    m_nextUpList->setMinimumHeight(90);
    bot->addLayout(quRow);
    bot->addWidget(m_nextUpList);

    // "A continuación" to the right of the description, inside the general
    // scroll (with no vertical limit: updateQueue sets the height to the
    // real content).
    midLay->addWidget(bottomWidget, 3);
    // Both blocks keep their NATURAL height and stay top-aligned: the
    // row grows with the queue (no limit), but the description does not stretch to
    // that height — below each block there is only scrollable empty space.
    midLay->setAlignment(infoWidget, Qt::AlignTop);
    midLay->setAlignment(bottomWidget, Qt::AlignTop);
    top->addWidget(midRow);
    // The stretch absorbs the surplus when the content does not fill the window:
    // the blocks stay glued to the top, with a gap at the end (like YouTube).
    // The space at the end of the content. It is a WIDGET and not a
    // QSpacerItem so that it can be HIDDEN: a hidden widget takes no space
    // in the layout, and in FULLSCREEN that space has to go to the player.
    m_bottomSpacer = new QWidget(topWidget);
    m_bottomSpacer->setFixedHeight(0);
    m_bottomSpacer->show();
    top->addWidget(m_bottomSpacer);

    // --- Shorts chrome (vertical playback) -------------------------------
    // Children of the PAGE (not of the player container): they float over
    // the video but only their own area takes mouse events, so clicking the
    // rest of the video keeps toggling play/pause. positionShortsChrome()
    // keeps them over the player when the layout/scroll moves it.
    m_shortsInfo = new QWidget(this);
    m_shortsInfo->setObjectName(QStringLiteral("shortsInfo"));
    m_shortsInfo->setAttribute(Qt::WA_StyledBackground, true);
    auto *siLay = new QVBoxLayout(m_shortsInfo);
    siLay->setContentsMargins(14, 10, 14, 10);
    siLay->setSpacing(4);
    m_shortsChannelBtn = new QPushButton(m_shortsInfo);
    m_shortsChannelBtn->setObjectName(QStringLiteral("shortsChannel"));
    m_shortsChannelBtn->setCursor(Qt::PointingHandCursor);
    m_shortsChannelBtn->setFlat(true);
    m_shortsChannelBtn->setFocusPolicy(Qt::NoFocus);
    m_shortsChannelBtn->setIcon(nt::icon(nt::Icon::User, nt::kMuted, 16));
    m_shortsChannelBtn->setIconSize(QSize(16, 16));
    siLay->addWidget(m_shortsChannelBtn);
    m_shortsTitle = new QLabel(m_shortsInfo);
    m_shortsTitle->setObjectName(QStringLiteral("shortsTitle"));
    m_shortsTitle->setWordWrap(true);
    m_shortsTitle->setMaximumHeight(46);
    siLay->addWidget(m_shortsTitle);
    m_shortsMeta = new QLabel(m_shortsInfo);
    m_shortsMeta->setObjectName(QStringLiteral("shortsMeta"));
    siLay->addWidget(m_shortsMeta);
    // Subscribe in the Short itself: same source of truth as the channel page
    // and the normal Watch page (SubscriptionsRepo), same `subscribed` QSS
    // property, compact variant of #subscribe.
    m_shortsSubBtn = new QPushButton(nt::tr("channel.subscribe"), m_shortsInfo);
    m_shortsSubBtn->setObjectName(QStringLiteral("shortsSubscribe"));
    m_shortsSubBtn->setCursor(Qt::PointingHandCursor);
    m_shortsSubBtn->setFocusPolicy(Qt::NoFocus);
    m_shortsSubBtn->setProperty("subscribed", false);
    m_shortsSubBtn->setMaximumWidth(150);
    siLay->addWidget(m_shortsSubBtn, 0, Qt::AlignLeft);
    m_shortsInfo->hide();

    m_shortsSide = new QWidget(this);
    auto *sideLay = new QVBoxLayout(m_shortsSide);
    sideLay->setContentsMargins(0, 0, 0, 0);
    sideLay->setSpacing(10);
    auto makeSideBtn = [this, sideLay](const QIcon &icon,
                                       const char *tooltipKey) {
        auto *b = new QPushButton(m_shortsSide);
        b->setObjectName(QStringLiteral("shortsSideBtn"));
        b->setFixedSize(44, 44);
        b->setIconSize(QSize(22, 22));
        b->setIcon(icon);
        b->setCursor(Qt::PointingHandCursor);
        b->setFocusPolicy(Qt::NoFocus);
        nt::bindTooltip(b, tooltipKey);
        nt::bindAccessibleName(b, tooltipKey);
        sideLay->addWidget(b);
        return b;
    };
    m_shortsPrevBtn = makeSideBtn(nt::icon(nt::Icon::ArrowUp, nt::kText, 22),
                                  "shorts.previous");
    m_shortsNextBtn = makeSideBtn(nt::icon(nt::Icon::ArrowDown, nt::kText, 22),
                                  "shorts.next");
    m_shortsLikeBtn = makeSideBtn(nt::icon(nt::Icon::Thumb, nt::kMuted, 22),
                                  "watch.like");
    m_shortsDislikeBtn = makeSideBtn(nt::icon(nt::Icon::ThumbDown, nt::kMuted, 22),
                                     "watch.dislike");
    m_shortsShareBtn = makeSideBtn(nt::icon(nt::Icon::Share, nt::kText, 22),
                                   "row.share");
    m_shortsShareBtn->setProperty("shortsAction", QStringLiteral("share"));
    m_shortsSaveBtn = makeSideBtn(nt::icon(nt::Icon::ListAdd, nt::kText, 22),
                                  "player.addToPlaylist");
    m_shortsSaveBtn->setProperty("shortsAction", QStringLiteral("save"));
    // Mute uses the player glyphs (speaker on/off), not the generic icon set.
    m_shortsMuteBtn = new QPushButton(m_shortsSide);
    m_shortsMuteBtn->setObjectName(QStringLiteral("shortsSideBtn"));
    m_shortsMuteBtn->setFixedSize(44, 44);
    m_shortsMuteBtn->setIconSize(QSize(22, 22));
    m_shortsMuteBtn->setIcon(nt::playerIcon(nt::PlayerIcon::Volume, nt::kText, 22));
    m_shortsMuteBtn->setCursor(Qt::PointingHandCursor);
    m_shortsMuteBtn->setFocusPolicy(Qt::NoFocus);
    m_shortsMuteBtn->setProperty("shortsAction", QStringLiteral("mute"));
    nt::bindTooltip(m_shortsMuteBtn, "player.mute");
    nt::bindAccessibleName(m_shortsMuteBtn, "player.mute");
    sideLay->addWidget(m_shortsMuteBtn);
    m_shortsRefreshBtn = makeSideBtn(nt::icon(nt::Icon::Refresh, nt::kText, 22),
                                     "shorts.refresh");
    m_shortsRefreshBtn->setProperty("shortsAction", QStringLiteral("refresh"));
    m_shortsRefreshBtn->hide();
    // "No me interesa" / "Ocultar canal": the overflow of the Shorts column,
    // the same two actions the phone app puts under the ⋮ of a reel.
    m_shortsMoreBtn = makeSideBtn(nt::icon(nt::Icon::More, nt::kText, 22),
                                  "shorts.more");
    m_shortsMoreBtn->setProperty("shortsAction", QStringLiteral("more"));
    m_shortsSide->hide();

    // Cover of the feed (loading / error): black, over the player area, with
    // the message and a retry button that only appears when there is an error.
    m_shortsBusy = new QWidget(this);
    m_shortsBusy->setObjectName(QStringLiteral("shortsBusy"));
    m_shortsBusy->setAttribute(Qt::WA_StyledBackground, true);
    auto *busyLay = new QVBoxLayout(m_shortsBusy);
    busyLay->setContentsMargins(32, 32, 32, 32);
    busyLay->setSpacing(14);
    busyLay->addStretch(1);
    m_shortsBusyText = new QLabel(m_shortsBusy);
    m_shortsBusyText->setObjectName(QStringLiteral("shortsBusyText"));
    m_shortsBusyText->setAlignment(Qt::AlignCenter);
    m_shortsBusyText->setWordWrap(true);
    busyLay->addWidget(m_shortsBusyText);
    auto *retry = new QPushButton(m_shortsBusy);
    retry->setObjectName(QStringLiteral("accentBtn"));
    retry->setCursor(Qt::PointingHandCursor);
    nt::bindText(retry, "shorts.retry");
    retry->setMaximumWidth(180);
    busyLay->addWidget(retry, 0, Qt::AlignHCenter);
    m_shortsRetryBtn = retry;
    busyLay->addStretch(2);
    m_shortsBusy->hide();

    // Scrubbed-preview pill. Its time text is set while dragging the video to
    // the left/right; it is styled by #shortsScrubBubble.
    m_shortsScrubBubble = new QLabel(this);
    m_shortsScrubBubble->setObjectName(QStringLiteral("shortsScrubBubble"));
    m_shortsScrubBubble->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_shortsScrubBubble->setAlignment(Qt::AlignCenter);
    m_shortsScrubBubble->hide();

    // Double-tap feedback: the "Me gusta" thumb over the video, hidden by its
    // own timer (the scrub pill above shows the drag time instead).
    m_shortsLikePill = new QLabel(this);
    m_shortsLikePill->setObjectName(QStringLiteral("shortsLikePill"));
    m_shortsLikePill->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    m_shortsLikePill->setAlignment(Qt::AlignCenter);
    m_shortsLikePill->hide();
    m_shortsLikeTimer = new QTimer(this);
    m_shortsLikeTimer->setSingleShot(true);
    m_shortsLikeTimer->setInterval(700);
    connect(m_shortsLikeTimer, &QTimer::timeout, m_shortsLikePill,
            &QWidget::hide);

    // Hold-to-pause (desktop mouse): a press that rests on the video past
    // kShortsHoldMs pauses the Short until the pointer is released. A drag
    // cancels it (see the scrub arming below).
    m_shortsHoldTimer = new QTimer(this);
    m_shortsHoldTimer->setSingleShot(true);
    m_shortsHoldTimer->setInterval(kShortsHoldMs);
    connect(m_shortsHoldTimer, &QTimer::timeout, this, [this]() {
        if (!m_shortsScrubArmed || m_shortsScrubbing)
            return;
        m_shortsHoldFired = true;
        if (m_player->phase() == QLatin1String("playing")) {
            m_shortsHoldPaused = true;
            m_player->playPause();
        }
    });

    connect(m_shortsPrevBtn, &QPushButton::clicked, this,
            [this]() { m_player->previousTrack(); });
    connect(m_shortsNextBtn, &QPushButton::clicked, this,
            [this]() { m_player->next(); });
    connect(m_shortsChannelBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (!v.channelId.isEmpty())
            emit channelRequested(v.channelId, v.channel);
    });
    connect(m_shortsLikeBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        m_favs->toggle(v.id);
        m_liked = m_favs->isFavorite(v.id);
        if (m_liked)
            m_disliked = false;
        updateActionButtons();
    });
    connect(m_shortsDislikeBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        m_disliked = !m_disliked;
        if (m_disliked)
            m_liked = false;
        updateActionButtons();
    });
    connect(m_shortsSubBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.channelId.isEmpty())
            return;
        updateSubscription(v, !m_subs->isSubscribed(v.channelId));
        updateShortsInfo();
    });
    connect(m_shortsShareBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        // Same clipboard copy as the normal action bar ("Enlace copiado"),
        // pointed at the Shorts URL.
        const QString url = shortsShareUrl(v.id);
        QGuiApplication::clipboard()->setText(url);
        QToolTip::showText(m_shortsShareBtn->mapToGlobal(QPoint(0, 0)),
                           nt::tr("row.linkCopied"), m_shortsShareBtn);
    });
    connect(m_shortsSaveBtn, &QPushButton::clicked, this,
            [this]() { showPlaylistMenuAt(m_shortsSaveBtn); });
    connect(m_shortsMuteBtn, &QPushButton::clicked, this, [this]() {
        m_player->toggleMute();
        if (m_settings) {
            m_settings->set(QStringLiteral("volume"),
                            QString::number(int(m_player->volume())));
            m_settings->set(QStringLiteral("volume_muted"),
                            m_player->muted() ? QStringLiteral("1")
                                              : QStringLiteral("0"));
        }
        updateShortsInfo();
    });
    connect(retry, &QPushButton::clicked, this,
            &WatchPage::shortsRetryRequested);
    connect(m_shortsRefreshBtn, &QPushButton::clicked, this,
            &WatchPage::shortsRefreshRequested);
    connect(m_shortsMoreBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        QMenu menu(this);
        QAction *notInterested =
            menu.addAction(nt::tr("shorts.notInterested"));
        QAction *hideChannel = menu.addAction(nt::tr("shorts.hideChannel"));
        // An isolated Short without a known channel cannot hide one.
        hideChannel->setEnabled(!v.channelId.isEmpty());
        QAction *chosen = menu.exec(m_shortsMoreBtn->mapToGlobal(
            QPoint(0, m_shortsMoreBtn->height())));
        if (chosen == notInterested)
            emit shortsNotInterestedRequested();
        else if (chosen == hideChannel)
            emit shortsHideChannelRequested();
    });

    // Player "Back": a floating link over the video that ONLY appears
    // with the mouse. It lives inside the overlay page (gl, transparent
    // OverlayHost), so it shares the same 2.5 s cycle as the controls
    // (showOverlayControls/hideOverlayControls), follows the mini player
    // reparent with nothing to do by hand (the overlay is a child of the player), and
    // does not need its own geometry on resize: in the top
    // left corner the position does not change.
    //
    // It used to take a fixed 38 px bar across the whole width ABOVE the scroll
    // (m_backBar with splitOuter->insertWidget(0, ...)): a 63 px link in
    // a band full of gap, which also pushed the video 38 px down.
    // The user asked for it outside. The whole bar disappears, and with it the 38 px
    // and the gap it left.
    //
    // The token is #backLink, the same discreet link as Channel, History and
    // Playlist; inside the overlay its top edge sits against the edge of the
    // video (gl1 does not manage this child, only m_ctrlBar and the stretch).
    m_back = new QPushButton(gl);
    m_back->setObjectName(QStringLiteral("backLink"));
    nt::bindText(m_back, "common.back");
    // The Back icon (below) is already the arrow: the "◀" in the text was a glyph
    // that does not exist in the default font and came out as a dot, and it also
    // duplicated the same affordance.
    m_back->setIcon(nt::icon(nt::Icon::Back, nt::kMuted, 13));
    m_back->setCursor(Qt::PointingHandCursor);
    m_back->move(12, 8);
    m_back->raise();
    m_back->hide(); // appears with the controls, not before

    // Subtitle overlay: a transparent Qt widget that paints the current cue
    // as white text with a thin shadow at the bottom centre of the video.
    // It is a sibling of m_back inside the OverlayHost (gl), so it moves
    // with the overlay on reparent and has no impact on mpv's render path.
    m_subtitleOverlay = new SubtitleOverlay(gl);
    m_subtitleOverlay->setGeometry(gl->rect());
    m_subtitleOverlay->setVisible(false);
    applySubtitleAppearance();   // size/background from Settings
    connect(m_subtitleOverlay, &SubtitleOverlay::downloadFinished,
            this, [this](bool ok) {
        if (!ok) {
            m_subsVisible = false;
            m_ovSubsBtn->setEnabled(false);
        } else {
            // On success the button stays enabled: CC keeps toggling the
            // overlay off/on (loadPendingSubtitles disables it while loading).
            m_ovSubsBtn->setEnabled(true);
        }
        updateOverlayIcons();
    });

    connect(m_back, &QPushButton::clicked, this,
            &WatchPage::backRequested);
    connect(m_channelBtn, &QPushButton::clicked, this, [this]() {
        if (m_player->index() < 0)
            return;
        const VideoInfo v = m_player->current();
        if (!v.channelId.isEmpty())
            emit channelRequested(v.channelId, v.channel);
    });
    connect(m_subscribeBtn, &QPushButton::clicked, this, [this]() {
        if (m_player->index() < 0)
            return;
        const VideoInfo v = m_player->current();
        if (v.channelId.isEmpty())
            return;
        updateSubscription(v, !m_subs->isSubscribed(v.channelId));
    });
    connect(m_likeBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        m_favs->toggle(v.id);
        m_liked = m_favs->isFavorite(v.id);
        if (m_liked)
            m_disliked = false;
        updateActionButtons();
    });
    connect(m_starBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        m_starred->toggle(v.id);
        m_isStarred = m_starred->isStarred(v.id);
        updateActionButtons();
    });
    connect(m_watchLaterBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        m_watchLater->toggle(v.id);
        m_watchLaterMarked = m_watchLater->isWatchLater(v.id);
        updateActionButtons();
    });
    connect(m_dislikeBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        m_disliked = !m_disliked;
        if (m_disliked)
            m_liked = false;
        updateActionButtons();
    });
    connect(m_shareBtn, &QPushButton::clicked, this, [this]() {
        const VideoInfo v = m_player->current();
        if (v.id.isEmpty())
            return;
        const QString url = QStringLiteral(
            "https://www.youtube.com/watch?v=%1").arg(v.id);
        QGuiApplication::clipboard()->setText(url);
        QToolTip::showText(m_shareBtn->mapToGlobal(QPoint(0, 0)),
                           nt::tr("row.linkCopied"), m_shareBtn);
    });
    connect(m_player, &PlayerController::currentChanged, this,
            &WatchPage::onCurrentChanged);
    connect(m_player, &PlayerController::queueChanged, this,
            &WatchPage::onQueueChanged);
    connect(m_player, &PlayerController::phaseChanged, this,
            &WatchPage::onPhaseChanged);
    connect(m_player, &PlayerController::positionChanged, this,
            &WatchPage::onPositionChanged);
    connect(m_player, &PlayerController::cacheTimeChanged, this,
            [this](double secs) {
                if (m_ovSeek && !m_liveMedia)
                    m_ovSeek->setBufferedSeconds(m_player->position() + secs);
            });
    connect(m_player, &PlayerController::volumeChanged, this,
            &WatchPage::onVolumeChanged);
    connect(playerWidget, &PlayerWidget::videoSizeChanged, this,
            &WatchPage::onVideoSizeChanged);
    // When mpv loads the file it emits the real maximum height of its
    // tracks; if it caps at 720p, we hide 1080p/1440p/2160p from the
    // resolution menu (mpv could not select those tracks and it felt like a
    // "dead click" for the user).
    connect(playerWidget, &PlayerWidget::qualityLimitsChanged, this,
            &WatchPage::applyQualityLimits);
    // Real video heights (Innertube): if Auto asked for 360 of a 1080 video,
    // the menu must still offer 1080 even if the loaded stream is 360.
    connect(m_yt, &Yt::streamHeightsReady, this, &WatchPage::onStreamHeights);
    // The variants (height, codec and real size) for the menu of the
    // download: they come with the player response.
    connect(m_yt, &Yt::streamVariantsReady, this, &WatchPage::onStreamVariants);
    connect(m_yt, &Yt::captionsReady, this,
            [this](const QString &videoId,
                   const QVector<SubtitleTrack> &tracks,
                   const QVector<SubtitleTranslation> &translations) {
                if (!isCurrentVideo(videoId) || !m_playerWidget)
                    return;
                // A re-resolve of the SAME video (recovery/stall) re-emits
                // captionsReady: remember whether the CC overlay was on so it
                // is restored with the fresh URL instead of silently turning
                // off (a NEW video clears the state in onCurrentChanged).
                const bool wasVisible = m_subsVisible;
                m_pendingSubtitleUrl.clear();
                m_subsVisible = false;
                if (m_subtitleOverlay)
                    m_subtitleOverlay->clear();
                NT_DEBUG("E2E captions ready video=%s tracks=%d translations=%d\n",
                         videoId.toUtf8().constData(), int(tracks.size()),
                         int(translations.size()));
                for (const SubtitleTrack &t : tracks)
                    NT_DEBUG("E2E caption track lang=%s asr=%d trans=%d url=%s\n",
                             t.languageCode.toUtf8().constData(),
                             int(t.autoGenerated), int(t.translatable),
                             t.baseUrl.toUtf8().constData());
                m_ovSubsBtn->setEnabled(!tracks.isEmpty());
                m_subtitleTracks = tracks;
                m_subtitleCanTranslate = !translations.isEmpty();
                pickSubtitleUrls();
                if (wasVisible && !m_pendingSubtitleUrl.isEmpty())
                    loadPendingSubtitles();
            });
    connect(m_player, &PlayerController::durationChanged, this,
            &WatchPage::onDurationKnown);
    connect(m_yt, &Yt::detailReady, this, &WatchPage::onDetailReady);
    connect(m_yt, &Yt::detailFailed, this, &WatchPage::onDetailFailed);
    connect(m_yt, &Yt::relatedReady, this, &WatchPage::onRelatedReady);
    connect(m_yt, &Yt::radioReady, this, &WatchPage::onRadioReady);
    connect(m_yt, &Yt::currentDetailReady, this,
            &WatchPage::onCurrentDetailReady);
    connect(m_yt, &Yt::channelInfoReady, this,
            &WatchPage::onChannelInfo);
    // Comments: the widget only accepts answers for the video it is showing
    // (a late response of a replaced video must not paint the new one).
    connect(m_yt, &Yt::commentsReady, this,
            [this](const QString &videoId, const CommentPage &page) {
                if (m_comments && m_comments->videoId() == videoId)
                    m_comments->setFirstPage(page);
            });
    connect(m_yt, &Yt::commentsPageReady, this,
            [this](const QString &videoId, const CommentBatch &batch) {
                if (m_comments && m_comments->videoId() == videoId)
                    m_comments->applyBatch(batch);
            });
    connect(m_yt, &Yt::commentRepliesReady, this,
            [this](const QString &videoId, const QString &parentCommentId,
                   const CommentBatch &batch) {
                if (m_comments && m_comments->videoId() == videoId)
                    m_comments->applyReplies(parentCommentId, batch);
            });
    connect(m_yt, &Yt::commentsFailed, this, [this](const QString &videoId) {
        if (m_comments && m_comments->videoId() == videoId)
            m_comments->setFailed();
    });
    connect(m_comments, &CommentList::loadRequested, this,
            [this](const QString &videoId) { m_yt->comments(videoId); });
    connect(m_comments, &CommentList::pageRequested, this,
            [this](const QString &videoId, const QString &token, bool replace) {
                if (replace)
                    m_yt->commentsSort(videoId, token);
                else
                    m_yt->commentsMore(videoId, token);
            });
    connect(m_comments, &CommentList::repliesRequested, this,
            [this](const QString &videoId, const QString &commentId,
                   const QString &token) {
                m_yt->commentReplies(videoId, commentId, token);
            });
    connect(m_thumbs, &ThumbnailCache::ready, this,
            &WatchPage::onAvatarReady);
    connect(m_nextUpList, &VideoListView::videoActivated, this,
            &WatchPage::onNextUpActivated);
    // Per-row options button, as in the rest of the surfaces with rows. Here
    // the page DOES have the repos (watch later, playlists) and the queue
    // controller, so it adds its own action ("Quitar de la cola") in front
    // of the shared menu.
    m_nextUpList->setRowMoreVisible(true);
    connect(m_nextUpList, &VideoListView::moreRequested, this,
            &WatchPage::showQueueRowMenu);

    m_nextUpList->showVideos(QVector<VideoInfo>(), VideoListView::ListMode);
    bottomWidget->hide();
    m_title->setText(nt::tr("watch.playing"));
    m_meta->clear();
    m_channelBtn->setText(nt::tr("channel.title"));
    m_descLabel->hide();
    updateActionButtons();
}

void WatchPage::setWatchData(const QVector<VideoInfo> &queue, int startIndex)
{
    m_queue = queue;
    m_queueStart = startIndex;
    NT_DEBUG("E2E setWatchData queue=%d start=%d\n", (int)queue.size(),
             startIndex);
    updateQueue();
}

void WatchPage::triggerRadio(const QString &videoId)
{
    if (videoId.isEmpty())
        return;
    m_relatedVideoId = videoId;
    NT_DEBUG("E2E nextUp triggerRadio id=%s\n",
             videoId.toUtf8().constData());
    m_yt->radioVideos(videoId);
}

void WatchPage::detachPlayerTo(QWidget *host)
{
    if (!m_playerWidget || !host || m_playerDetached)
        return;
    // The overlay (controls) is a child of the player: it is hidden, not moved. The
    // player is reparented visible so mpv keeps rendering in the mini.
    m_overlay->hide();
    m_playerWidget->setParent(host);
    m_playerWidget->setGeometry(host->rect());
    m_playerWidget->show();
    m_playerDetached = true;
    NT_DEBUG("E2E player detach host=%p\n", static_cast<void *>(host));
}

void WatchPage::attachPlayer()
{
    if (!m_playerWidget || !m_playerContainer || !m_playerDetached)
        return;
    m_playerContainer->givePlayerBack();
    m_overlay->setGeometry(m_playerWidget->rect());
    m_overlay->show();
    m_playerDetached = false;
    if (m_shortsMode)
        positionShortsChrome();
    NT_DEBUG("E2E player attach\n");
}

void WatchPage::loadPendingSubtitles()
{
    if (m_pendingSubtitleUrl.isEmpty() || !m_subtitleOverlay)
        return;
    m_subsVisible = true;
    m_ovSubsBtn->setEnabled(false);  // re-enabled in downloadFinished
    m_subtitleOverlay->loadUrl(m_pendingSubtitleUrl, m_pendingSubtitleFallback);
    m_pendingSubtitleUrl.clear();
    m_pendingSubtitleFallback.clear();
    m_subtitleOverlay->setVisible(true);
    updateOverlayIcons();
}

void WatchPage::pickSubtitleUrls()
{
    m_pendingSubtitleUrl.clear();
    m_pendingSubtitleFallback.clear();
    if (m_subtitleTracks.isEmpty())
        return;

    // Preferred subtitle language (persistent setting "subtitle_language"):
    //   "system"   -> the interface language,
    //   "es|en|pt" -> that language,
    //   "original" -> empty: prefer the manual (non-ASR) track of the video.
    QString lang;
    const QString stored = m_settings
        ? m_settings->getString(QStringLiteral("subtitle_language"),
                                QStringLiteral("system"))
        : QStringLiteral("system");
    if (stored == QLatin1String("es") || stored == QLatin1String("en")
        || stored == QLatin1String("pt"))
        lang = stored;
    else if (stored != QLatin1String("original"))
        lang = nt::language();

    // Automatic translation only when the setting is on AND YouTube offers
    // translation languages for this video (otherwise tlang is ignored).
    const bool autoTranslate = m_settings
        && m_settings->getString(QStringLiteral("subtitle_auto_translate"),
                                 QStringLiteral("off")) == QLatin1String("on")
        && m_subtitleCanTranslate;

    const SubtitlePick pick =
        pickSubtitleSource(m_subtitleTracks, lang, autoTranslate, nt::language());
    if (pick.index < 0)
        return;
    const SubtitleTrack track = m_subtitleTracks.at(pick.index);
    NT_DEBUG("E2E pickSubtitle lang=%s auto=%d idx=%d target=%s\n",
             lang.toUtf8().constData(), int(autoTranslate), pick.index,
             pick.target.toUtf8().constData());
    m_pendingSubtitleUrl = subtitleUrl(track, pick.target);
    // The fallback is the SAME track without tlang: if YouTube rate-limits
    // the translated request (429), the overlay retries the original.
    m_pendingSubtitleFallback = subtitleUrl(track);
}

void WatchPage::applySubtitleSettings()
{
    pickSubtitleUrls();
    // If the CC overlay is showing, reload it with the new track/translation
    // right away; otherwise the next click on CC uses the new settings.
    if (m_subsVisible && m_subtitleOverlay && !m_pendingSubtitleUrl.isEmpty())
        loadPendingSubtitles();
}

void WatchPage::applySubtitleAppearance()
{
    if (!m_subtitleOverlay)
        return;
    const QString size = m_settings
        ? m_settings->getString(QStringLiteral("subtitle_size"),
                                QStringLiteral("normal"))
        : QStringLiteral("normal");
    const bool bg = m_settings
        && m_settings->getString(QStringLiteral("subtitle_background"),
                                 QStringLiteral("off"))
               == QLatin1String("on");
    m_subtitleOverlay->setCaptionFontScale(vtt::captionScaleForSize(size));
    m_subtitleOverlay->setCaptionBackground(bg);
}

void WatchPage::onCurrentChanged()
{
    // New video: the comments card collapses again (its lazily loaded rows
    // belong to the previous video).
    if (m_comments) {
        m_comments->setVideoId(m_player->isActive() ? m_player->current().id
                                                    : QString());
    }
    // New video: live detection restarts (the duration is received
    // from scratch; the previous video's state is not carried over).
    m_liveDet.reset();
    m_liveDurPeak = 0.0;
    if (m_ovSeek)
        m_ovSeek->setBufferedSeconds(0.0);
    if (m_liveMedia) {
        m_liveMedia = false;
        m_ovSeek->setLive(false);
        updateClockChip();
    }
    m_ovSubsBtn->setEnabled(false);
    m_pendingSubtitleUrl.clear();
    m_pendingSubtitleFallback.clear();
    m_subsVisible = false;
    m_subtitleTracks.clear();
    m_subtitleCanTranslate = false;
    if (m_subtitleOverlay)
        m_subtitleOverlay->clear();
    if (!m_player->isActive()) {
        m_title->setText(nt::tr("watch.playing"));
        if (m_shortsMode)
            updateShortsInfo();
        return;
    }
    // Page with a single scroll (YouTube style): on changing video it
    // returns to the top so the new one starts from the video. Not in fullscreen
    // (there the scroll is hidden and the video fills the page).
    if (m_topScroll && !m_inFullscreen)
        m_topScroll->verticalScrollBar()->setValue(0);
    // New video: the ceiling of available qualities is recalculated with its
    // streamHeightsReady; until then the previous one is not carried over.
    m_availableMaxH = 0;
    m_title->setText(m_player->current().title);
    m_liked = m_favs->isFavorite(m_player->current().id);
    m_disliked = false;
    m_isStarred = m_starred->isStarred(m_player->current().id);
    m_watchLaterMarked = m_watchLater->isWatchLater(m_player->current().id);
    updateActionButtons();
    updateInfo();
    updateQueue();
    m_yt->getDetail(m_player->current().id);
    // Translated detail (normal /next): only when the setting's language is
    // explicit (es/en/pt); in "original" the /next adds nothing and the request
    // is saved. It is deferred one event loop iteration so that the POST
    // /player (critical playback path) goes first: Ipv4Https
    // is a single-socket FIFO, and if this /next enters first, the video
    // waits for the translation to finish before requesting the stream.
    if (!m_yt->audioLanguage().isEmpty()) {
        const QString id = m_player->current().id;
        QTimer::singleShot(0, this, [this, id]() {
            if (!m_yt->audioLanguage().isEmpty())
                m_yt->currentDetail(id);
        });
    }
    m_fetchingDetail = true;
    m_description.clear();
    m_meta->setText(nt::tr("watch.loadingDetails"));
    if (m_shortsMode)
        updateShortsInfo();
}

void WatchPage::onQueueChanged()
{
    nt::GuiPhaseScope phase("watch::queueChanged");
    m_queue = m_player->queue();
    updateQueue();
    if (m_shortsMode) {
        updateShortsInfo();
    }
}

void WatchPage::updateQueue()
{
    // Shorts mode replaces the body with the player and hides it
    // (setShortsMode()), so "A continuación" is off-screen. Several per-Short
    // paths reach here anyway (current change, detail arrival, queue change),
    // and player_controller even re-emits queueChanged for every loading/status
    // change. Clearing and recreating every row and re-requesting every
    // thumbnail — a synchronous JPEG decode per item whenever the LRU evicted
    // it — is invisible work on the GUI thread during playback. Skip it; the
    // reel keeps playing from the controller's own queue and setShortsMode()
    // rebuilds the list once when the body comes back.
    if (m_shortsMode)
        return;
    if (!m_player->isActive()) {
        m_nextUpList->clearVideos();
        if (m_bottomWidget)
            m_bottomWidget->setVisible(false);
        m_relatedVideoId.clear();
        return;
    }
    const int idx = m_player->index();
    const VideoInfo cur = m_player->current();
    const int remaining = m_queue.size() - (idx + 1);
    const NextMode mode = nextMode();

    // Seeding: only Suggestions auto-fills the queue when few items are left.
    // Radio is generated by an explicit click from outside "A continuación"
    // (search, home, channel) and does NOT auto-reload when exhausted.
    // In a Shorts session "A continuación" is the reel sequence (the tab's
    // feed or the channel's Shorts tab): the related-videos seeding would
    // inject horizontal videos in the middle of the vertical queue.
    if (mode == NextMode::Suggestions && !m_player->shortsSession()
        && remaining <= 5 && !cur.id.isEmpty()
        && cur.id != m_relatedVideoId) {
        m_relatedVideoId = cur.id;
        NT_DEBUG("E2E nextUp seed mode=suggestions id=%s remaining=%d\n",
                 cur.id.toUtf8().constData(), remaining);
        m_yt->relatedVideos(cur.id);
    }

    // Complete list of the collection: the playing video stays marked
    // with a box and the skipped/already watched ones stay visible and eligible.
    m_nextUpList->showVideos(m_queue, VideoListView::ListMode);
    m_nextUpList->setCurrentRow(idx);
    if (m_queueCount)
        m_queueCount->setText(m_queue.isEmpty()
            ? QString()
            : nt::tr("common.videos").arg(m_queue.size()));
    // The queue lives INSIDE the page scroll: its height is adjusted to the
    // real content (rows × row height) so that the page scroll
    // moves the whole queue, with no duplicated internal scroll.
    const int rowH = m_nextUpList->sizeHintForRow(0);
    if (rowH > 0)
        m_nextUpList->setFixedHeight(qMax(1, m_queue.size()) * rowH);
    if (m_bottomWidget)
        m_bottomWidget->setVisible(!m_queue.isEmpty() && !m_inFullscreen);
}

// --- Shorts (vertical playback) --------------------------------------------

void WatchPage::setShortsMode(bool on)
{
    const bool transition = m_shortsMode != on;
    if (transition) {
        m_shortsMode = on;
        // Shorts have no playback controls over the video: the overlay box is
        // hidden on entering and showOverlayControls() keeps it out. The side
        // column and a tap on the video are the Shorts transport.
        if (on) {
            if (m_ctrlBar)
                m_ctrlBar->hide();
            if (m_qualityMenuActive && m_qualityMenu) {
                m_qualityMenu->hide();
                m_qualityMenuActive = false;
            }
        }
        if (m_playerContainer)
            m_playerContainer->setFillHeight(on);
        // The description/queue leave the page: the only content is the
        // player, which then gets the whole viewport height.
        const bool body = !on && !m_inFullscreen;
        if (m_midRow)
            m_midRow->setVisible(body);
        if (m_watchBody)
            m_watchBody->setVisible(body);
        if (m_bottomWidget)
            m_bottomWidget->setVisible(body && !m_queue.isEmpty());
        if (m_bottomSpacer)
            m_bottomSpacer->setVisible(body);
        if (m_topScroll) {
            m_topScroll->setVerticalScrollBarPolicy(
                on ? Qt::ScrollBarAlwaysOff : Qt::ScrollBarAsNeeded);
            if (on)
                m_topScroll->verticalScrollBar()->setValue(0);
        }
        if (!on && m_shortsBusy)
            m_shortsBusy->hide();
        if (!on) {
            m_shortsRefreshEnabled = false;
            hideShortsScrub();
            m_shortsScrubArmed = false;
            m_shortsScrubbing = false;
            if (m_shortsHoldTimer)
                m_shortsHoldTimer->stop();
            if (m_shortsLikePill)
                m_shortsLikePill->hide();
            m_shortsHoldFired = false;
            m_shortsHoldPaused = false;
            m_shortsPressWasDouble = false;
        }
    }
    // Leaving Shorts brings the body back: the list was left untouched while
    // off-screen (updateQueue() skips it in that mode), so rebuild it once on
    // the transition (not on every redundant setShortsMode(false)).
    if (!on && transition)
        updateQueue();
    updateShortsInfo();
    positionShortsChrome();
    NT_DEBUG("E2E shorts mode=%d\n", on ? 1 : 0);
}

void WatchPage::setShortsRefreshEnabled(bool on)
{
    if (m_shortsRefreshEnabled == on)
        return;
    m_shortsRefreshEnabled = on;
    if (m_shortsRefreshBtn)
        m_shortsRefreshBtn->setVisible(on);
    // The ⋮ overflow ("No me interesa" / "Ocultar canal") only makes sense for
    // the tab's reel feed, the same surface the refresh button belongs to.
    if (m_shortsMoreBtn)
        m_shortsMoreBtn->setVisible(on);
    if (m_shortsSide)
        m_shortsSide->adjustSize();
    if (m_shortsMode)
        positionShortsChrome();
}

void WatchPage::setShortsStatus(const QString &text, bool allowRetry)
{
    m_shortsStatusText = text;
    m_shortsStatusVisible = !text.isEmpty();
    m_shortsStatusAllowRetry = m_shortsStatusVisible && allowRetry;
    if (m_shortsBusyText)
        m_shortsBusyText->setText(text);
    if (m_shortsRetryBtn)
        m_shortsRetryBtn->setVisible(m_shortsStatusAllowRetry);
    if (m_shortsBusy) {
        const bool show = m_shortsMode && !m_inFullscreen
                          && m_shortsStatusVisible;
        m_shortsBusy->setVisible(show);
        if (show) {
            positionShortsChrome();
            m_shortsBusy->raise();
        }
    }
    updateShortsInfo();
}

void WatchPage::updateShortsInfo()
{
    nt::GuiPhaseScope phase("shorts::info");
    if (!m_shortsInfo || !m_shortsSide)
        return;
    const bool on = m_shortsMode && !m_inFullscreen
                    && !m_shortsStatusVisible && m_player->isActive()
                    && m_player->shortsSession();
    m_shortsSide->setVisible(on);
    if (!on) {
        m_shortsInfo->hide();
        // Invalidate the memo: coming back to Shorts with the same content
        // must re-run the full decoration (the panel was hidden just above).
        m_shortsInfoSig.clear();
        return;
    }
    const VideoInfo v = m_player->current();
    QStringList meta;
    if (v.viewCount > 0)
        meta << viewsLabel(v.viewCount);
    if (!v.publishedAt.isEmpty()) {
        const QString p = publishedLabel(v.publishedAt);
        if (!p.isEmpty())
            meta << p;
    }
    const bool hasAnyInfo = !v.channel.isEmpty() || !v.title.isEmpty()
                            || !meta.isEmpty();
    m_shortsInfo->setVisible(hasAnyInfo);
    // Cheap guard before the decoration. updateShortsInfo() is reached from a
    // dozen places (queue/current/detail/status/fullscreen/accent/channel-info)
    // and a single Short advance fires several of them; redoing the avatar
    // pixmap, ~8 vector icons, three unpolish/polish passes, the elided texts
    // and the relayout when nothing that changes the output changed is pure
    // GUI-thread work during playback. The signature covers every such input;
    // only a real change re-decorates. positionShortsChrome() still runs on
    // the cheap path and the container width is part of the signature, so a
    // resize takes the full path.
    const bool subscribed = !v.channelId.isEmpty()
                            && m_subs->isSubscribed(v.channelId);
    const bool canPrev = m_player->hasPrevious()
                         || m_player->shortsCanRequestPrev();
    const bool canNext = m_player->hasNext()
                         || m_player->shortsCanRequestNext();
    const int areaW = m_playerContainer ? m_playerContainer->width() : width();
    const char sep = '\x1f';
    QByteArray sig;
    sig.reserve(192);
    sig += QByteArray::number(v.viewCount);
    sig += sep; sig += v.channelId.toUtf8();
    sig += sep; sig += v.channel.toUtf8();
    sig += sep; sig += v.title.toUtf8();
    sig += sep; sig += v.publishedAt.toUtf8();
    sig += sep; sig += m_channelAvatarKey.toUtf8();
    sig += sep; sig += QByteArray::number(areaW);
    sig += sep; sig += QByteArray::number(m_liked ? 1 : 0);
    sig += sep; sig += QByteArray::number(m_disliked ? 1 : 0);
    sig += sep; sig += QByteArray::number(m_player->muted() ? 1 : 0);
    sig += sep; sig += QByteArray::number(subscribed ? 1 : 0);
    sig += sep; sig += QByteArray::number(m_shortsRefreshEnabled ? 1 : 0);
    sig += sep; sig += QByteArray::number(canPrev ? 1 : 0);
    sig += sep; sig += QByteArray::number(canNext ? 1 : 0);
    sig += sep; sig += nt::accentHex().toUtf8();
    sig += sep; sig += QByteArray::number(hasAnyInfo ? 1 : 0);
    if (sig == m_shortsInfoSig) {
        positionShortsChrome();
        return;
    }
    m_shortsInfoSig = sig;
    if (hasAnyInfo) {
        const QPixmap avatarPm = !m_channelAvatarKey.isEmpty()
            ? m_thumbs->pixmap(m_channelAvatarKey)
            : QPixmap();
        m_shortsChannelBtn->setIcon(
            !avatarPm.isNull()
                ? QIcon(nt::circularAvatar(avatarPm, 20))
                : nt::icon(nt::Icon::User, nt::kMuted, 16));
        m_shortsChannelBtn->setIconSize(QSize(20, 20));
        const QString chName = v.channel.isEmpty() ? nt::tr("shorts.channel")
                                                   : v.channel;
        const int margin = qMax(12, qMin(24, areaW / 40));
        const int maxInfoW = qMax(160, areaW - 44 - 3 * margin);
        const int infoW = qMin(maxInfoW, qMin(460, qMax(240, areaW / 3)));
        const int maxChW = qMax(120, infoW - 56);
        m_shortsChannelBtn->setText(
            m_shortsChannelBtn->fontMetrics().elidedText(
                chName, Qt::ElideRight, maxChW));
        m_shortsChannelBtn->setVisible(!v.channel.isEmpty());
        m_shortsTitle->setText(v.title);
        m_shortsTitle->setVisible(!v.title.isEmpty());
        m_shortsMeta->setText(meta.join(nt::tr("fmt.metaSep")));
        m_shortsMeta->setVisible(!meta.isEmpty());
    }
    auto paint = [](QPushButton *b, nt::Icon icon, bool active) {
        b->setIcon(nt::icon(icon, active ? QColor(nt::accentHex()) : nt::kMuted,
                            22));
        b->setProperty("active", active);
        b->style()->unpolish(b);
        b->style()->polish(b);
        b->update();
    };
    paint(m_shortsLikeBtn, nt::Icon::Thumb, m_liked);
    paint(m_shortsDislikeBtn, nt::Icon::ThumbDown, m_disliked);
    if (m_shortsMuteBtn) {
        m_shortsMuteBtn->setIcon(nt::playerIcon(
            m_player->muted() ? nt::PlayerIcon::Muted : nt::PlayerIcon::Volume,
            nt::kText, 22));
    }
    if (m_shortsSubBtn) {
        m_shortsSubBtn->setVisible(!v.channelId.isEmpty());
        m_shortsSubBtn->setText(subscribed ? nt::tr("channel.subscribed")
                                           : nt::tr("channel.subscribe"));
        m_shortsSubBtn->setProperty("subscribed", subscribed);
        m_shortsSubBtn->style()->unpolish(m_shortsSubBtn);
        m_shortsSubBtn->style()->polish(m_shortsSubBtn);
        m_shortsSubBtn->update();
    }
    if (m_shortsRefreshBtn) {
        m_shortsRefreshBtn->setVisible(m_shortsRefreshEnabled);
        m_shortsRefreshBtn->setIcon(
            nt::icon(nt::Icon::Refresh, nt::kText, 22));
    }
    if (m_shortsMoreBtn) {
        m_shortsMoreBtn->setVisible(m_shortsRefreshEnabled);
        m_shortsMoreBtn->setIcon(nt::icon(nt::Icon::More, nt::kText, 22));
    }
    m_shortsSide->adjustSize();
    m_shortsPrevBtn->setEnabled(canPrev);
    m_shortsPrevBtn->setIcon(
        nt::icon(nt::Icon::ArrowUp, canPrev ? nt::kText : nt::kDisabled, 22));
    // "Next" always works while the feed can bring more pages, even at the
    // last queued Short: PlayerController::next() asks for the next one.
    m_shortsNextBtn->setEnabled(canNext);
    m_shortsNextBtn->setIcon(
        nt::icon(nt::Icon::ArrowDown, canNext ? nt::kText : nt::kDisabled, 22));
    positionShortsChrome();
}

void WatchPage::positionShortsChrome()
{
    if (!m_shortsMode || !m_playerContainer)
        return;
    const QRect area(m_playerContainer->mapTo(this, QPoint(0, 0)),
                     m_playerContainer->size());
    if (area.width() <= 0 || area.height() <= 0)
        return;
    const int margin = qMax(12, qMin(24, area.width() / 40));
    const int maxInfoW = qMax(160, area.width() - 44 - 3 * margin);
    const int infoW = qMin(maxInfoW, qMin(460, qMax(240, area.width() / 3)));
    int infoH = m_shortsInfo->heightForWidth(infoW);
    if (infoH <= 0)
        infoH = m_shortsInfo->sizeHint().height();
    infoH = qBound(48, infoH, qMax(48, area.height() - 96));
    const int infoY = qMax(area.y() + margin, area.bottom() - infoH - 76);
    // Above the control bar (which sits at the bottom of the video).
    m_shortsInfo->setGeometry(area.x() + margin, infoY, infoW, infoH);
    const int sideH = m_shortsSide->sizeHint().height();
    const int sideY = qBound(area.y() + margin,
                             area.center().y() - sideH / 2,
                             qMax(area.y() + margin,
                                  area.bottom() - sideH - margin));
    m_shortsSide->setGeometry(area.right() - 44 - margin, sideY, 44, sideH);
    if (m_shortsBusy) {
        m_shortsBusy->setGeometry(area);
        if (m_shortsBusy->isVisible())
            m_shortsBusy->raise();
    }
    // The preview pill follows the drag; keep it inside the video area.
    if (m_shortsScrubBubble && m_shortsScrubbing) {
        const int bw = m_shortsScrubBubble->width();
        const int bh = m_shortsScrubBubble->height();
        int bx = m_shortsScrubBubble->x();
        bx = qBound(area.x(), bx, qMax(area.x(), area.right() - bw));
        const int by = area.center().y() - bh / 2;
        m_shortsScrubBubble->move(bx, by);
    }
    // Double-tap like feedback: centered over the video.
    if (m_shortsLikePill && m_shortsLikePill->isVisible()) {
        m_shortsLikePill->move(area.center().x() - m_shortsLikePill->width() / 2,
                               area.center().y()
                                   - m_shortsLikePill->height() / 2);
        m_shortsLikePill->raise();
    }
    if (m_shortsInfo->isVisible())
        m_shortsInfo->raise();
    if (m_shortsSide->isVisible())
        m_shortsSide->raise();
}

bool WatchPage::shortsScrubEnabled() const
{
    return m_shortsMode && !m_shortsStatusVisible && m_player->isActive()
           && m_player->shortsSession() && m_player->duration() > 0.0;
}

void WatchPage::updateShortsScrub(int globalX)
{
    if (!m_playerContainer || !m_shortsScrubBubble)
        return;
    const QRect globalArea(m_playerContainer->mapToGlobal(QPoint(0, 0)),
                           m_playerContainer->size());
    if (globalArea.width() <= 0)
        return;
    const double dur = m_player->duration();
    double frac = double(globalX - globalArea.x())
                  / double(qMax(1, globalArea.width()));
    frac = qBound(0.0, frac, 1.0);
    const double target = frac * dur;
    m_player->seek(target);
    // The bubble is a child of the page: work in page coordinates.
    const QRect area(m_playerContainer->mapTo(this, QPoint(0, 0)),
                     m_playerContainer->size());
    m_shortsScrubBubble->setText(fmtTime(target));
    m_shortsScrubBubble->adjustSize();
    const int bw = m_shortsScrubBubble->width();
    const int bh = m_shortsScrubBubble->height();
    int bx = mapFromGlobal(QPoint(globalX, 0)).x() - bw / 2;
    bx = qBound(area.x(), bx, qMax(area.x(), area.right() - bw));
    m_shortsScrubBubble->move(bx, area.center().y() - bh / 2);
    if (!m_shortsScrubBubble->isVisible())
        m_shortsScrubBubble->show();
    m_shortsScrubBubble->raise();
}

void WatchPage::hideShortsScrub()
{
    if (m_shortsScrubBubble)
        m_shortsScrubBubble->hide();
}

void WatchPage::toggleShortsLike()
{
    const VideoInfo v = m_player->current();
    if (v.id.isEmpty())
        return;
    m_favs->toggle(v.id);
    m_liked = m_favs->isFavorite(v.id);
    if (m_liked)
        m_disliked = false;
    // In Shorts mode this repaints the overlay's like button too.
    updateActionButtons();
    showShortsLikePill(m_liked);
}

void WatchPage::showShortsLikePill(bool liked)
{
    if (!m_shortsLikePill || !m_shortsMode)
        return;
    const QColor color = liked ? QColor(nt::accentHex()) : nt::kMuted;
    m_shortsLikePill->setPixmap(
        nt::icon(nt::Icon::Thumb, color, 56).pixmap(QSize(56, 56)));
    m_shortsLikePill->adjustSize();
    m_shortsLikePill->show();
    m_shortsLikePill->raise();
    positionShortsChrome();
    if (m_shortsLikeTimer)
        m_shortsLikeTimer->start();
}

void WatchPage::onRelatedReady(const QString &videoId,
                               const QVector<VideoInfo> &videos)
{
    if (videos.isEmpty() || videoId != m_relatedVideoId)
        return;
    const VideoInfo cur = m_player->current();
    if (cur.id != m_relatedVideoId)
        return;
    NT_DEBUG("E2E nextUp related append id=%s count=%d\n",
             videoId.toUtf8().constData(), (int)videos.size());
    m_player->appendVideos(videos);
}

void WatchPage::onRadioReady(const QString &videoId,
                             const QVector<VideoInfo> &videos)
{
    if (videoId != m_relatedVideoId)
        return;
    const VideoInfo cur = m_player->current();
    if (cur.id != m_relatedVideoId)
        return;
    if (!videos.isEmpty()) {
        NT_DEBUG("E2E nextUp radio append id=%s count=%d 1º=%s\n",
                 videoId.toUtf8().constData(), (int)videos.size(),
                 videos.first().title.toUtf8().constData());
        m_player->appendVideos(videos);
        return;
    }
    // Empty RDAMVM radio (neither panel nor mix in any client): last
    // resort with the flat /next of recommendations so as not to leave "A
    // continuación" empty. The onRelatedReady guard validates m_relatedVideoId.
    NT_DEBUG("E2E nextUp radio vacia -> fallback /next id=%s\n",
             videoId.toUtf8().constData());
    m_yt->relatedVideos(videoId);
}

void WatchPage::updateInfo()
{
    if (!m_player->isActive())
        return;
    updateMeta();
    updateChannelRow();
}

// Meta line (views · date) alone, without touching the channel row: retranslate()
// uses it so a language change does not re-request the channel avatar.
void WatchPage::updateMeta()
{
    if (!m_player->isActive())
        return;
    const VideoInfo v = m_player->current();
    QStringList meta;
    if (v.viewCount > 0)
        meta << viewsLabel(v.viewCount);
    if (!v.publishedAt.isEmpty()) {
        const QString p = publishedLabel(v.publishedAt);
        if (!p.isEmpty())
            meta << p;
    }
    m_meta->setText(meta.join(nt::tr("fmt.metaSep")));
}

// Called by MainWindow when the language changes. The transport tooltips and the
// "A continuación" title are live-bound; here the COMPOSED labels are re-applied:
// the title depends on the playback state, the channel button on the current
// video, the subscribe button on the subscription, the meta line and the queue
// counter are composed with data and the quality tooltip carries the resolution.
void WatchPage::retranslate()
{
    if (!m_player->isActive()) {
        m_title->setText(nt::tr("watch.playing"));
        m_channelBtn->setText(nt::tr("channel.title"));
        refreshQualityTooltip();
        return;
    }
    const VideoInfo v = m_player->current();
    m_title->setText(v.title);
    m_channelBtn->setText(v.channel.isEmpty() ? nt::tr("channel.title")
                                              : v.channel);
    updateSubscribeButton(m_subs->isSubscribed(v.channelId));
    updateMeta();
    if (m_queueCount)
        m_queueCount->setText(m_queue.isEmpty()
            ? QString()
            : nt::tr("common.videos").arg(m_queue.size()));
    refreshQualityTooltip();
    if (m_shortsMode)
        updateShortsInfo();
}

void WatchPage::updateChannelRow()
{
    if (!m_player->isActive())
        return;
    const VideoInfo v = m_player->current();
    m_channelBtn->setText(v.channel.isEmpty() ? nt::tr("channel.title")
                                              : v.channel);
    m_channelAvatarKey.clear();
    m_channelAvatarUrl.clear();
    const QIcon placeholder = nt::icon(nt::Icon::User, nt::kMuted, 20);
    if (!v.channelId.isEmpty()) {
        m_channelAvatarKey = QStringLiteral("ch_%1").arg(v.channelId);
        const QPixmap pm = m_thumbs->pixmap(m_channelAvatarKey);
        if (!pm.isNull()) {
            m_channelBtn->setIcon(avatarWithGap(nt::circularAvatar(pm, 40), 40, 3));
        } else {
            m_channelBtn->setIcon(placeholder);
            // Requests channel data (name and avatar) if missing.
            m_yt->channelInfo(v.channelId);
        }
    } else {
        m_channelBtn->setIcon(placeholder);
    }
    updateSubscribeButton(m_subs->isSubscribed(v.channelId));
}

void WatchPage::updateSubscribeButton(bool subscribed)
{
    m_subscribeBtn->setText(subscribed ? nt::tr("channel.subscribed")
                                       : nt::tr("channel.subscribe"));
    m_subscribeBtn->setIcon(QIcon());
    // Same #subscribe rule as the channel sheet button: both
    // states are decided by the `subscribed` property and the accent comes from
    // @ACCENT@. Re-polish required when changing the property.
    m_subscribeBtn->setProperty("subscribed", subscribed);
    m_subscribeBtn->style()->unpolish(m_subscribeBtn);
    m_subscribeBtn->style()->polish(m_subscribeBtn);
    m_subscribeBtn->update();
}

void WatchPage::updateSubscription(const VideoInfo &v, bool subscribe)
{
    if (!subscribe) {
        m_subs->remove(v.channelId);
    } else {
        m_subs->add(v.channelId, v.channel, m_channelAvatarUrl);
    }
    updateSubscribeButton(subscribe);
}

void WatchPage::updateActionButtons()
{
    auto paint = [](QPushButton *b, nt::Icon icon, bool active) {
        b->setIcon(nt::icon(icon, active ? QColor(nt::accentHex())
                                         : nt::kMuted, 20));
        b->setIconSize(QSize(20, 20));
        // Both states live in the global QSS (#actionChip) and are told apart by
        // the boolean property `active`, just like the Subscribe button. The
        // accent comes from @ACCENT@, so a color change repaints it on its own
        // and there is no longer a need to redo the stylesheet here.
        b->setProperty("active", active);
        // The property changes the selector, so it must be re-polished: without this
        // Qt does not resolve the rules again and the button keeps the previous
        // state (for example, "Me gusta" pressed that is not shown as marked).
        b->style()->unpolish(b);
        b->style()->polish(b);
        b->update();
    };
    paint(m_likeBtn, m_likeIcon, m_liked);
    paint(m_dislikeBtn, m_dislikeIcon, m_disliked);
    paint(m_shareBtn, m_shareIcon, false);
    paint(m_starBtn, m_isStarred ? m_starFilledIcon : m_starIcon, m_isStarred);
    paint(m_watchLaterBtn, m_watchLaterIcon, m_watchLaterMarked);
    paint(m_playlistBtn, m_playlistIcon, false);
    if (m_shortsMode)
        updateShortsInfo();
}

void WatchPage::showQueueRowMenu(int index, const VideoInfo &video,
                                 const QPoint &globalPos)
{
    if (video.id.isEmpty())
        return;
    QMenu menu(this);

    // Own action of the queue. The playing video is not removed from the
    // queue (see PlayerController::removeFromQueue), so in its row the
    // action does not appear instead of appearing without doing anything.
    if (index != m_player->index()) {
        QAction *rem = menu.addAction(nt::tr("watch.removeFromQueue"));
        connect(rem, &QAction::triggered, this, [this, index]() {
            // On the next loop iteration, with the menu closed: removing it deletes the row
            // from the list the popup was born from.
            QTimer::singleShot(0, this, [this, index]() {
                m_player->removeFromQueue(index);
            });
        });
    }

    nt::RowMenuHooks hooks;
    hooks.onNewPlaylist = [this](const QString &videoId) {
        promptNewPlaylist(videoId);
    };
    hooks.onChannel = [this](const QString &channelId, const QString &name) {
        emit channelRequested(channelId, name);
    };
    nt::addRowMenuActions(&menu, video, m_watchLater, m_playlists, hooks);

    menu.exec(globalPos);
}

void WatchPage::showPlaylistMenu()
{
    showPlaylistMenuAt(m_playlistBtn);
}

void WatchPage::showPlaylistMenuAt(QWidget *anchor)
{
    if (!m_player->isActive())
        return;
    const VideoInfo v = m_player->current();
    if (v.id.isEmpty())
        return;

    QMenu menu(this);
    const auto playlists = m_playlists->all();
    bool anyAdded = false;
    for (const PlaylistItem &p : playlists) {
        const bool contains = m_playlists->contains(p.id, v.id);
        if (contains)
            anyAdded = true;
        // No check glyph: "✔" (U+2714) is not in the default font and
        // came out as a dot. The "(ya está)" already says the same.
        const QString label = contains
            ? nt::tr("row.already").arg(p.title)
            : p.title;
        QAction *act = menu.addAction(label);
        act->setEnabled(!contains);
        connect(act, &QAction::triggered, this,
                [this, p, v]() { m_playlists->addVideo(p.id, v.id); });
    }
    menu.addSeparator();
    QAction *newAct = menu.addAction(nt::tr("row.newPlaylist"));
    connect(newAct, &QAction::triggered, this, [this, v]() {
        promptNewPlaylist(v.id);
    });
    if (playlists.isEmpty() && !anyAdded)
        menu.addAction(nt::tr("watch.noPlaylists"))->setEnabled(false);
    menu.exec(anchor ? anchor->mapToGlobal(QPoint(0, anchor->height()))
                     : QCursor::pos());
}

// Player "New playlist": nt::inputText, the SAME dialog used by
// Library, History and Playlist. Before, the Player had its own
// QFrame#popupDialog with the field here (child of the page, with no veil and no modal, and
// not closing with Escape), so the same action looked and behaved
// in three ways depending on where it was requested from. The playlist is created AFTER
// closing the dialog, not before: the text only arrives if the user accepts.
void WatchPage::promptNewPlaylist(const QString &videoId)
{
    QString name;
    if (!nt::inputText(this, nt::tr("playlist.newName"),
                       nt::tr("playlist.nameField"), QString(),
                       nt::tr("playlist.create"), &name))
        return;
    if (name.isEmpty())
        return;
    const QString id = m_playlists->create(name);
    if (id.isEmpty())
        return;
    if (!videoId.isEmpty())
        m_playlists->addVideo(id, videoId);
}

void WatchPage::onChannelInfo(const ChannelInfo &channel)
{
    if (!m_player->isActive())
        return;
    const VideoInfo v = m_player->current();
    if (channel.id != v.channelId)
        return;
    if (!channel.name.isEmpty()) {
        m_channelBtn->setText(channel.name);
        if (v.channel.isEmpty()) {
            VideoInfo d;
            d.id = v.id;
            d.channel = channel.name;
            m_player->applyCurrentDetail(d);
        }
        if (m_shortsMode)
            updateShortsInfo();
    }
    m_channelAvatarKey = QStringLiteral("ch_%1").arg(channel.id);
    if (!channel.avatarUrl.isEmpty()) {
        m_channelAvatarUrl = channel.avatarUrl;
        m_thumbs->requestChannelAvatar(channel.id, channel.avatarUrl);
        if (m_subs->isSubscribed(channel.id))
            m_subs->setAvatar(channel.id, channel.avatarUrl);
    }
}

void WatchPage::onAvatarReady(const QString &key)
{
    if (key != m_channelAvatarKey)
        return;
    const QPixmap pm = m_thumbs->pixmap(key);
    if (!pm.isNull()) {
        m_channelBtn->setIcon(avatarWithGap(nt::circularAvatar(pm, 40), 40, 3));
        if (m_shortsChannelBtn) {
            m_shortsChannelBtn->setIcon(nt::circularAvatar(pm, 20));
            m_shortsChannelBtn->setIconSize(QSize(20, 20));
        }
    }
}

// The backend already knows the real duration of the media (mpv's or the
// FfmpegBackend audio clock). Videos opened from search/home/channel arrive
// with durationSeconds=0, and "Continuar viendo" discards everything without
// duration in the cache: that is why a video watched for several minutes never appeared
// there. ONLY the duration is filled in and what is already cached is respected (the upsert is
// an INSERT OR REPLACE, putting a queue item with empty fields would erase them).
void WatchPage::onDurationKnown(double seconds)
{
    const int dur = qRound(seconds);
    if (dur <= 0 || !m_cache || !m_player->isActive())
        return;
    const VideoInfo cur = m_player->current();
    if (cur.id.isEmpty())
        return;
    VideoInfo cached;
    const bool known = m_cache->get(cur.id, cached);
    // The player response is the AUTHORITATIVE source of whether the media is a live
    // (videoDetails.isLive, already wired up to currentIsLive()): the
    // mark is written next to the duration so Home/Library paint it without waiting
    // to re-analyze a renderer. A live broadcast provides a duration that
    // grows with time (the "so far"), so the equality guard does not
    // cut it; isLive is also compared for the rare case of a repeated duration with
    // the state changed.
    const bool live = m_player->currentIsLive();
    const bool isShort = cur.isShort || (known && cached.isShort);
    if (known && cached.durationSeconds == dur && cached.isLive == live
        && cached.isShort == isShort)
        return; // already up to date: do not write for no reason
    if (known) {
        // Fill in only what is missing: the upsert is INSERT OR REPLACE, so
        // putting the queue item as is would erase what is already cached.
        if (cached.title.isEmpty())
            cached.title = cur.title;
        if (cached.channel.isEmpty())
            cached.channel = cur.channel;
        if (cached.channelId.isEmpty())
            cached.channelId = cur.channelId;
        if (cached.thumbnailUrl.isEmpty())
            cached.thumbnailUrl = cur.thumbnailUrl;
        if (cached.viewCount == 0)
            cached.viewCount = cur.viewCount;
        if (cached.publishedAt.isEmpty())
            cached.publishedAt = cur.publishedAt;
        cached.durationSeconds = dur;
        cached.isLive = live;
        cached.isShort = isShort;
    } else {
        cached = cur;
        cached.durationSeconds = dur;
        cached.isLive = live;
        cached.isShort = isShort;
    }
    m_cache->upsert(cached);
}

void WatchPage::onDetailFailed(const QString &videoId)
{
    if (!isCurrentVideo(videoId))
        return;
    // No client returned metadata; do not leave "Cargando detalles…"
    // stuck. It shows what is already known from the queue element.
    m_fetchingDetail = false;
    m_description.clear();
    m_descLabel->hide();
    updateInfo();
}

void WatchPage::onDetailReady(const VideoInfo &video, const QString &desc,
                              qint64 likes, const QVector<FormatInfo> &formats)
{
    Q_UNUSED(formats);
    if (!isCurrentVideo(video.id))
        return;
    m_player->applyCurrentDetail(video);
    m_title->setText(m_player->current().title);
    {
        nt::GuiPhaseScope phase("detail::channelRow");
        updateChannelRow();
    }
    m_fetchingDetail = false;
    m_likeCount = likes;
    {
        // Parses the description HTML into a rich-text QLabel on the GUI
        // thread. It lands in the first second of every Short (the /next
        // round-trip), exactly when mpv is painting the first frame.
        nt::GuiPhaseScope phase("detail::description");
        applyDescription(desc);
    }
    QStringList meta;
    if (video.viewCount > 0)
        meta << viewsLabel(video.viewCount);
    if (!video.publishedAt.isEmpty()) {
        const QString p = publishedLabel(video.publishedAt);
        if (!p.isEmpty())
            meta << p;
    }
    meta << nt::tr("watch.likes").arg(likes);
    m_meta->setText(meta.join(nt::tr("fmt.metaSep")));
    // The detail just filled in what was missing in the queue item (channel,
    // id, views, date) via applyCurrentDetail: the list is repainted so that
    // the playing video's row already shows the three fields.
    updateQueue();
    if (m_shortsMode)
        updateShortsInfo();
    // The /next videoMetadataRenderer does NOT bring duration. Since the upsert is
    // INSERT OR REPLACE, storing it as is would set duration=0 and erase the
    // real duration already cached by onDurationKnown(). "Continuar viendo" filters
    // by duration > 0, so losing it would drop the video from the list.
    VideoInfo toCache = video;
    if (m_cache) {
        nt::GuiPhaseScope phase("detail::cacheUpsert");
        VideoInfo known;
        const bool hasKnown = m_cache->get(toCache.id, known);
        if (toCache.durationSeconds <= 0 && hasKnown && known.durationSeconds > 0)
            toCache.durationSeconds = known.durationSeconds;
        toCache.isShort = toCache.isShort || (hasKnown && known.isShort)
                          || m_player->current().isShort;
        m_cache->upsert(toCache);
    }
}

// Translated detail of the current video (/next): title and description in the
// requested "hl" language. It is applied if the video matches and the language is not
// "original" (when it is original, the Innertube detail already shows what
// YouTube delivers by default and we do not want to overwrite it).
void WatchPage::onCurrentDetailReady(const QString &videoId,
                                     const QString &title,
                                     const QString &description)
{
    NT_DEBUG("E2E currentDetail app id=%s title=%d desc=%d\n",
             videoId.toUtf8().constData(), title.size(), description.size());
    if (!isCurrentVideo(videoId))
        return;
    const QString audioLang = m_yt->audioLanguage();
    // If the user asked for "original", do not overwrite the description
    // (youtube delivers in the channel's language; the hl=es fix already preserves
    // Spanish speakers). Only apply for explicit languages.
    if (audioLang.isEmpty())
        return;
    if (!title.isEmpty()) {
        m_player->renameCurrent(videoId, title);
        m_title->setText(title);
        if (m_shortsMode)
            updateShortsInfo();
    }
    if (!description.isEmpty())
        applyDescription(description);
}

// True if the given video is the one playing.
bool WatchPage::isCurrentVideo(const QString &videoId) const
{
    return m_player->isActive() && videoId == m_player->current().id;
}

// Paints the video description as the HTML of the shared helper
// (format::descriptionHtml: accent links + line breaks) and saves the
// plain text. It grows to full height (no cap or "Ver más"). Empty = hides
// the description.
void WatchPage::applyDescription(const QString &description)
{
    m_description = description;
    if (description.isEmpty()) {
        m_descLabel->hide();
        if (m_descCard)
            m_descCard->hide();
        return;
    }
    QString rich = descriptionHtml(description);
    m_descLabel->setText(rich);
    // No height cap: the description shows in full.
    m_descLabel->setMaximumHeight(QWIDGETSIZE_MAX);
    m_descLabel->show();
    if (m_descCard)
        m_descCard->show();
}

void WatchPage::onPhaseChanged(const QString &phase)
{
    if (m_qualityMenuActive) {
        m_qualityMenu->hide();
        m_qualityMenuActive = false;
    }
    if (phase == QLatin1String("loading")) {
        m_overlay->setCurrentIndex(1);
    } else if (phase == QLatin1String("error")) {
        m_errorLabel->setText(m_player->errorMessage());
        m_overlay->setCurrentIndex(2);
    } else {
        m_overlay->setCurrentIndex(0);
    }
    updateOverlayIcons();
    if (m_overlay->currentIndex() == 0)
        showOverlayControls();
    else
        hideOverlayControls();
    // Auto: the memory (quality_auto) only changes with an explicit
    // menu choice (see onQualityChanged); when a video ends the
    // player is not touched nor is the resolution raised on the fly.
    NT_DEBUG("E2E overlay visible=%d idx=%d\n", m_overlay->isVisible(),
             m_overlay->currentIndex());
    const QPoint qp = m_quality->mapToGlobal(QPoint(0, 0));
    NT_DEBUG("E2E combo geo global=(%d,%d) %dx%d\n", qp.x(), qp.y(),
             m_quality->width(), m_quality->height());
    if (QWidget *tw = m_quality->window())
        NT_DEBUG("E2E win-top global=(%d,%d) size=%dx%d combo-rel=(%d,%d)\n",
                 tw->mapToGlobal(QPoint(0, 0)).x(),
                 tw->mapToGlobal(QPoint(0, 0)).y(), tw->width(), tw->height(),
                 qp.x() - tw->mapToGlobal(QPoint(0, 0)).x(),
                 qp.y() - tw->mapToGlobal(QPoint(0, 0)).y());
}

void WatchPage::onPositionChanged(double position, double duration)
{
    // A live has no "final duration": mpv reports 0 (pure HLS live) or the
    // "so far" duration, which grows/or oscillates with each segment. With the
    // pos/dur bar the percentage jumps backwards when the duration changes.
    // It is treated like YouTube: playhead at the right edge (the live's
    // "now"), "EN VIVO" mark and the time since the broadcast in negative.
    // The DETECTION uses sustained evidence (nt::LiveDetector): a VOD materializes
    // its duration once and keeps it stable, a live changes it with each
    // segment; and if the duration stabilizes, it unlocks (false positive
    // → normal bar and seek recovered). A normal video is never marked.
    NT_DEBUG("E2E tick pos=%.1f dur=%.1f\n", position, duration);
    // Feed the Qt subtitle overlay (it only repaints when the cue changes).
    if (m_subtitleOverlay)
        m_subtitleOverlay->setPosition(position);
    // Synthetic AV1 HLS (built by the app from a finite fMP4):
    // by construction it CANNOT be a live, and mpv reports unstable durations
    // there (they grow/reset while the BYTERANGE ranges are loaded),
    // which in a real live are the signal. This stream is EXCLUDED from
    // detection: never "EN VIVO", normal bar and seek always operational.
    const bool appStream = !m_player->currentCanBeLive();
    if (appStream && m_liveMedia) {
        m_liveMedia = false;
        m_ovSeek->setLive(false);
        m_liveDurPeak = 0.0;
        updateClockChip();
        NT_DEBUG("E2E live released (app stream) pos=%.1f dur=%.1f\n",
                 position, duration);
    }
    // AUTHORITATIVE signal (player response videoDetails.isLive): YouTube
    // declares the media as a current live -> enter EN VIVO mode
    // INSTANTLY, without waiting for the 2 duration rises (and it covers pure
    // lives with dur=0, which never produce rises). The detector still
    // governs the exit: if the duration stabilizes (finished live),
    // it unlocks on its own after ~15 s as always.
    if (!appStream && m_player->currentIsLive())
        m_liveDet.forceLive();
    const bool live = !appStream && m_liveDet.feed(duration);
    if (live != m_liveMedia) {
        m_liveMedia = live;
        m_ovSeek->setLive(live);
        NT_DEBUG("E2E live %s pos=%.1f dur=%.1f\n",
                 live ? "detect" : "released", position, duration);
        // Negative clock from zero on each (re)entry.
        m_liveDurPeak = 0.0;
    }
    QSignalBlocker blockOv(m_ovSeek);
    m_lastPos = position;
    m_lastDur = duration;
    if (m_liveMedia) {
        // Bar at the end: the playhead glued to the right edge and the live's
        // history fills backwards. The negative clock uses the PEAK
        // duration seen (monotonic, without the back-and-forth of the DVR
        // window); without a known duration only the mark remains.
        m_ovSeek->setRange(0, 1);
        m_ovSeek->setValue(1);
        m_liveDurPeak = qMax(m_liveDurPeak, duration);
    } else {
        m_ovSeek->setRange(0, duration > 0 ? qRound(duration) : 0);
        if (!m_ovSeek->isSeeking())
            m_ovSeek->setValue(qRound(position));
    }
    // The chip is rebuilt from m_lastPos / m_lastDur (and the live mark). The
    // "EN VIVO" accent re-polish lives in updateClockChip(), the single place
    // that owns the dynamic property.
    updateClockChip();
    // "Anterior" is enabled on crossing the restart threshold (advanced); the
    // change is only applied when it differs, so it is not repainted every second.
    if (m_ovPrevBtn) {
        const bool available = m_player->previousAvailable();
        if (m_ovPrevBtn->isEnabled() != available)
            m_ovPrevBtn->setEnabled(available);
    }
}

void WatchPage::onQualityChanged(int index)
{
    const int height = idxToQuality(index);
    NT_DEBUG("E2E qualityChanged index=%d -> %dp auto=%d\n", index, height,
             m_autoQuality ? 1 : 0);
    m_player->setMaxHeight(height);
    if (m_autoQuality) {
        // In Auto the menu does not leave the mode: the choice becomes the LAST
        // memorized resolution (quality_auto) and the next video reuses it.
        m_autoHeight = height;
        if (m_settings)
            m_settings->set(QStringLiteral("quality_auto"),
                            QString::number(height));
    } else if (m_settings) {
        // Fixed quality: it is persisted as an explicit value (leaves Auto).
        m_settings->set(QStringLiteral("quality"), QString::number(height));
    }
    if (m_player->isActive())
        m_player->switchQuality();
}

// Real video heights (Innertube adaptiveFormats) for the video being
// played. With Auto the stream is capped to the memorized quality (e.g.
// 360) and the loaded file does not bring the higher tracks, so the stream
// ceiling is useless for the menu; this data does reflect what the video offers.
// The variants of the video (height, codec and real size): they are what the
// menu of the download offers. They come with the player response, so the
// menu does not have to ask YouTube for anything.
void WatchPage::onStreamVariants(const QString &videoId,
                                  const QVector<VideoVariant> &variants)
{
    if (variants.isEmpty() || !m_player->isActive())
        return;
    // Only for the video being played: discard the ones of another video.
    if (!isCurrentVideo(videoId))
        return;
    m_variants = variants;
    NT_DEBUG("E2E streamVariants video=%s n=%d\n",
             videoId.toUtf8().constData(), int(variants.size()));
}

void WatchPage::onStreamHeights(const QString &videoId,
                                const QVector<int> &heights)
{
    if (heights.isEmpty() || !m_player->isActive())
        return;
    // Only for the video being played: discard delayed resolutions.
    if (!isCurrentVideo(videoId))
        return;
    int maxH = 0;
    for (int h : heights) {
        if (h > maxH)
            maxH = h;
    }
    if (maxH <= 0)
        return;
    m_availableMaxH = maxH;
    NT_DEBUG("E2E streamHeights video=%s max=%d n=%d\n",
             videoId.toUtf8().constData(), maxH, int(heights.size()));
    // Reapply with the real video ceiling (not the filtered stream's).
    applyQualityLimits(m_availableMaxH);
}

// Hides the resolution menu items above the real ceiling: the video's
// (Innertube m_availableMaxH) if known; if not, the loaded file's
// one. The items are hidden (not removed) to preserve the indices of
// idxToQuality(); a value <= 0 (failed query or FILE_LOADED with no tracks) does not
// touch the menu. For sub-360p clips all stay hidden and the button shows the
// real height (see onVideoSizeChanged).
// The menu of the download: the resolutions of this video and the option of
// only the audio (an mp3). It is a QMenu like the one of the three dots of a
// row: it appears where the button is and it is dismissed with Escape.
//
// It asks for NOTHING: the resolutions are the ones the quality menu already
// offers, with the ones this video does not have already hidden. So clicking
// the download button does not have to ask YouTube for anything.
void WatchPage::showDownloadMenu()
{
    const VideoInfo v = m_player->current();
    if (v.id.isEmpty())
        return;
    // The variants of the video (height, codec and real size). When the
    // player does not know them (it resolved before the player response
    // arrived), the resolutions alone are offered: the menu falls back to
    // the list of the quality menu.
    QVector<VideoVariant> variants = m_variants;
    if (variants.isEmpty()) {
        const QVector<int> heights = availableHeights();
        for (int h : heights) {
            VideoVariant var;
            var.height = h;
            variants.append(var);
        }
    }
    if (variants.isEmpty())
        return;
    // Where the menu appears: the corner of the button.
    const QPoint pos = m_downloadBtn->mapToGlobal(
        QPoint(0, m_downloadBtn->height()));
    dl::DownloadChoice choice;
    // The codec that the PC can reproduce: it is the one that the setting
    // of the hardware profile says, and it is the one that the submenu
    // marks as "recommended".
    const QString recommended = recommendedCodec();
    if (!dl::askDownloadOptions(this, variants, pos, recommended, &choice))
        return;
    emit downloadRequested(v.id, v.title, v.channel, choice.height,
                          choice.codec, choice.audioOnly);
}

// The codec that this PC can reproduce, from the hardware profile.
//
// The profile is the one that the HwProbe decided (and that the reactive
// ladder can lower at runtime): "av1-hw" -> the AV1, "vp9-hw" -> the VP9,
// "h264-hw" and "soft-all" -> the H264 (the one that every machine plays).
//
// It is the DOWNLOADED file that is marked, not the one that is played: the
// recommendation is about the machine, and the file is the same.
QString WatchPage::recommendedCodec() const
{
    const QString profile = m_settings
        ? m_settings->getString(QStringLiteral("codec_profile"), QString())
        : QString();
    if (profile == QLatin1String("av1-hw"))
        return QStringLiteral("av1");
    if (profile == QLatin1String("vp9-hw"))
        return QStringLiteral("vp9");
    // h264-hw, soft-all and an unknown profile: the H264 is the one that
    // every machine reproduces.
    return QStringLiteral("h264");
}

// The resolutions this video has, from the highest to the lowest: the same
// list the quality menu offers, with the ones that are not available already
// hidden (applyQualityLimits hides them).
QVector<int> WatchPage::availableHeights() const
{
    QVector<int> out;
    for (int i = 0; i < int(m_qualityItems.size()); ++i) {
        if (m_qualityItems.at(i) && m_qualityItems.at(i)->isVisible())
            out.append(kQualityHeights[i]);
    }
    if (out.isEmpty()) {
        for (int i = kQualityCount - 1; i >= 0; --i)
            out.append(kQualityHeights[i]);
    }
    return out;
}

void WatchPage::applyQualityLimits(int maxVideoHeight)
{
    if (m_availableMaxH > 0)
        maxVideoHeight = m_availableMaxH;
    if (maxVideoHeight <= 0 || m_qualityItems.isEmpty())
        return;
    NT_DEBUG("E2E qualityLimits apply max=%d items=%d\n",
             maxVideoHeight, int(m_qualityItems.size()));
    for (int i = 0; i < int(m_qualityItems.size()); ++i) {
        QPushButton *b = m_qualityItems.at(i);
        if (!b)
            continue;
        b->setVisible(kQualityHeights[i] <= maxVideoHeight);
    }
    m_qualityMenu->adjustSize();
}

int WatchPage::qualityIndexForHeight(int height) const
{
    int best = 0;
    for (int i = 0; i < kQualityCount; ++i) {
        if (kQualityHeights[i] <= height)
            best = i;
        else
            break;
    }
    return best;
}

void WatchPage::onVideoSizeChanged(int width, int height)
{
    if (height <= 0 || !m_player->isActive())
        return;
    const int nomH = nominalVideoHeight(width, height);
    m_videoHeight = nomH;
    // Requested quality (the last one saved by the user or when clicking the menu):
    // the button must show that quality while the file has it.
    const int requested = idxToQuality(m_qualityIndex);
    const int visible = (requested <= nomH) ? requested : nomH;
    // The quality button is the settings icon: the active resolution lives in
    // the tooltip (the text chip left with the new row).
    m_quality->setToolTip(
        nt::tr("watch.qualityTip").arg(visible));
    // If a Short was opened directly via /shorts/<id> URL, persist isShort once
    // the real vertical frame dimensions arrive so it stays out of Continue Watching.
    if (m_cache && reels::thumbnailIsVertical(width, height)) {
        const VideoInfo cur = m_player->current();
        if (!cur.id.isEmpty()) {
            VideoInfo cached;
            if (m_cache->get(cur.id, cached)) {
                if (!cached.isShort) {
                    cached.isShort = true;
                    m_cache->upsert(cached);
                }
            } else {
                VideoInfo toCache = cur;
                toCache.isShort = true;
                m_cache->upsert(toCache);
            }
        }
    }
    // The menu is anchored with m_quality->mapTo(anchor, ...) when it opens
    // (toggleQualityMenu), so it follows the button without readjusting anything here.
    NT_DEBUG("E2E combo sync %dx%d nom=%d requested=%d button=%d\n",
             width, height, nomH, requested, visible);
}

int WatchPage::idxToQuality(int idx) const
{
    if (idx >= 0 && idx < kQualityCount)
        return kQualityHeights[idx];
    return 720;
}

void WatchPage::setQualityIndex(int index)
{
    m_qualityIndex = index;
    onQualityChanged(index);
    refreshQualityTooltip();
}

// The gear is icon-only: its tooltip carries the active resolution (the old text
// chip left with the new row). Composed here so retranslate() can redo it in the
// new language; onVideoSizeChanged already writes m_videoHeight when it knows it.
void WatchPage::refreshQualityTooltip()
{
    if (!m_quality)
        return;
    if (m_videoHeight > 0) {
        const int requested = idxToQuality(m_qualityIndex);
        m_quality->setToolTip(
            nt::tr("watch.qualityTip").arg(qMin(requested, m_videoHeight)));
    } else {
        m_quality->setToolTip(nt::tr("player.quality"));
    }
}

void WatchPage::toggleQualityMenu()
{
    if (m_qualityMenuActive) {
        m_qualityMenu->hide();
        m_qualityMenuActive = false;
        return;
    }
    QWidget *anchor = m_qualityMenuAnchor ? m_qualityMenuAnchor : m_quality;
    const QPoint btnPos = m_quality->mapTo(anchor, QPoint(0, 0));
    int mx = btnPos.x() - m_qualityMenu->width() + m_quality->width();
    mx = qBound(8, mx, anchor->width() - m_qualityMenu->width() - 8);
    m_qualityMenu->move(mx, btnPos.y() - m_qualityMenu->height() - 6);
    m_qualityMenu->show();
    m_qualityMenu->raise();
    m_qualityMenuActive = true;
    const QPoint mg = m_qualityMenu->mapToGlobal(QPoint(0, 0));
    NT_DEBUG("E2E menu shown global=(%d,%d) size=%dx%d\n",
             mg.x(), mg.y(), m_qualityMenu->width(),
             m_qualityMenu->height());
    if (QWidget *tw = m_quality->window())
        NT_DEBUG("E2E win-top global=(%d,%d) size=%dx%d\n",
                 tw->mapToGlobal(QPoint(0, 0)).x(),
                 tw->mapToGlobal(QPoint(0, 0)).y(),
                 tw->width(), tw->height());
}

void WatchPage::onPlayPause()
{
    m_player->playPause();
}

void WatchPage::onToggleMute()
{
    m_player->toggleMute();
    // Persist current mute (and volume in case the overlay changed it
    // without going through the mini bar slider).
    if (m_settings) {
        m_settings->set(QStringLiteral("volume"),
                        QString::number(int(m_player->volume())));
        m_settings->set(QStringLiteral("volume_muted"),
                        m_player->muted() ? QStringLiteral("1")
                                          : QStringLiteral("0"));
    }
    updateOverlayIcons();
}

void WatchPage::onNextUpActivated(int index, const VideoInfo &video)
{
    if (video.isPlaylistEntry() && !video.playlistId.isEmpty()) {
        const QString prefVideo = !video.isPlaylist() ? video.id : QString();
        emit playlistRequested(video.playlistId, prefVideo);
        return;
    }
    m_player->playIndex(index);
}

// Fullscreen of ONLY the video area (+ control bar), not the whole
// app: the info/queue blocks are hidden so the player area
// fills the whole page; MainWindow takes care of the window.
void WatchPage::toggleFullscreen()
{
    if (m_inFullscreen)
        leaveFullscreen();
    else
        enterFullscreen();
}

void WatchPage::enterFullscreen()
{
    if (m_inFullscreen)
        return;
    m_inFullscreen = true;
    if (m_playerContainer)
        m_playerContainer->setFullscreen(true);
    // Video-ONLY fullscreen: the Back button + description + queue are hidden.
    // With everything in the single scroll, hiding them leaves the content = only video and
    // widgetResizable stretches it to the whole page (without reparenting the player).
    // The "Volver" link is hidden in fullscreen, where only
    // the video should remain. There is no longer a fixed bar leaving a strip: the link lives inside
    // the overlay and showOverlayControls does not show it again here because the
    // guard above (m_inFullscreen) takes it into account.
    if (m_back)
        m_back->hide();
    if (m_watchBody)
        m_watchBody->hide();
    if (m_bottomWidget)
        m_bottomWidget->hide();
    // The WHOLE row of the description and of the queue: hiding only its two
    // blocks left the row (279 px tall) taking space at the bottom.
    if (m_midRow)
        m_midRow->hide();
    // The space at the end goes to the player (hidden = it takes nothing).
    if (m_bottomSpacer)
        m_bottomSpacer->hide();
    if (m_shortsBusy)
        m_shortsBusy->hide();
    if (m_shortsMode)
        updateShortsInfo();
    if (m_topScroll)
        m_topScroll->verticalScrollBar()->setValue(0);
    if (m_overlay->currentIndex() == 0)
        showOverlayControls();
    emit fullscreenToggled(true);
    NT_DEBUG("E2E fullscreen enter\n");
}

void WatchPage::leaveFullscreen()
{
    if (!m_inFullscreen)
        return;
    m_inFullscreen = false;
    if (m_playerContainer)
        m_playerContainer->setFullscreen(false);
    // On exit the link is not forced: if the controls are visible (they usually
    // move right before leaving) it comes back with them, and if not, it will appear on the
    // next mouse movement over the video, which is the new rule.
    if (m_back && m_ctrlBar && m_ctrlBar->isVisible())
        m_back->show();
    // In Shorts the page is the vertical player: the description/queue do
    // NOT come back on leaving fullscreen.
    const bool body = !m_shortsMode;
    if (m_midRow)
        m_midRow->setVisible(body);
    if (m_watchBody)
        m_watchBody->setVisible(body);
    if (m_bottomWidget)
        m_bottomWidget->setVisible(body);
    if (m_bottomSpacer)
        m_bottomSpacer->setVisible(body);
    if (m_shortsMode) {
        updateShortsInfo();
        setShortsStatus(m_shortsStatusText, m_shortsStatusAllowRetry);
    }
    emit fullscreenToggled(false);
    NT_DEBUG("E2E fullscreen exit\n");
}

void WatchPage::resizeEvent(QResizeEvent *event)
{
    QWidget::resizeEvent(event);
    if (m_shortsMode)
        positionShortsChrome();
}

void WatchPage::wheelEvent(QWheelEvent *event)
{
    if (m_shortsMode && !m_inFullscreen) {
        const int dy = event->angleDelta().y();
        if (dy != 0) {
            if (dy < 0)
                m_player->next();
            else
                m_player->previousTrack();
            event->accept();
            return;
        }
    }
    QWidget::wheelEvent(event);
}

// Event loop for the overlay: any mouse movement (or click or
// scroll) over the video area shows the controls and restarts the timer.
bool WatchPage::eventFilter(QObject *watched, QEvent *event)
{
    // In the mini player the PlayerWidget is reparented to the mini bar slot
    // (the filter is still installed on it). Events on the mini video must not
    // toggle play/pause or show the overlay: the mini bar handles the
    // click (expand to the full Player). Without this guard, in "Ver vídeo" mode
    // (thumbnail hidden) the click on the video paused when expanding.
    if (m_playerDetached)
        return QWidget::eventFilter(watched, event);
    if (watched == m_playerContainer
        && (event->type() == QEvent::Resize || event->type() == QEvent::Move)
        && m_shortsMode) {
        // The player area changed (page resized/fullscreen/return from the
        // mini bar): the chrome follows it.
        positionShortsChrome();
    }
    if (event->type() == QEvent::KeyPress) {
        const auto *ke = static_cast<const QKeyEvent *>(event);
        if (ke->key() == Qt::Key_Escape && m_inFullscreen) {
            leaveFullscreen();
            return true;
        }
        // Shorts: the vertical player is navigated with the arrows, like the
        // wheel. A control keeps its own keys (the seek slider consumes them).
        if (m_shortsMode && !m_inFullscreen && !isControlClick(watched)) {
            if (ke->key() == Qt::Key_Down || ke->key() == Qt::Key_PageDown) {
                m_player->next();
                return true;
            }
            if (ke->key() == Qt::Key_Up || ke->key() == Qt::Key_PageUp) {
                m_player->previousTrack();
                return true;
            }
        }
    }
    switch (event->type()) {
    case QEvent::Wheel:
        if (m_shortsMode && !m_inFullscreen && !isControlClick(watched)) {
            const auto *we = static_cast<const QWheelEvent *>(event);
            const int dy = we->angleDelta().y();
            if (dy != 0) {
                if (dy < 0)
                    m_player->next();
                else
                    m_player->previousTrack();
                return true;
            }
        }
        showOverlayControls();
        break;
    case QEvent::MouseButtonRelease: {
        // Releases whatever was pressed on the bar: on release, the 2.5 s
        // timer can hide it again. Without this, a slow click ate it.
        if (m_ctrlPressed && isControlClick(watched)) {
            m_ctrlPressed = false;
            showOverlayControls();
        }
        // Shorts gestures: the press over the video armed a hold/scrub/tap. The
        // outcome is decided here, on release, so the drag wins over the tap;
        // the precedence lives in the pure shortsGestureOutcome(). A hold
        // resumes the Short it paused, a real scrub commits silently, a double
        // tap undoes the play/pause of its first tap and toggles "Me gusta",
        // anything else is the plain tap.
        if (m_shortsScrubArmed) {
            const ShortsGestureOutcome outcome = shortsGestureOutcome(
                m_shortsHoldFired, m_shortsScrubbing, m_shortsPressWasDouble);
            m_shortsScrubArmed = false;
            m_shortsScrubbing = false;
            m_shortsHoldFired = false;
            m_shortsPressWasDouble = false;
            if (m_shortsHoldTimer)
                m_shortsHoldTimer->stop();
            switch (outcome) {
            case ShortsGestureOutcome::Hold:
                if (m_shortsHoldPaused) {
                    m_shortsHoldPaused = false;
                    m_player->playPause();
                }
                break;
            case ShortsGestureOutcome::Scrub:
                hideShortsScrub();
                break;
            case ShortsGestureOutcome::DoubleTap:
                // The first tap of the pair already toggled play/pause: undo
                // it so the double tap only likes.
                m_player->playPause();
                toggleShortsLike();
                break;
            case ShortsGestureOutcome::Tap:
                if (!isControlClick(watched)) {
                    NT_DEBUG("E2E playPause phase=%s\n",
                             m_player->phase().toUtf8().constData());
                    m_player->playPause();
                }
                break;
            }
        }
        break;
    }
    case QEvent::MouseMove:
    case QEvent::MouseButtonPress:
    case QEvent::MouseButtonDblClick: {
        // Ignore the synthetic MouseMove that the seek slider generates when
        // moving under a stationary cursor; only count real movement.
        const QPoint gp =
            static_cast<const QMouseEvent *>(event)->globalPos();
        if (gp == m_lastMousePos && event->type() == QEvent::MouseMove)
            break;
        m_lastMousePos = gp;
        showOverlayControls();
        // Marks that a control is pressed so that hideOverlayControls() does not
        // make the box disappear mid-gesture (the 2.5 s timer still runs out
        // if the user holds without moving: you press the volume, you
        // stay still and the box goes away with your finger on it).
        if (event->type() == QEvent::MouseButtonPress && isControlClick(watched))
            m_ctrlPressed = true;
        // Shorts gestures: a press (or the second click of a double tap, which
        // Qt delivers as a double-click event) over the video arms a hold, a
        // horizontal scrub and a tap at once. Which one it was is decided on
        // release (see MouseButtonRelease).
        if ((event->type() == QEvent::MouseButtonPress
             || event->type() == QEvent::MouseButtonDblClick)
            && m_shortsMode && isVideoClick(watched)
            && !isControlClick(watched)) {
            const qint64 nowMs =
                static_cast<const QMouseEvent *>(event)->timestamp();
            if (!(nowMs == m_lastVideoPressMs && gp == m_lastVideoPressPos)) {
                m_lastVideoPressMs = nowMs;
                m_lastVideoPressPos = gp;
                m_shortsScrubArmed = true;
                m_shortsScrubbing = false;
                m_shortsScrubOrigin = gp;
                m_shortsPressWasDouble =
                    (event->type() == QEvent::MouseButtonDblClick);
                m_shortsHoldFired = false;
                m_shortsHoldPaused = false;
                if (m_shortsHoldTimer)
                    m_shortsHoldTimer->start();
            }
            break;
        }
        if (event->type() == QEvent::MouseMove && m_shortsScrubArmed) {
            const auto *me = static_cast<const QMouseEvent *>(event);
            if (me->buttons() & Qt::LeftButton) {
                const int dx = gp.x() - m_shortsScrubOrigin.x();
                const int dy = gp.y() - m_shortsScrubOrigin.y();
                if (!m_shortsScrubbing && qAbs(dx) > 12
                    && qAbs(dx) > qAbs(dy) && shortsScrubEnabled()) {
                    m_shortsScrubbing = true;
                    // A drag is not a hold: cancel the pause.
                    if (m_shortsHoldTimer)
                        m_shortsHoldTimer->stop();
                }
                if (m_shortsScrubbing) {
                    updateShortsScrub(gp.x());
                    break;
                }
            }
        }
        // A single click on the video toggles play/pause immediately.
        // Note: the same click hooks events on two widgets (PlayerWidget and
        // the overlay QWidget), so we deduplicate the same physical click
        // by position within a 50 ms window: otherwise it would come out pause+play.
        if (event->type() == QEvent::MouseButtonPress
            && isVideoClick(watched)) {
            const qint64 nowMs =
                static_cast<const QMouseEvent *>(event)->timestamp();
            if (nowMs == m_lastVideoPressMs
                && gp == m_lastVideoPressPos)
                break;
            m_lastVideoPressMs = nowMs;
            m_lastVideoPressPos = gp;
            NT_DEBUG("E2E playPause phase=%s\n",
                     m_player->phase().toUtf8().constData());
            m_player->playPause();
        }
        break;
    }
    default:
        break;
    }
    // Let the event through: the overlay does not consume video clicks.
    return QWidget::eventFilter(watched, event);
}

// Considers "click on the video" any click that does not point to the floating
// control bar or the quality menu, with the overlay in the normal view.
bool WatchPage::isVideoClick(const QObject *watched) const
{
    if (!m_overlay || m_overlay->currentIndex() != 0)
        return false;
    const auto *w = qobject_cast<const QWidget *>(watched);
    if (!w)
        return false;
    if (m_ctrlBar && (w == m_ctrlBar || m_ctrlBar->isAncestorOf(w)))
        return false;
    if (m_qualityMenu && (w == m_qualityMenu || m_qualityMenu->isAncestorOf(w)))
        return false;
    return true;
}

// Considers "click on a control" any click that points to the floating
// control bar (or the quality menu), with the overlay in the normal view.
// It is the counterpart of isVideoClick(): it serves to not hide the box while the
// user holds a control pressed.
bool WatchPage::isControlClick(const QObject *watched) const
{
    if (!m_overlay || m_overlay->currentIndex() != 0)
        return false;
    const auto *w = qobject_cast<const QWidget *>(watched);
    if (!w)
        return false;
    if (m_ctrlBar && (w == m_ctrlBar || m_ctrlBar->isAncestorOf(w)))
        return true;
    if (m_qualityMenu && (w == m_qualityMenu || m_qualityMenu->isAncestorOf(w)))
        return true;
    return false;
}

void WatchPage::showOverlayControls()
{
    nt::GuiPhaseScope phase("overlay::show");
    if (!m_ctrlBar)
        return;
    if (m_overlay->currentIndex() != 0)
        return;
    // Shorts: no playback controls over the video. Only the "Volver" link
    // keeps its overlay cycle, so leaving the vertical surface does not trap
    // the person.
    if (m_shortsMode) {
        if (m_back)
            m_back->setVisible(!m_inFullscreen);
        if (m_overlayTimer)
            m_overlayTimer->start();
        return;
    }
    NT_DEBUG("E2E overlayShow idx=%d barVisible=%d\n",
             m_overlay->currentIndex(), m_ctrlBar->isVisible());
    m_ctrlBar->show();
    m_ctrlBar->raise();
    // "Volver" comes out with the controls, but NOT in fullscreen: there only
    // the video should remain and this block also runs in fullscreen (it is the same
    // 2.5 s cycle), so the state is decided here and not in each branch.
    if (m_back)
        m_back->setVisible(!m_inFullscreen);
    if (m_qualityMenuActive && m_qualityMenu->isVisible())
        m_qualityMenu->raise();
    updateOverlayIcons();
    if (m_overlayTimer)
        m_overlayTimer->start();
}

void WatchPage::hideOverlayControls()
{
    if (!m_ctrlBar)
        return;
    // If a control is pressed, we do not hide: we postpone. Without this, holding
    // it without moving (e.g. dragging the volume) runs out the 2.5 s
    // timer and the box disappears with the finger on it, Qt releases the grab and the
    // gesture is lost midway.
    if (m_ctrlPressed) {
        if (m_overlayTimer)
            m_overlayTimer->start();
        return;
    }
    NT_DEBUG("E2E overlayHide idx=%d barVisible=%d\n",
             m_overlay->currentIndex(), m_ctrlBar->isVisible());
    m_ctrlBar->hide();
    // The "Volver" link shares the cycle with the control box.
    if (m_back)
        m_back->hide();
    // reaches the m_ctrlPressed guard, so here the state can no longer
    // be stuck. It is reset anyway: if a release were lost
    // (the filter is on the player and its children, but just in case), the
    // box would stop auto-hiding forever.
    m_ctrlPressed = false;
    if (m_qualityMenuActive) {
        m_qualityMenu->hide();
        m_qualityMenuActive = false;
    }
}

void WatchPage::updateClockChip()
{
    if (!m_ovTime)
        return;
    // Dynamic property `live` drives the accent rule (#ovTime[live="true"]);
    // re-polish only on a real change so the common tick does not thrash the
    // style engine.
    const bool live = m_liveMedia;
    if (m_ovTime->property("live").toBool() != live) {
        m_ovTime->setProperty("live", live);
        m_ovTime->style()->unpolish(m_ovTime);
        m_ovTime->style()->polish(m_ovTime);
    }
    if (live) {
        // The mark, plus the time since the broadcast started when a peak
        // duration is known ("EN VIVO · -18:41").
        m_ovTime->setText(
            m_liveDurPeak > 0.0
                ? QStringLiteral("%1 · -%2")
                      .arg(nt::tr("watch.live"), fmtTime(m_liveDurPeak))
                : nt::tr("watch.live"));
        m_ovTime->setToolTip(QString());
        return;
    }
    m_ovTime->setText(clockChip(m_lastPos, m_lastDur, m_showRemaining));
    // The tooltip names the ACTION of the next tap, not the state.
    m_ovTime->setToolTip(nt::tr(m_showRemaining ? "player.timeTotal"
                                                : "player.timeRemaining"));
}

void WatchPage::updateOverlayIcons()
{
    if (!m_ovPlayBtn)
        return;
    // Cheap guard FIRST: showOverlayControls() calls this on every real mouse
    // move over the video (measured: 1076 calls in one session, nearly all of
    // them with the same state). Every icon is a nt::playerIcon() lookup and
    // every setIcon() schedules a repaint of that button, which ends up
    // recomposing the video area. When nothing changed, none of it is needed.
    int sig = (m_player->isPaused() ? 1 : 0)
              | ((m_player->hasNext() || m_player->shortsCanRequestNext()) ? 2 : 0)
              | (m_player->previousAvailable() ? 4 : 0)
              | (m_player->shuffle() ? 8 : 0)
              | (m_player->repeat() ? 16 : 0)
              | (m_player->muted() ? 32 : 0)
              | (m_subsVisible ? 64 : 0)
              | (qBound(0, qRound(m_player->volume()), 255) << 8);
    if (sig == m_ovIconSig)
        return;
    m_ovIconSig = sig;
    const QColor accent(nt::accentHex());
    // Player art icons (nt::playerIcon). The active modes
    // (shuffle, repeat, captions) go in the accent color.
    m_ovPlayBtn->setIcon(nt::playerIcon(
        m_player->isPaused() ? nt::PlayerIcon::Play : nt::PlayerIcon::Pause,
        nt::kText, 22));
    m_ovNextBtn->setEnabled(m_player->hasNext()
                             || m_player->shortsCanRequestNext());
    m_ovNextBtn->setIcon(nt::playerIcon(nt::PlayerIcon::Next, nt::kText, 20));
    if (m_ovPrevBtn) {
        // Enabled if there is a previous one OR if the current one is already advanced (restart):
        // previousAvailable() is the same condition that decides previous().
        m_ovPrevBtn->setEnabled(m_player->previousAvailable());
        m_ovPrevBtn->setIcon(
            nt::playerIcon(nt::PlayerIcon::Prev, nt::kText, 20));
    }
    m_ovShuffleBtn->setIcon(nt::playerIcon(
        nt::PlayerIcon::Shuffle, m_player->shuffle() ? accent : nt::kText, 20));
    m_ovRepeatBtn->setIcon(nt::playerIcon(
        nt::PlayerIcon::Repeat, m_player->repeat() ? accent : nt::kText, 20));
    m_ovMuteBtn->setIcon(nt::playerIcon(
        m_player->muted() ? nt::PlayerIcon::Muted : nt::PlayerIcon::Volume,
        nt::kText, 20));
    m_ovSubsBtn->setIcon(nt::playerIcon(
        nt::PlayerIcon::Captions, m_subsVisible ? accent : nt::kText, 20));
    QSignalBlocker block(m_ovVolume);
    m_ovVolume->setValue(qRound(m_player->volume()));
}

void WatchPage::refreshVolumeSlider()
{
    if (!m_ovVolume)
        return;
    QSignalBlocker block(m_ovVolume);
    // Applies the new range (it may have changed with the Settings setting).
    m_ovVolume->setRange(0, m_player->volumeMax());
    // The current volume may have been capped by the new limit.
    m_ovVolume->setValue(qRound(m_player->volume()));
}

void WatchPage::onVolumeChanged()
{
    if (!m_ovVolume)
        return;
    // On-the-fly slider synchronization after any volume change
    // (MainWindow keyboard, mute button, slider, maximum volume
    // setting). QSignalBlocker: the programmatic setValue must NOT re-fire
    // valueChanged (which would persist and re-apply the volume).
    QSignalBlocker block(m_ovVolume);
    m_ovVolume->setValue(qRound(m_player->volume()));
    m_ovMuteBtn->setIcon(nt::playerIcon(
        m_player->muted() ? nt::PlayerIcon::Muted : nt::PlayerIcon::Volume,
        nt::kText, 20));
}

void WatchPage::applyAccent()
{
    // CONTROL BAR TOOLTIPS. The tooltips of this bar do NOT receive the app sheet,
    // so they came out with a fully transparent background. Measured on the real
    // Qt path (QEvent::ToolTip, after the fade-in), alpha of the tooltip
    // background of the buttons of this bar: #00000000, alpha 0 -- against
    // #202020, alpha 255 on a button of a normal page and on one of the mini bar.
    // The ancestry is the reason: m_overlay is a QStackedWidget with
    // WA_TranslucentBackground, and Qt resolves the tooltip window's palette down
    // that chain, where Window and ToolTipBase are #00000000, so QSSStyle has no
    // background-color to paint.
    //
    // It goes HERE and not in the constructor: MainWindow installs the app sheet
    // on ITSELF at the end of its constructor, AFTER this page is built, and a
    // sheet set on a parent re-resolves the whole subtree -- set from here it was
    // simply overwritten and the tooltips stayed transparent. This method is
    // called right after that line (mainwindow.cpp) and on every accent change.
    if (m_ctrlBar)
        m_ctrlBar->setStyleSheet(nt::tooltipRule());

    // Subscribe button: repaints with the state (subscribed / live accent) and the
    // current accent color.
    if (m_subscribeBtn)
        updateSubscribeButton(
            m_subscribeBtn->property("subscribed").toBool());
    // Actions (like/dislike/star/watch later): the icon and the text of the
    // active state use the accent.
    updateActionButtons();
    // Description: the links were painted with the previous accent color;
    // the rich text is regenerated (always at full height).
    if (!m_description.isEmpty())
        applyDescription(m_description);
    // Overlay: the active captions icon uses the accent. The signature is
    // invalidated because the accent is not part of it: without this the
    // guard would keep the icons of the previous color.
    m_ovIconSig = -1;
    updateOverlayIcons();
    if (m_shortsMode)
        updateShortsInfo();
}
