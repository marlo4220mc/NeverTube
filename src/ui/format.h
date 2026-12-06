#pragma once

#include <QString>

struct VideoInfo;

QString fmtTime(double seconds);
QString durationLabel(int seconds);
// Clock chip of the player control bar: "0:00 / 18:41". With `remaining`
// true the right half is the time LEFT, prefixed with "-" ("0:00 / -16:07"),
// which is what a tap on the chip swaps to (the "tiempo clicable" of the
// redesign). Pure, so the toggle is regression-tested without a player.
QString clockChip(double position, double duration, bool remaining);
QString compactCount(qint64 count);
QString publishedLabel(const QString &publishedAt);
QString viewsLabel(qint64 count);
// The bytes in a form a person can read: "916,8 MB". Empty when the amount
// is zero (there is nothing to show).
QString humanBytes(qint64 bytes);
// The label of a resolution, like the quality menu of the player: "720p HD",
// "2160p 4K".
QString resolutionLabel(int height);

// Meta line of a video: "canal  •  N vistas  •  hace N d", with whatever is
// available (the three fields are not always there: a cached video may have no
// date, a search may bring no views). It is the SAME in every row of the app
// (Home grid, Search/Channel/Playlist/History/"A continuación" lists and the
// Library sections), so the style does not depend on the page: one function,
// not a copy per surface.
QString metaLine(const VideoInfo &v);

// Description as HTML for a RichText QLabel: escapes the text, turns line
// breaks into <br> and wraps each URL in an <a> link in the accent color (no
// underline). A URL longer than 37 chars shows its first 37 chars plus "..."
// (the text YouTube elides) while the href keeps the FULL url, so the short
// text opens the real destination. It is the SAME HTML in the Player
// description and in the Channel card — one function, not a copy per surface,
// so the label, the destination and the color never diverge.
QString descriptionHtml(const QString &plain);