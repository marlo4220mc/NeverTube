#!/usr/bin/env python3
"""Genera los sprites base de la nueva clave del nav "shorts".

El generador de acentos (tools/gen_nav_accent.cpp) solo RE-TIÑE sprites que ya
existen: no dibuja. Asi que el PNG base hay que hacerlo aqui, en el mismo
lenguaje visual que los otros: 512x512, RGBA, el rojo nativo del nav
(#FF0033) y trazo grueso con extremos redondeados.

El glifo: una tarjeta vertical (el formato de un Short) con un triangulo de
play dentro, dibujado a mano para que el trazo sea el mismo que el de los
demas iconos.

Los seis estados que NavButton::updateIcon() busca: active, inactive,
disabled, pressed, hover y circular. El "circular" es el que se usa como
favicon de la pagina.

Uso: gen_nav_shorts.py <dir-nav>
"""
import sys
import os

from PIL import Image, ImageDraw

SIZE = 512
NATIVE_RED = (255, 0, 51, 255)
MUTED = (143, 143, 143, 255)
DISABLED = (90, 90, 90, 255)

STROKE = 44


def _shorts(draw, color, scale=1.0, offset=0):
    """Tarjeta vertical + triangulo de play (el "Shorts" de YouTube)."""
    cx = SIZE / 2
    cy = SIZE / 2 + offset
    half_w = 108 * scale
    half_h = 160 * scale
    radius = int(52 * scale)
    draw.rounded_rectangle([cx - half_w, cy - half_h, cx + half_w, cy + half_h],
                           radius=radius, outline=color, width=STROKE)
    # Triangulo de play, centrado y un poco a la derecha (como los players).
    tri_w = 62 * scale
    tri_h = 84 * scale
    draw.polygon([(cx - tri_w * 0.45, cy - tri_h),
                  (cx - tri_w * 0.45, cy + tri_h),
                  (cx + tri_w, cy)],
                 fill=color)


def _circular(draw, color):
    """La version redonda: la que se usa como favicon."""
    m = 46
    draw.rounded_rectangle([m, m, SIZE - m, SIZE - m],
                           radius=int(SIZE * 0.16), outline=color,
                           width=STROKE)
    _shorts(draw, color, scale=0.74, offset=-4)


def sprite(kind, color):
    im = Image.new("RGBA", (SIZE, SIZE), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    if kind == "circular":
        _circular(d, color)
    else:
        _shorts(d, color)
    return im


def main():
    if len(sys.argv) < 2:
        print("uso: %s <dir-nav>" % sys.argv[0], file=sys.stderr)
        return 2
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)

    written = 0
    for kind, color in (("active", NATIVE_RED),
                        ("hover", NATIVE_RED),
                        ("pressed", NATIVE_RED),
                        ("inactive", MUTED),
                        ("disabled", DISABLED),
                        ("circular", NATIVE_RED)):
        path = os.path.join(out, "shorts_%s.png" % kind)
        sprite(kind, color).save(path)
        written += 1
    print("escritos %d sprites base en %s" % (written, out))
    return 0


if __name__ == "__main__":
    sys.exit(main())
