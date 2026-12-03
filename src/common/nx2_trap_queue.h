// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>

#include "common/common_types.h"

// [dkbx-guest] Guest write traps and the GPU back thread's buffer cache lock.
//
// EDEN_NX2_TRAP_QUEUE=1 (off by default): a guest write trap that the write hand-off may queue
// (EDEN_NX2_WRITE_HANDOFF: a page the GPU never wrote, with no image and no shader on it) queues
// its range at once instead of first trying the buffer cache's lock. Without it the trap takes
// the lock whenever it is free, in the short gaps between the back's draws, and the back then
// waits for the trap's WriteMemory (Bananza's GameUpdater threads trap ~8,000 times a frame
// each). The queue is applied by the lock's next holder (SpinRecursiveMutex's owner hook), as
// for a trap that found the lock held. A full queue (32 pages) falls back to the lock, which
// applies it. Never on a thread that holds the lock.
// EDEN_NX2_TRAP_QUEUE_AB_MS=<ms>: in-session A/B, on only in odd periods of the steady clock
// (as EDEN_NX2_LIST_INDEXED_DRAW_AB_MS); implies the switch.
// EDEN_NX2_TRAP_STATS=1: every 10 s, per A/B phase, the traps by path and the ranges the lock's
// holders applied from the queue; and per host thread, its contended SpinRecursiveMutex
// acquisitions (count, wait, sleeps), so the back's waits for the traps show without
// EDEN_NX2_GPU_PROFILE.
namespace Common::Nx2TrapQueue {

[[nodiscard]] inline s64 AbMs() {
    static const s64 period = [] {
        const char* const value = std::getenv("EDEN_NX2_TRAP_QUEUE_AB_MS");
        return value != nullptr ? static_cast<s64>(std::atoll(value)) : s64{0};
    }();
    return period;
}

[[nodiscard]] inline bool Enabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_TRAP_QUEUE");
        return (value != nullptr && value[0] == '1') || AbMs() > 0;
    }();
    return enabled;
}

[[nodiscard]] inline bool StatsEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_TRAP_STATS");
        return value != nullptr && value[0] == '1';
    }();
    return enabled;
}

/// The A/B phase of the steady clock now: 1 in odd periods, 0 in even ones; 1 without A/B.
[[nodiscard]] inline u32 PhaseAt(std::chrono::steady_clock::time_point now) {
    const s64 period = AbMs();
    if (period <= 0) {
        return 1;
    }
    const s64 ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    return static_cast<u32>((ms / period) & 1);
}

/// Whether traps queue first now (the switch, and the A/B phase read every 256 calls).
[[nodiscard]] inline bool Now() {
    if (!Enabled()) {
        return false;
    }
    if (AbMs() <= 0) {
        return true;
    }
    thread_local u32 calls = 0;
    thread_local bool on = false;
    if ((calls++ & 255) == 0) {
        on = PhaseAt(std::chrono::steady_clock::now()) != 0;
    }
    return on;
}

enum class Trap : u32 {
    Eligible,     ///< Traps the hand-off may queue
    QueuedFirst,  ///< ...queued at once (this switch)
    Locked,       ///< ...took the free lock (try_lock) and applied the write themselves
    QueuedBusy,   ///< ...found the lock held and queued
    QueueFull,    ///< ...found the queue full and waited for the lock
    Other,        ///< Traps the hand-off may not queue (GPU-written page, images, shaders)
    Drained,      ///< Ranges the lock's holders applied from the queue
    Count,
};

/// Counts one trap (or drained range) for the current phase. Only with EDEN_NX2_TRAP_STATS.
void Note(Trap kind, u32 phase);
/// A contended SpinRecursiveMutex acquisition on this thread.
void NoteContention(u64 ns, bool slept, u32 phase);

} // namespace Common::Nx2TrapQueue
