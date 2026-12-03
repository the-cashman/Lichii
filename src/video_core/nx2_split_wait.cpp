// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <thread>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#if defined(__GNUC__) || defined(__clang__)
#include <x86intrin.h>
#endif
#endif

#include "common/cpu_features.h"
#include "common/logging.h"
#include "common/event_wait.h"
#include "video_core/nx2_split_wait.h"

namespace VideoCommon::Nx2SplitWait {

namespace {

s64 ReadInt(const char* name, s64 fallback) {
    const char* const value = std::getenv(name);
    return value != nullptr && value[0] != '\0' ? std::atoll(value) : fallback;
}

s64 AbPeriodMs() {
    static const s64 period = ReadInt("EDEN_NX2_SPLIT_HWWAIT_AB_MS", 0);
    return period;
}

// [side][kind]: wakes with a stamp, their latency sum/max, a histogram (<2, <5, <10, <20, <50,
// <100, <200, >=200 us), waits, waits that ran out of budget, total wait ns.
constexpr std::array<s64, 7> Edges{2'000, 5'000, 10'000, 20'000, 50'000, 100'000, 200'000};
struct Cell {
    std::atomic<u64> wakes{}, unstamped{}, lat_sum{}, lat_max{}, waits{}, budget_out{}, wait_ns{};
    std::array<std::atomic<u64>, Edges.size() + 1> hist{};
};
std::array<std::array<Cell, KindCount>, SideCount> g_cells{};

void Add(std::atomic<u64>& c, u64 v) {
    c.fetch_add(v, std::memory_order_relaxed);
}

bool SpinMode();

#if defined(__x86_64__) && defined(__clang__)
__attribute__((target("waitpkg,mwaitx")))
#endif
bool WaitChangeImpl(const std::atomic<u32>& word, u32 seen, std::chrono::nanoseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
#if defined(__x86_64__)
    if (const auto& caps = Common::g_cpu_caps; (caps.monitorx || caps.waitpkg) && !SpinMode()) {
        auto* const line = const_cast<std::atomic<u32>*>(&word);
        const u64 ticks_per_second = Common::g_wall_clock.NsToTicks(std::chrono::seconds{1});
        while (true) {
            if (caps.monitorx) {
                _mm_monitorx(line, 0, 0);
            } else {
                _umonitor(line);
            }
            if (word.load(std::memory_order_seq_cst) != seen) {
                return true;
            }
            const u32 cycles = Common::MwaitxTimeoutCycles(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    deadline - std::chrono::steady_clock::now()),
                ticks_per_second);
            if (cycles == 0) {
                return false;
            }
            if (caps.monitorx) {
                _mm_mwaitx(1 << 1, 0u, cycles);
            } else {
                _umwait(0, __rdtsc() + cycles);
            }
        }
    }
#endif
    while (word.load(std::memory_order_seq_cst) == seen) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
#if defined(__x86_64__)
        _mm_pause();
#else
        std::this_thread::yield();
#endif
    }
    return true;
}

// EDEN_NX2_SPLIT_HWWAIT_SPIN=1: a pause loop instead of MWAITX/UMWAIT (the core stays in C0 at full
// clock: the hardware's frequency choice sees it busy).
bool SpinMode() {
    static const bool spin = ReadInt("EDEN_NX2_SPLIT_HWWAIT_SPIN", 0) != 0;
    return spin;
}

} // Anonymous namespace

s64 BudgetUs() {
    static const s64 budget = [] {
        const s64 us = std::max<s64>(ReadInt("EDEN_NX2_SPLIT_HWWAIT", 0), 0);
        if (us > 0) {
            LOG_INFO(HW_GPU,
                     "EDEN_NX2_SPLIT_HWWAIT={}: split handoffs and the back's host GPU waits stay "
                     "in a hardware wait for up to {} us (A/B period {} ms, poll {} us, {})",
                     us, us, AbPeriodMs(), ReadInt("EDEN_NX2_SPLIT_HWWAIT_POLL_US", 8),
                     SpinMode() ? "pause loop" : "MWAITX/UMWAIT");
        }
        return us;
    }();
    return budget;
}

s64 PollUs() {
    static const s64 poll = std::max<s64>(ReadInt("EDEN_NX2_SPLIT_HWWAIT_POLL_US", 8), 1);
    return poll;
}

bool On() {
    if (BudgetUs() <= 0) {
        return false;
    }
    const s64 period = AbPeriodMs();
    if (period <= 0) {
        return true;
    }
    return ((NowNs() / 1'000'000 / period) & 1) != 0;
}

bool StatsOn() {
    static const bool on = ReadInt("EDEN_NX2_WAKE_STATS", 0) != 0;
    return on;
}

bool WaitChange(const std::atomic<u32>& word, u32 seen, std::chrono::nanoseconds budget) {
    return WaitChangeImpl(word, seen, budget);
}

void Pause(std::chrono::nanoseconds time) {
    static std::atomic<u32> never{};
    WaitChangeImpl(never, 0, time);
}

void NoteWake(Side side, Kind kind, s64 begin_ns) {
    if (!StatsOn()) {
        return;
    }
    Cell& cell = g_cells[side][kind];
    const s64 now = NowNs();
    const s64 stamp = side < 2 ? g_wake_stamp[side].load(std::memory_order_relaxed) : 0;
    Add(cell.waits, 1);
    Add(cell.wait_ns, static_cast<u64>(std::max<s64>(now - begin_ns, 0)));
    if (stamp < begin_ns || stamp > now) {
        Add(cell.unstamped, 1);
        return;
    }
    const s64 lat = now - stamp;
    Add(cell.wakes, 1);
    Add(cell.lat_sum, static_cast<u64>(lat));
    u64 seen = cell.lat_max.load(std::memory_order_relaxed);
    while (static_cast<u64>(lat) > seen &&
           !cell.lat_max.compare_exchange_weak(seen, static_cast<u64>(lat),
                                               std::memory_order_relaxed)) {
    }
    const size_t bucket = static_cast<size_t>(
        std::upper_bound(Edges.begin(), Edges.end(), lat) - Edges.begin());
    Add(cell.hist[bucket], 1);
}

void NoteWait(Side side, Kind kind, s64 begin_ns, bool budget_out) {
    if (!StatsOn()) {
        return;
    }
    Cell& cell = g_cells[side][kind];
    Add(cell.waits, 1);
    Add(cell.wait_ns, static_cast<u64>(std::max<s64>(NowNs() - begin_ns, 0)));
    if (budget_out) {
        Add(cell.budget_out, 1);
    }
}

void MaybeReport() {
    if (!StatsOn()) {
        return;
    }
    static std::atomic<s64> next{0};
    const s64 now = NowNs();
    s64 due = next.load(std::memory_order_relaxed);
    if (due == 0) {
        next.compare_exchange_strong(due, now + 10'000'000'000);
        return;
    }
    if (now < due || !next.compare_exchange_strong(due, now + 10'000'000'000)) {
        return;
    }
    static constexpr const char* SideNames[]{"back", "front", "host GPU"};
    static constexpr const char* KindNames[]{"os", "hw"};
    for (u32 s = 0; s < SideCount; ++s) {
        for (u32 k = 0; k < KindCount; ++k) {
            Cell& c = g_cells[s][k];
            const u64 waits = c.waits.exchange(0, std::memory_order_relaxed);
            const u64 wakes = c.wakes.exchange(0, std::memory_order_relaxed);
            const u64 sum = c.lat_sum.exchange(0, std::memory_order_relaxed);
            const u64 max = c.lat_max.exchange(0, std::memory_order_relaxed);
            const u64 unstamped = c.unstamped.exchange(0, std::memory_order_relaxed);
            const u64 out = c.budget_out.exchange(0, std::memory_order_relaxed);
            const u64 wait_ns = c.wait_ns.exchange(0, std::memory_order_relaxed);
            std::array<u64, Edges.size() + 1> h{};
            for (size_t i = 0; i < h.size(); ++i) {
                h[i] = c.hist[i].exchange(0, std::memory_order_relaxed);
            }
            if (waits == 0) {
                continue;
            }
            LOG_INFO(HW_GPU,
                     "Wake stats 10 s: {} {}: {} waits {:.1f} ms, {} out of budget; stamped wakes "
                     "{} mean {:.1f} us max {:.1f} us (unstamped {}); hist us <2 {} <5 {} <10 {} "
                     "<20 {} <50 {} <100 {} <200 {} >=200 {}",
                     SideNames[s], KindNames[k], waits, static_cast<double>(wait_ns) / 1e6, out,
                     wakes, wakes ? static_cast<double>(sum) / wakes / 1e3 : 0.0,
                     static_cast<double>(max) / 1e3, unstamped, h[0], h[1], h[2], h[3], h[4], h[5],
                     h[6], h[7]);
        }
    }
}

} // namespace VideoCommon::Nx2SplitWait
