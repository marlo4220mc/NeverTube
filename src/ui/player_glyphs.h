#pragma once

#include <QIcon>

class QColor;
namespace nt {

// Player and mini player icons. Where the reference icon set provides art
// (resources/player/*.png, white on transparent) that raster is used, cropped
// and recolored at runtime through its alpha so accent/toggle states still
// work. Icons with no art fall back to QPainter geometry drawn from Material
// Symbols paths (google/material-design-icons, Apache-2.0), which needs no
// Qt5::Svg and keeps e.g. the Close icon vector.
//
// Transport (Play/Pause/Prev/Next) uses the filled variant, like the YouTube
// player; the rest are outlined.
enum class PlayerIcon {
    Shuffle,
    Prev,
    Play,
    Pause,
    Next,
    Repeat,
    Volume,
    Muted,
    Captions,
    PlaylistAdd,
    Settings,
    Fullscreen,
    FullscreenExit,
    Close,
};

// Returns the icon painted in `color` at `size` px. Replicates the contract
// of nt::icon(); the result is cached by (icon, size, color).
QIcon playerIcon(PlayerIcon kind, const QColor &color, int size = 20);

} // namespace nt
