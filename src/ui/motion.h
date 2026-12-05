#pragma once

#include <QEasingCurve>

namespace nt {
namespace motion {

// REDUCED MOTION: the single switch of the whole app.
//
// Qt 5.15 does not expose the system preference (QStyleHints::reducedMotion
// only exists from Qt 6.5), so the app owns the switch: the value persists in
// Settings ("Reducir movimiento") and MainWindow applies it at startup and on
// every change. The NEVERTUBE_REDUCE_MOTION=1 environment variable forces it
// on, which is what the offline/screenshot runs use so the snapshots are
// deterministic (no half-faded frames).
//
// The rule is simple: an animation asked to run through `duration()` gets 0
// when motion is reduced, so the change still happens, only instantly. Nothing
// in the app is allowed to keep using a raw millisecond value, or the
// preference would be honoured in some places and not others.
bool reduced();
void setReduced(bool on);

// The duration of an animation, in milliseconds. Returns 0 when motion is
// reduced (the caller must still apply the final state; an animation of 0 ms
// fires `finished` right away, but a directly-applied change is clearer).
int duration(int ms);

// Spring curves of the redesign, on top of Qt's easing. `spatial` is the one
// with overshoot (movement: pills, indicators, entrance); `effects` is the
// non-overshooting one for color/opacity so nothing "jumps" a text.
inline QEasingCurve spatial() { return QEasingCurve(QEasingCurve::OutBack); }
inline QEasingCurve effects() { return QEasingCurve(QEasingCurve::OutCubic); }

// Self-test (offline): the switch really clamps the duration and can be
// restored. Registered as --selftest-motion.
bool motionSelfTest();

} // namespace motion
} // namespace nt
