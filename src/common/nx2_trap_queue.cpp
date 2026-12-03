// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/nx2_trap_queue.h"

#include "common/logging.h"

#ifdef __linux__
#include <pthread.h>
#endif

namespace Common::Nx2TrapQueue {

namespace {

constexpr size_t Kinds = static_cast<size_t>(Trap::Count);
std::array<std::array<std::atomic<u64>, Kinds>, 2> g_traps{};
std::atomic<s64> g_window_start{};

s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void MaybeReport() {
    const s64 now = NowNs();
    s64 start = g_window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        g_window_start.compare_exchange_strong(start, now, std::memory_order_relaxed);
        return;
    }
    if (now - start < 10'000'000'000LL ||
        !g_window_start.compare_exchange_strong(start, now, std::memory_order_relaxed)) {
        return;
    }
    const double seconds = static_cast<double>(now - start) / 1e9;
    for (u32 phase = 0; phase < 2; ++phase) {
        std::array<u64, Kinds> v{};
        for (size_t i = 0; i < Kinds; ++i) {
            v[i] = g_traps[phase][i].exchange(0, std::memory_order_relaxed);
        }
        if (v[static_cast<size_t>(Trap::Eligible)] + v[static_cast<size_t>(Trap::Other)] == 0) {
            continue;
        }
        const auto per_s = [&](Trap kind) {
            return static_cast<u64>(static_cast<double>(v[static_cast<size_t>(kind)]) / seconds);
        };
        LOG_INFO(HW_GPU,
                 "nx2 trap stats phase {} over {:.1f} s (per s, both phases' wall time): write "
                 "traps that may queue {} (queued first {}, took the free lock {}, queued while "
                 "held {}, queue full {}), other traps {}, ranges applied from the queue {}",
                 phase, seconds, per_s(Trap::Eligible), per_s(Trap::QueuedFirst),
                 per_s(Trap::Locked), per_s(Trap::QueuedBusy), per_s(Trap::QueueFull),
                 per_s(Trap::Other), per_s(Trap::Drained));
    }
}

struct ThreadContention {
    std::array<u64, 2> count{};
    std::array<u64, 2> ns{};
    std::array<u64, 2> sleeps{};
    s64 window_start{};
};

} // Anonymous namespace

void Note(Trap kind, u32 phase) {
    // Per thread, added to the shared totals every 1024 notes: ~a million traps a second on six
    // guest cores would otherwise contend on these counters' cache lines.
    thread_local std::array<std::array<u64, Kinds>, 2> local{};
    thread_local u32 calls = 0;
    ++local[phase & 1][static_cast<size_t>(kind)];
    if ((++calls & 1023) != 0) {
        return;
    }
    for (size_t p = 0; p < 2; ++p) {
        for (size_t i = 0; i < Kinds; ++i) {
            if (local[p][i] != 0) {
                g_traps[p][i].fetch_add(local[p][i], std::memory_order_relaxed);
                local[p][i] = 0;
            }
        }
    }
    MaybeReport();
}

void NoteContention(u64 ns, bool slept, u32 phase) {
    thread_local ThreadContention t;
    const s64 now = NowNs();
    if (t.window_start == 0) {
        t.window_start = now;
    }
    t.count[phase & 1] += 1;
    t.ns[phase & 1] += ns;
    t.sleeps[phase & 1] += slept ? 1 : 0;
    if (now - t.window_start < 10'000'000'000LL) {
        return;
    }
    const double seconds = static_cast<double>(now - t.window_start) / 1e9;
    char name[32]{};
#ifdef __linux__
    pthread_getname_np(pthread_self(), name, sizeof(name));
#endif
    LOG_INFO(HW_GPU,
             "nx2 spin contention {} over {:.1f} s (per s of wall time): phase 0 {:.0f} waits "
             "{:.2f} ms {:.0f} sleeps, phase 1 {:.0f} waits {:.2f} ms {:.0f} sleeps",
             name, seconds, static_cast<double>(t.count[0]) / seconds,
             static_cast<double>(t.ns[0]) / 1e6 / seconds,
             static_cast<double>(t.sleeps[0]) / seconds,
             static_cast<double>(t.count[1]) / seconds,
             static_cast<double>(t.ns[1]) / 1e6 / seconds,
             static_cast<double>(t.sleeps[1]) / seconds);
    t = ThreadContention{};
    t.window_start = now;
}

} // namespace Common::Nx2TrapQueue
