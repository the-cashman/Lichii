// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "common/logging.h"
#include "video_core/macro_turing.h"

// List indexed draws: indexed draws whose index count is GPU-written.
//
// The culling draws of Donkey Kong Bananza write the index count of later draws into five-word
// records (count, instances, first index, base vertex, base instance), and each record is a
// command list: the last five parameters of the indexed indirect draw macro (3D method 0xe50
// there). To parse those words the front of the split waited for the back to run the work that
// writes them, for the host GPU to finish everything submitted and for the pages to be copied
// back, about twice a frame. The five words have the layout of a host indexed indirect draw
// command: the front sends the address of the list instead, and the back draws indirectly from
// the buffer the host GPU wrote.
//
// The registers and the constant buffer words the macro writes from the record (first index,
// base vertex, base instance) get the words guest memory holds. A list is only taken while
// those are one instance from index 0, vertex 0 and instance 0, as the reset draw of the game
// leaves them; mode 2 checks that the GPU-written record still says the same.
namespace Tegra::Nx2ListIndexedDraw {

/// EDEN_NX2_LIST_INDEXED_DRAW_AB_MS=<ms>, read once: in-session A/B, lists are taken (mode 1) only
/// in odd periods of the steady clock (as EDEN_NX2_ACQ_AB_MS); 0 or unset = no A/B.
[[nodiscard]] inline s64 AbPeriodMs() {
    static const s64 period = [] {
        const char* const value = std::getenv("EDEN_NX2_LIST_INDEXED_DRAW_AB_MS");
        const s64 ms = value != nullptr ? std::atoll(value) : 0;
        if (ms > 0) {
            LOG_INFO(HW_GPU, "EDEN_NX2_LIST_INDEXED_DRAW_AB_MS={}: list indexed draws in odd "
                             "periods of the steady clock",
                     ms);
        }
        return ms;
    }();
    return period;
}

/// EDEN_NX2_LIST_INDEXED_DRAW, read once: 1 = indirect draw, 0 (the default here; upstream's
/// default is 1) = off (the front reads the words back), 2 = off, and every list that would be
/// taken is checked after its words are read back. EDEN_NX2_LIST_INDEXED_DRAW_AB_MS implies 1.
[[nodiscard]] inline int Mode() {
    static const int mode = [] {
        const char* const value = std::getenv("EDEN_NX2_LIST_INDEXED_DRAW");
        return value != nullptr ? std::atoi(value) : (AbPeriodMs() > 0 ? 1 : 0);
    }();
    return mode;
}

/// Mode 1 under the A/B: whether this period takes lists.
[[nodiscard]] inline bool AbOn() {
    const s64 period = AbPeriodMs();
    if (period <= 0) {
        return true;
    }
    const s64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    return ((ms / period) & 1) != 0;
}

/// [bazzite dkbx-stall] EDEN_NX2_LIST_DRAW_DELTA=1: list indexed draws take the fast draw (delta)
/// path as the direct draws around them do, and keep its chain. Before, each was resolved in full
/// (indirect draws were ineligible), and so was the draw after it: ~4.7 us more each on GPUBack,
/// ~1,500 full resolves a frame while Bananza's terrain breaks (500-1,100 list indexed draws a
/// frame). What a list indexed draw changes besides registers (the address it draws from, its index
/// buffer bound as far as it can be read) is bound for every draw on either path: the indirect
/// buffer by UpdateGraphicsBuffers, the index buffer through its dirty flag.
/// EDEN_NX2_LIST_DRAW_DELTA_AB_MS=<ms>: in-session A/B, on in odd periods of the steady clock
/// ((steady_ns / 1e6 / ms) % 2 == 1), off in even ones; implies 1. EDEN_NX2_FAST_DRAW_VERIFY=1
/// resolves the delta draws in full and compares (the list indexed ones among them).
[[nodiscard]] inline s64 DeltaAbPeriodMs() {
    static const s64 period = [] {
        const char* const value = std::getenv("EDEN_NX2_LIST_DRAW_DELTA_AB_MS");
        const s64 ms = value != nullptr ? std::atoll(value) : 0;
        if (ms > 0) {
            LOG_INFO(HW_GPU, "EDEN_NX2_LIST_DRAW_DELTA_AB_MS={}: list indexed delta draws in odd "
                             "periods of the steady clock",
                     ms);
        }
        return ms;
    }();
    return period;
}

[[nodiscard]] inline bool DeltaMode() {
    static const bool on = [] {
        const char* const value = std::getenv("EDEN_NX2_LIST_DRAW_DELTA");
        return value != nullptr ? value[0] == '1' : DeltaAbPeriodMs() > 0;
    }();
    return on;
}

/// Whether list indexed draws take the delta path now (the switch and its A/B phase).
[[nodiscard]] inline bool DeltaOn() {
    if (!DeltaMode()) {
        return false;
    }
    const s64 period = DeltaAbPeriodMs();
    if (period <= 0) {
        return true;
    }
    const s64 ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
    return ((ms / period) & 1) != 0;
}

/// EDEN_NX2_LIST_INDEXED_DRAW_DIAG: the counters below are logged every 2 s.
[[nodiscard]] inline bool Diagnostics() {
    static const bool enabled = std::getenv("EDEN_NX2_LIST_INDEXED_DRAW_DIAG") != nullptr;
    return enabled || Mode() == 2;
}

// The 3D registers the macro writes (checked against Maxwell3D::Regs where it is used).
inline constexpr u32 VertexIdBase = 0x446;
inline constexpr u32 BaseVertex = 0x50d;
inline constexpr u32 BaseInstance = 0x50e;
inline constexpr u32 DrawEnd = 0x585;
inline constexpr u32 DrawBegin = 0x586;
inline constexpr u32 IndexFirst = 0x5f7;
inline constexpr u32 IndexCount = 0x5f8;
inline constexpr u32 ConstBufferOffset = 0x8e3;
inline constexpr u32 ConstBufferData = 0x8e4;

/// Whether the macro at `start` of `code` is the indexed indirect draw: with the parameters
/// topology, index count, instances, first index, base vertex and base instance it writes the
/// first index, the base vertex and instance (registers, and constant buffer words 0x640 and
/// 0x644), draws `instances` times in an instance loop and writes the bases back to zero.
[[nodiscard]] inline bool IsIndexedDrawMacro(std::span<const u32> code, u32 start) {
    const auto effects = TuringMacroInterpreter::AnalyzeEffects(code, start);
    constexpr std::array<u32, 10> written{
        VertexIdBase, BaseVertex, BaseInstance,      DrawEnd,         DrawBegin,
        IndexFirst,   IndexCount, ConstBufferOffset, ConstBufferData, ConstBufferData + 1};
    if (!effects.methods_known || effects.data_ram ||
        !std::ranges::equal(effects.methods, written)) {
        return false;
    }
    TuringMacroInterpreter probe;
    constexpr std::array<std::array<u32, 6>, 3> samples{{
        {4U, 0x12345678U, 1U, 0x9ABCDEF0U, 0x0F0F0F0FU, 0xF0F0F0F0U},
        {0xFFFFU, 0xFFFFFFFFU, 0U, 1U, 0xFFFFFFFFU, 0U},
        {1U, 0U, 3U, 0U, 0U, 0xFFFFFFFFU},
    }};
    for (const auto& sample : samples) {
        const u32 topology = sample[0], count = sample[1], instances = sample[2];
        const u32 first = sample[3], base_vertex = sample[4], base_instance = sample[5];
        std::vector<std::pair<u32, u32>> expected{
            {IndexFirst, first},         {VertexIdBase, base_vertex},
            {BaseVertex, base_vertex},   {BaseInstance, base_instance},
            {ConstBufferOffset, 0x640U}, {ConstBufferData, base_vertex},
            {ConstBufferData + 1, base_instance}};
        for (u32 instance = 0; instance < instances; ++instance) {
            // Instance id (bits 27:26): First, then Subsequent.
            expected.emplace_back(DrawBegin, instance == 0 ? topology : topology | (1U << 26));
            expected.emplace_back(IndexCount, count);
            expected.emplace_back(DrawEnd, 0U);
        }
        expected.emplace_back(VertexIdBase, 0U);
        expected.emplace_back(BaseVertex, 0U);
        expected.emplace_back(BaseInstance, 0U);
        expected.emplace_back(ConstBufferOffset, 0x640U);
        expected.emplace_back(ConstBufferData, 0U);
        expected.emplace_back(ConstBufferData + 1, 0U);
        std::vector<u32> parameters(sample.begin(), sample.end());
        std::vector<std::pair<u32, u32>> emits;
        const auto result = probe.Execute(
            code, start, parameters, [](u32) { return 0U; },
            [&emits](u32 address, u32 value) {
                emits.emplace_back(address, value);
                return emits.size() < 64;
            });
        if (!result.success || result.consumed != sample.size() || probe.read_registers ||
            emits != expected) {
            return false;
        }
    }
    return true;
}

struct Stats {
    std::atomic<u64> taken{};          ///< Front: lists sent as an address
    std::atomic<u64> refused_record{}; ///< Front: record not one instance from 0, 0, 0
    std::atomic<u64> refused{};        ///< Front: another macro or call shape
    std::atomic<u64> drawn{};          ///< Back: drawn indirectly
    std::atomic<u64> dropped{};        ///< Back: address left at a draw of another kind
    std::atomic<u64> checked{};        ///< Front, mode 2: records read back
    std::atomic<u64> mismatched{};     ///< Front, mode 2: of those, changed past the count
    /// Back, EDEN_NX2_LIST_DRAW_DELTA: list indexed draws prepared on the delta path, in full
    /// with the switch on (why: the fast draw stats), and in full with it off (A/B off phase)
    std::atomic<u64> delta{};
    std::atomic<u64> full_on{};
    std::atomic<u64> full_off{};
};
inline Stats g_stats;

inline void Count(std::atomic<u64>& counter) {
    counter.fetch_add(1, std::memory_order_relaxed);
}

/// Front thread.
inline void MaybeLog() {
    if (!Diagnostics()) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds{2}) {
        return;
    }
    window = now;
    const auto take = [](std::atomic<u64>& counter) {
        return counter.exchange(0, std::memory_order_relaxed);
    };
    const u64 taken = take(g_stats.taken);
    const u64 refused_record = take(g_stats.refused_record);
    const u64 refused = take(g_stats.refused);
    const u64 drawn = take(g_stats.drawn);
    const u64 dropped = take(g_stats.dropped);
    const u64 checked = take(g_stats.checked);
    const u64 mismatched = take(g_stats.mismatched);
    const u64 delta = take(g_stats.delta);
    const u64 full_on = take(g_stats.full_on);
    const u64 full_off = take(g_stats.full_off);
    LOG_INFO(HW_GPU,
             "list indexed draw 2s: {} lists taken, {} refused by their record, {} refused "
             "otherwise | back: {} drawn indirectly, {} dropped | check: {} read back, {} "
             "changed past the count | prepared: {} delta, {} full (switch on), {} full (off)",
             taken, refused_record, refused, drawn, dropped, checked, mismatched, delta, full_on,
             full_off);
}

} // namespace Tegra::Nx2ListIndexedDraw
