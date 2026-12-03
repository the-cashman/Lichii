// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>

#include "common/common_types.h"

// Hardware waits for the GPU split's handoffs (diagnostic + test switch, off by default).
//
// The front (GPU thread) and the back (GPUBack) each own a physical core (EDEN_NX2_ISOLATE) and
// hand work to each other hundreds of times a second. Past a short spin each side sleeps on a
// futex; its core then drops into a deep idle state (C2 = CC6 on Zen 3, which flushes the core's
// L1/L2) and the wake costs the idle exit plus a cold cache. The back also blocks in the kernel
// for the host GPU (~60 list flushes a second while Bananza's terrain breaks).
//
// EDEN_NX2_SPLIT_HWWAIT=<us>: for up to this long, those three waits stay in the CPU's user-mode
// address wait (MWAITX on AMD, C1; UMWAIT on Intel; else a pause loop) instead: the split's waits
// on the wake word, the back's host GPU wait by polling the timeline semaphore every
// EDEN_NX2_SPLIT_HWWAIT_POLL_US (default 8). After the budget they block in the OS as before.
// EDEN_NX2_SPLIT_HWWAIT_AB_MS=<ms>: in-session A/B, on only in odd periods of the steady clock.
// EDEN_NX2_SPLIT_HWWAIT_SPIN=1: a pause loop instead (the core stays in C0, so its clock stays up).
// EDEN_NX2_WAKE_STATS=1: wake latency of the split's sleeps (waker's store to the sleeper
// running), by side and wait kind, logged every 10 s by the back.
namespace VideoCommon::Nx2SplitWait {

/// Microseconds of hardware wait before the OS wait; 0 = off.
[[nodiscard]] s64 BudgetUs();
/// Host GPU polling period while waiting in hardware.
[[nodiscard]] s64 PollUs();
/// Whether this moment uses hardware waits (switch on and, under the A/B, an odd period).
[[nodiscard]] bool On();
/// Whether the wake statistics are on.
[[nodiscard]] bool StatsOn();

/// Waits until word != seen or the budget passes. True if it changed.
bool WaitChange(const std::atomic<u32>& word, u32 seen, std::chrono::nanoseconds budget);
/// Waits in hardware for about this long (no address to watch).
void Pause(std::chrono::nanoseconds time);

/// Set on the back thread (its host GPU waits poll).
inline thread_local bool t_on_back = false;

enum Side : u32 { Back = 0, Front = 1, GpuHost = 2, SideCount = 3 };
enum Kind : u32 { Os = 0, Hw = 1, KindCount = 2 };

/// The waker's steady ns before it bumps the wake word (0 = no stamp), per sleeping side.
inline std::atomic<s64> g_wake_stamp[2]{};

[[nodiscard]] inline s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
inline void Stamp(Side side) {
    if (StatsOn()) {
        g_wake_stamp[side].store(NowNs(), std::memory_order_relaxed);
    }
}
/// A sleep of this side ended: started at begin_ns, kind used. Wake latency from the stamp.
void NoteWake(Side side, Kind kind, s64 begin_ns);
/// A wait of this side and kind that ended at the budget (fell to the OS) or finished in it.
void NoteWait(Side side, Kind kind, s64 begin_ns, bool budget_out);
/// Logs and resets every 10 s (any thread; cheap when not due).
void MaybeReport();

} // namespace VideoCommon::Nx2SplitWait
