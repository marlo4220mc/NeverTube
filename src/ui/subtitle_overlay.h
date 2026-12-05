#pragma once

#include <QNetworkAccessManager>
#include <QString>
#include <QTimer>
#include <QVector>
#include <QWidget>
#include <functional>

namespace vtt {

// One timed piece of a cue. YouTube's WebVTT marks the instant each fragment
// is spoken (`<00:00:01.500><c> word</c>`); the text stays hidden until its
// startMs, so the caption is "built up" word by word as the speaker talks.
struct CueSegment {
    double startMs = 0.0;  // when this piece becomes visible
    QString text;          // piece text, spacing already baked in for joining
};

// A cue parsed from a WebVTT file.
struct Cue {
    double startMs = 0.0;  // absolute start in milliseconds
    double endMs   = 0.0;  // absolute end in milliseconds
    QString text;          // full plain text (all segments joined)
    QVector<CueSegment> segments;  // progressive pieces (empty if untimed)
};

// Pure WebVTT parser (the subset YouTube delivers): inline tags are stripped and
// the per-word timing marks are KEPT (`segments`), so the overlay can reveal
// each fragment as its time arrives. Timings are never rewritten.
QVector<Cue> parse(const QByteArray &data);

// Index of the cue containing posMs, or -1. A cue is active while
// [startMs, endMs); explicit jumps inside a cue are preserved because the
// whole cue stays active.
int cueAt(const QVector<Cue> &cues, double posMs);

// Text visible at posMs: every segment whose startMs has been reached, joined
// in order. A cue without segments shows its whole text at once. Pure, so
// --selftest-subtitles covers the reveal offline.
QString visibleTextAt(const Cue &cue, double posMs);

// Word-wraps text to maxWidth using advance() to measure a candidate string
// (e.g. QFontMetrics::horizontalAdvance). Mirrors YouTube's caption renderer
// (Android StaticLayout): it breaks at word boundaries and hard-breaks a single
// overlong word anywhere, so NO text is ever dropped and no "..." is appended.
// The measure is injected, so the function is pure and --selftest-subtitles
// covers it offline.
QVector<QString> wrapText(const QString &text, int maxWidth,
                          const std::function<int(const QString &)> &advance);

// Splits a cue into the two lines of the caption layout. Line 1 takes the
// FIRST half of the words (the part that has already been spoken, "older") and
// line 2 the second half (the part that keeps being generated as the speaker
// talks), so the caption ALWAYS shows two lines. The break stays as close to
// the middle as possible, but is nudged so neither line exceeds maxWidth
// (measured with advance). Returns {line1, line2}; line2 is empty only when the
// cue has a single word. Pure, so --selftest-subtitles covers it offline.
QVector<QString> splitTwoLines(const QString &text, int maxWidth,
                               const std::function<int(const QString &)> &advance);

// Caption text size in pixels for a video of the given size. YouTube's own
// renderer (Android `SubtitleWindowView.l()`) uses 6.25% of the shorter side in
// landscape (≈1/16) and 5.56% in portrait (≈1/18), with a floor; we sit a bit
// under that because it reads too large here (≈1/24 landscape, ≈1/26 portrait,
// 12 px floor).  Pure, so --selftest-subtitles covers it offline.
int captionFontPx(int width, int height);

// Width, in pixels, at which a cue is word-wrapped. YouTube lays captions out
// at (essentially) the full video width with a font of 6.25% of the shorter
// side (landscape) / 5.56% (portrait). We render at a smaller font (see
// captionFontPx), so to end up with the SAME line breaks and the same line
// count as YouTube we scale the wrap width by the ratio of our font to
// YouTube's (≈2/3 in landscape, ≈9/13 in portrait). Pure, so
// --selftest-subtitles covers it offline.
int captionWrapWidth(int width, int height);

// Size multiplier applied over captionFontPx for the "Subtitle size" setting
// ("small" | "normal" | "large"); anything else is "normal".  Pure, so
// --selftest-subtitles covers it offline.
double captionScaleForSize(const QString &size);

}  // namespace vtt

// SubtitleOverlay: Qt-side subtitle renderer for the player's transparent
// overlay.  It word-wraps the active cue into centred lines (like YouTube's
// caption renderer) and, by default, draws bare white text with a soft shadow
// at the bottom centre of the video (the black box behind the lines is opt-in
// from Settings → Subtitles) — no libass, no mpv OSD, no extra render passes.
// YouTube marks the instant each word is spoken in the WebVTT, so the caption
// is revealed fragment by fragment as the speaker talks (see
// vtt::visibleTextAt) instead of appearing whole.  The font size tracks
// YouTube's caption look (see captionFontPx).  The timer fires from the main
// thread only when the visible text actually changes, so at rest (same text or
// no subtitle) there is no work at all.
class SubtitleOverlay : public QWidget
{
    Q_OBJECT
public:
    explicit SubtitleOverlay(QWidget *parent = nullptr);

    // Load the subtitle track at url (WebVTT from YouTube timedtext endpoint).
    // Fires downloadFinished() when ready; already-loaded cues are discarded.
    // fallbackUrl: plain track URL WITHOUT tlang. YouTube rate-limits the
    // machine-translated tracks much harder than the originals (HTTP 429), so
    // if the translated request fails the overlay retries the original track —
    // the user always gets subtitles, translated when YouTube allows it.
    void loadUrl(const QString &url, const QString &fallbackUrl = QString());

    // Clear the loaded cues and hide the overlay.
    void clear();

    // Show/hide the rendered subtitle text (does not clear cues).
    void setVisible(bool v);

    // Feed the current playback position (seconds) so the overlay picks the
    // right cue.  Called on every position tick from WatchPage.
    void setPosition(double positionSecs);

    // Appearance, driven by the Subtitles section of Settings. Defaults are the
    // YouTube-ish look: no background box, standard size.
    void setCaptionFontScale(double scale);  // 1.0 = default size
    void setCaptionBackground(bool on);      // draw a black box behind the lines

signals:
    void downloadFinished(bool ok);

protected:
    void paintEvent(QPaintEvent *event) override;
    bool eventFilter(QObject *obj, QEvent *ev) override;

private slots:
    void onTick();

private:
    QNetworkAccessManager m_nam;
    QVector<vtt::Cue> m_cues;
    QTimer m_timer;          // 100 ms poll; only running while visible + cues loaded
    double m_posMs = 0.0;    // current position in milliseconds
    int    m_activeCue = -1; // index into m_cues of the active cue, -1 = none
    QString m_fullText;      // full text of the active cue (layout is wrapped on it)
    QString m_currentText;   // visible prefix painted so far (word-by-word reveal)
    QString m_fallbackUrl;   // original track URL without tlang (retried on 429)
    bool m_show = false;
    double m_fontScale = 1.0;   // settings: size multiplier over captionFontPx
    bool m_background = false;  // settings: draw the black box behind lines
};
