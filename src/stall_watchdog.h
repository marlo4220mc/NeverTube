#ifndef NT_STALL_WATCHDOG_H
#define NT_STALL_WATCHDOG_H

// GUI-thread stall probe (diagnostics only, NEVERTUBE_DEBUG sessions).
//
// The Shorts freezes show up in the log as total silences of the main thread:
// no [mpv:] lines (the libmpv event drain runs in the GUI thread), no
// position ticks, no paintGL. From the log we know WHEN, but not WHERE the
// thread is: the hung code flushes nothing, so any instrumented function that
// logs only on entry/exit leaves us guessing.
//
// This module answers "where" without a debugger attached (ptrace_scope=1
// blocks gdb -p on this machine and the user must not be interrupted in the
// middle of a session):
//
//   * nt::guiPhase("name") marks, with one atomic store, what the GUI thread
//     is doing. Cheap enough to be called per frame / per segment.
//   * A watchdog thread (100 ms) notices that the heartbeat stopped, logs the
//     phase, the kernel wait channel and the thread state of the GUI thread
//     (/proc/self/task/<tid>/wchan + stat: 'D' means disk/driver, 'R' a busy
//     loop, 'S' a wait), and once per episode asks the GUI thread itself for
//     a backtrace through a signal (raw PCs, resolved afterwards with
//     addr2line), so a blocked syscall is visible in the stack.
//
// Everything is inert unless NEVERTUBE_DEBUG is set; a second variable,
// NEVERTUBE_STALL_DUMP=0, disables only the backtrace part (the phase and
// wchan lines stay). Windows builds compile the phase part only.

namespace nt {

// Current phase of the GUI thread. Called only from the GUI thread.
void guiPhase(const char *phase);

// Refreshes the heartbeat and, if the GUI thread is idle in the event loop,
// restores the base phase. Called from the 200 ms heartbeat timer.
void guiBeat();

// RAII bracket for a function: sets "phase" on entry and restores the previous
// one on exit. A scope that never exits is exactly what the watchdog reports.
class GuiPhaseScope
{
public:
    explicit GuiPhaseScope(const char *phase);
    ~GuiPhaseScope();

    GuiPhaseScope(const GuiPhaseScope &) = delete;
    GuiPhaseScope &operator=(const GuiPhaseScope &) = delete;

private:
    const char *m_previous = nullptr;
};

// Starts the heartbeat timer and the watchdog thread. Must be called from the
// GUI thread, once, after QApplication exists. No-op without NEVERTUBE_DEBUG.
void startStallWatchdog();

} // namespace nt

#endif // NT_STALL_WATCHDOG_H