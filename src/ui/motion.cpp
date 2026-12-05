#include "motion.h"

#include <QByteArray>
#include <QString>
#include <QtGlobal>

#include <cstdio>

namespace nt {
namespace motion {

namespace {
bool g_reduced = false;
bool g_started = false;

bool envReduced()
{
    const QByteArray v = qgetenv("NEVERTUBE_REDUCE_MOTION");
    return v == "1" || v.compare("true", Qt::CaseInsensitive) == 0
           || v.compare("yes", Qt::CaseInsensitive) == 0;
}
} // namespace

bool reduced()
{
    if (!g_started) {
        g_reduced = envReduced();
        g_started = true;
    }
    return g_reduced;
}

void setReduced(bool on)
{
    g_started = true;
    g_reduced = on;
}

int duration(int ms)
{
    return reduced() ? 0 : ms;
}

bool motionSelfTest()
{
    int fail = 0;
    const auto chk = [&fail](bool ok, const char *what) {
        std::fprintf(stderr, "  [%s] %s\n", ok ? "OK  " : "FAIL", what);
        if (!ok)
            ++fail;
    };

    const bool before = reduced();

    setReduced(false);
    chk(duration(200) == 200, "sin reduccion la duracion se conserva");
    chk(duration(0) == 0, "una duracion de 0 sigue siendo 0");

    setReduced(true);
    chk(duration(200) == 0, "con reduccion toda duracion es 0");
    chk(reduced(), "el interruptor queda encendido");

    // Idempotence: the switch is a plain global, so two writes must not fight.
    setReduced(true);
    chk(duration(500) == 0, "el interruptor es estable");

    setReduced(before);
    chk(reduced() == before, "el interruptor se restaura");

    std::fprintf(stderr, "MOTION %s\n", fail == 0 ? "OK" : "FAIL");
    return fail == 0;
}

} // namespace motion
} // namespace nt
