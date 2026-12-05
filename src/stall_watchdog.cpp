#include "stall_watchdog.h"

#include "debug.h"

#include <QCoreApplication>
#include <QObject>
#include <QTimer>
#include <QtGlobal>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <algorithm>

#if defined(Q_OS_LINUX)
#include <csignal>
#include <cstring>
#include <execinfo.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace nt {

namespace {

// Steady clock: the log prefix uses the wall clock, a stall report must not be
// fooled by an NTP step.
long long monoMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Phase published to the watchdog thread and the last heartbeat.
std::atomic<const char *> g_phase{ "startup" };
std::atomic<long long> g_beatMs{ 0 };
std::atomic<long long> g_lastTimerMs{ 0 };
std::atomic<bool> g_started{ false };

// Per-phase entry counters. A free-running GUI loop keeps refreshing the
// heartbeat (so the "blocked" probe stays quiet) while never returning to the
// event loop (so the 200 ms timer is starved): counters name the loop without
// needing a symbolized stack. Only the GUI thread inserts/increments; the
// watchdog reads them opportunistically (relaxed), a torn read is harmless.
constexpr int kMaxPhases = 64;
std::atomic<const char *> g_phaseNames[kMaxPhases];
std::atomic<long long> g_phaseCounts[kMaxPhases];
std::atomic<int> g_phaseSlots{ 0 };
thread_local const char *t_phase = "event-loop";
// Only the GUI thread may publish a phase or refresh the heartbeat: a worker
// thread that happened to call an instrumented helper would otherwise fake a
// GUI heartbeat and hide exactly the stall this probe exists to find.
thread_local bool t_isGuiThread = false;

// --- Stall thresholds (ms) ------------------------------------------------
// 700 ms is already visible to the user in video (21 frames at 30 fps) and far
// above any legitimate GUI-thread job measured so far (thumbnails 3.4 ms, a
// 3.2 MB player response 3 ms), so everything over it is a real stall.
constexpr long long kStallMs = 700;
constexpr long long kDumpMs = 1500;
constexpr long long kReportEveryMs = 1000;
// The watchdog thread wakes every 100 ms. If IT woke much later, the whole
// process was not runnable (CPU starvation, swap thrash, suspend) and the
// freeze is NOT a GUI-thread block: the two need different fixes.
constexpr long long kSelfGapMs = 500;
// The 200 ms GUI heartbeat timer running this late means the event loop is
// starved: the GUI thread is running (heartbeat fresh) but never yields. That
// is the signature of an unbounded loop / event storm, and it must be dumped
// even though the "blocked" probe stays quiet.
constexpr long long kBusyMs = 1000;
constexpr long long kAliveEveryMs = 3000;

void countPhase(const char *phase)
{
    const int n = g_phaseSlots.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i) {
        if (g_phaseNames[i].load(std::memory_order_relaxed) == phase) {
            g_phaseCounts[i].fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    if (n < kMaxPhases) {
        // Only the GUI thread inserts; the watchdog may see the slot before the
        // count lands, which just reads as zero for one sample.
        g_phaseNames[n].store(phase, std::memory_order_relaxed);
        g_phaseCounts[n].store(1, std::memory_order_relaxed);
        g_phaseSlots.store(n + 1, std::memory_order_relaxed);
    }
}

// Called from the watchdog thread: print the busiest phases seen so far. The
// GUI loop's scope dominates the cumulative count, so this names it even if the
// backtrace cannot be symbolized.
void logPhaseCounts()
{
    const int n = g_phaseSlots.load(std::memory_order_relaxed);
    struct Row {
        const char *name;
        long long count;
    };
    std::vector<Row> rows;
    for (int i = 0; i < n; ++i) {
        const long long c = g_phaseCounts[i].load(std::memory_order_relaxed);
        if (c > 0)
            rows.push_back({ g_phaseNames[i].load(std::memory_order_relaxed), c });
    }
    std::sort(rows.begin(), rows.end(),
              [](const Row &a, const Row &b) { return a.count > b.count; });
    for (size_t i = 0; i < rows.size() && i < 8; ++i) {
        NT_DEBUG("E2E stall phase[%zu] %s = %lld\n", i, rows[i].name,
                 rows[i].count);
    }
}


#if defined(Q_OS_LINUX)
pthread_t g_guiThread;
pid_t g_guiTid = 0;
std::atomic<bool> g_dumpRequested{ false };

void writeAll(const char *s, int len)
{
    ssize_t off = 0;
    while (off < len) {
        const ssize_t n = ::write(2, s + off, size_t(len - off));
        if (n <= 0)
            return;
        off += n;
    }
}

void writeStr(const char *s)
{
    writeAll(s, int(std::strlen(s)));
}

// Runs IN the stalled GUI thread (signal). Only async-signal-safe calls:
// backtrace() writes into the given array (it does not allocate) and the raw
// PCs go out with write(). Symbolisation happens offline with
//   addr2line -f -C -e build/nevertube <pc - load_base>
// or `gdb -batch -ex 'info symbol …'`. Sending the signal with SA_RESTART
// means a blocked syscall is interrupted, dumped, and restarted, so this does
// not alter the behaviour under study.
extern "C" void stallStackHandler(int)
{
    void *frames[64];
    const int n = ::backtrace(frames, 64);
    writeStr("\n--- NT stall: gui stack begin ---\n");
    static const char kHex[] = "0123456789abcdef";
    char line[32];
    for (int i = 0; i < n; ++i) {
        unsigned long a = reinterpret_cast<unsigned long>(frames[i]);
        line[0] = '0';
        line[1] = 'x';
        for (int k = 0; k < 16; ++k)
            line[2 + k] = kHex[(a >> (60 - 4 * k)) & 0xF];
        line[18] = '\n';
        writeAll(line, 19);
    }
    writeStr("--- NT stall: gui stack end ---\n");
}

bool readSmallFile(const char *path, char *out, int cap)
{
    const int fd = ::open(path, O_RDONLY);
    if (fd < 0)
        return false;
    ssize_t n = ::read(fd, out, size_t(cap - 1));
    ::close(fd);
    if (n <= 0)
        return false;
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
        out[--n] = '\0';
    return true;
}

// The dump prints absolute PCs. For a PIE those only resolve offline once the
// load base of each module is known, so the watchdog logs, once, the base
// address of every mapped file: off = pc - base, then
//   addr2line -f -C -e <file> <off>
// resolves the frame (library debug symbols come from debuginfod when the
// distro strips them).
void logModuleBases()
{
    FILE *maps = std::fopen("/proc/self/maps", "r");
    if (!maps)
        return;
    std::vector<std::string> seen;
    char exePath[512];
    const ssize_t exeLen = ::readlink("/proc/self/exe", exePath,
                                     sizeof(exePath) - 1);
    if (exeLen > 0)
        exePath[exeLen] = '\0';
    else
        exePath[0] = '\0';
    char line[512];
    while (std::fgets(line, int(sizeof(line)), maps)) {
        // "start-end perms offset dev inode path"
        char *dash = std::strchr(line, '-');
        if (!dash)
            continue;
        char *sp = std::strchr(dash, ' ');
        if (!sp)
            continue;
        char *path = std::strstr(sp, " /");
        if (!path)
            continue;
        if (char *nl = std::strchr(path, '\n'))
            *nl = '\0';
        path += 1;
        // Only shared objects and the executable itself can appear in a
        // backtrace; skip mappings, locale archives and data blobs.
        const bool isExe = exePath[0] && std::strcmp(path, exePath) == 0;
        if (!isExe && !std::strstr(path, ".so"))
            continue;
        if (std::find(seen.begin(), seen.end(), path) != seen.end())
            continue;
        seen.emplace_back(path);
        *dash = '\0'; // line is now just the start address
        NT_DEBUG("E2E stall mod base=0x%s path=%s\n", line, path);
    }
    std::fclose(maps);
}

// Kernel wait channel of the GUI thread: names the exact blocking point when
// the thread is in D/S state (btrfs commit, futex, pipe, n_tty…), which is a
// backtrace we cannot get for sleeping tasks.
void guiThreadKernelState(char *stateOut, int stateCap, char *wchanOut,
                          int wchanCap)
{
    stateOut[0] = '?';
    stateOut[1] = '\0';
    wchanOut[0] = '-';
    wchanOut[1] = '\0';
    if (g_guiTid <= 0)
        return;
    char path[96];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", int(g_guiTid));
    char buf[1024];
    if (readSmallFile(path, buf, int(sizeof(buf)))) {
        const char *close = std::strrchr(buf, ')');
        if (close && close[1] == ' ') {
            stateOut[0] = close[2];
            stateOut[1] = '\0';
        }
    }
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/wchan", int(g_guiTid));
    char wchan[128];
    if (readSmallFile(path, wchan, int(sizeof(wchan))) && wchan[0])
        std::snprintf(wchanOut, size_t(wchanCap), "%s", wchan);
}
#endif // Q_OS_LINUX

void runWatchdog()
{
    bool stalled = false;
    bool dumped = false;
    long long stallStart = 0;
    long long lastReport = 0;
    bool busy = false;
    long long busyStart = 0;
    bool busyCountsDumped = false;
    long long lastAlive = monoMs();
    long long lastLoop = monoMs();
    while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const long long now = monoMs();
        // selfGap separates "the GUI thread is blocked" (this thread keeps
        // waking, some phase/wchan names the block) from "the whole process
        // was descheduled" (this thread did not run either: in that case the
        // GUI is innocent and the culprit is memory pressure / CPU starvation
        // / a suspend, so no amount of app-level code will fix it).
        const long long selfGap = now - lastLoop;
        lastLoop = now;
        if (selfGap > kSelfGapMs) {
            NT_DEBUG("E2E stall watchdog selfgap=%lld ms "
                     "(whole process not runnable)\n",
                     selfGap);
        }
        const long long beat = g_beatMs.load(std::memory_order_relaxed);
        const long long dangle = now - beat;
        const long long timerMs = g_lastTimerMs.load(std::memory_order_relaxed);
        const long long guiBusy = timerMs > 0 ? now - timerMs : 0;
        const char *phase = g_phase.load(std::memory_order_relaxed);

        // Alive tick: proves the watchdog thread itself is scheduled. If a
        // freeze reproduces with these lines still coming, the watchdog is
        // alive and the GUI thread is what misbehaves; if they stop, the whole
        // process stalled (matches selfgap).
        if (now - lastAlive >= kAliveEveryMs) {
            lastAlive = now;
            NT_DEBUG("E2E stall wd alive dangle=%lld guiBusy=%lld phase=%s\n",
                     dangle, guiBusy, phase);
        }

        // Busy (not blocked): the heartbeat is fresh (some scope keeps
        // refreshing it) but the 200 ms event-loop timer is starved. The GUI
        // thread is running a loop it never yields from.
        if (dangle < kStallMs && guiBusy > kBusyMs) {
            if (!busy) {
                busy = true;
                busyStart = now;
                busyCountsDumped = false;
                NT_DEBUG("E2E STALL busy guiBusy=%lld dangle=%lld phase=%s\n",
                         guiBusy, dangle, phase);
            }
            if (!busyCountsDumped) {
                busyCountsDumped = true;
                logPhaseCounts();
            }
#if defined(Q_OS_LINUX)
            if (guiBusy >= kDumpMs && !g_dumpRequested.exchange(true)) {
                NT_DEBUG("E2E STALL dump request (busy) guiBusy=%lld phase=%s\n",
                         guiBusy, phase);
                ::pthread_kill(g_guiThread, SIGUSR2);
            }
#endif
        } else if (busy && guiBusy <= kBusyMs) {
            busy = false;
            NT_DEBUG("E2E STALL busy end total=%lld ms grace=%lld ms\n",
                     now - busyStart, now - timerMs);
        }

        if (dangle < kStallMs) {
            if (stalled) {
                stalled = false;
                NT_DEBUG("E2E STALL end total=%lld ms phase=%s\n",
                         now - stallStart, phase);
            }
            continue;
        }
        if (!stalled) {
            stalled = true;
            dumped = false;
            stallStart = beat;
            lastReport = 0;
#if defined(Q_OS_LINUX)
            char state[4];
            char wchan[128];
            guiThreadKernelState(state, int(sizeof(state)), wchan,
                                 int(sizeof(wchan)));
            NT_DEBUG("E2E STALL begin dangle=%lld ms phase=%s state=%s "
                     "wchan=%s\n",
                     dangle, phase, state, wchan);
#else
            NT_DEBUG("E2E STALL begin dangle=%lld ms phase=%s\n", dangle,
                     phase);
#endif
            logPhaseCounts();
        } else if (now - lastReport >= kReportEveryMs) {
            NT_DEBUG("E2E STALL still dangle=%lld ms phase=%s\n", dangle,
                     phase);
        }
        lastReport = now;
#if defined(Q_OS_LINUX)
        if (!dumped && dangle >= kDumpMs && !g_dumpRequested.exchange(true)) {
            NT_DEBUG("E2E STALL dump request dangle=%lld ms phase=%s\n",
                     dangle, phase);
            ::pthread_kill(g_guiThread, SIGUSR2);
            dumped = true;
        }
#endif
    }
}

} // namespace

void guiPhase(const char *phase)
{
    if (!phase || !t_isGuiThread || !debugEnabled())
        return;
    t_phase = phase;
    g_phase.store(phase, std::memory_order_relaxed);
    g_beatMs.store(monoMs(), std::memory_order_relaxed);
    countPhase(phase);
}

void guiBeat()
{
    // A heartbeat means the event loop is turning again: the GUI thread is not
    // inside any instrumented call, so the next stall must be attributed to
    // the event loop itself if it does not enter another scope.
    const long long now = monoMs();
    const long long prev = g_lastTimerMs.exchange(now, std::memory_order_relaxed);
    // The 200 ms timer drifting far beyond its interval is the signal of a
    // *saturated* GUI thread (repaint storm, heavy event handling): the event
    // loop is not blocked — the phases keep changing — but it is not keeping
    // up. A hard block never gets here, the watchdog reports it instead.
    constexpr long long kLateMs = 400;
    if (prev > 0 && now - prev > kLateMs) {
        NT_DEBUG("E2E stall heartbeat late delta=%lld ms phase=%s\n",
                 now - prev, g_phase.load(std::memory_order_relaxed));
    }
    t_phase = "event-loop";
    guiPhase("event-loop");
}

GuiPhaseScope::GuiPhaseScope(const char *phase)
    : m_previous(t_phase)
{
    guiPhase(phase);
}

GuiPhaseScope::~GuiPhaseScope()
{
    guiPhase(m_previous ? m_previous : "event-loop");
}

void startStallWatchdog()
{
    t_isGuiThread = true; // this function is called from the GUI thread
    if (!debugEnabled())
        return;
    if (g_started.exchange(true))
        return;
    g_beatMs.store(monoMs());
    g_lastTimerMs.store(monoMs());

    auto *beat = new QTimer(QCoreApplication::instance());
    beat->setTimerType(Qt::CoarseTimer);
    beat->setInterval(200);
    QObject::connect(beat, &QTimer::timeout, []() { nt::guiBeat(); });
    beat->start();

#if defined(Q_OS_LINUX)
    g_guiThread = ::pthread_self();
    g_guiTid = static_cast<pid_t>(::syscall(SYS_gettid));
    if (qEnvironmentVariable("NEVERTUBE_STALL_DUMP") != QLatin1String("0")) {
        struct sigaction sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.sa_handler = stallStackHandler;
        sigemptyset(&sa.sa_mask);
        // SA_RESTART: the blocked syscall is dumped and then resumed, the
        // probe must not turn a 3 s freeze into a broken read.
        sa.sa_flags = SA_RESTART;
        ::sigaction(SIGUSR2, &sa, nullptr);
    }
#endif
    std::thread(runWatchdog).detach();
#if defined(Q_OS_LINUX)
    logModuleBases();
#endif
    NT_DEBUG("E2E stall watchdog activo (umbral=%lld ms, dump=%lld ms)\n",
             kStallMs, kDumpMs);
}

} // namespace nt