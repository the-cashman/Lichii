// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <span>
#include <unordered_set>

#include "common/common_types.h"
#include "common/logging.h"

/// EDEN_NX2_SEGMENT_PROBE=1 (diagnostic, front thread only): how many draws come from GPFIFO
/// entries (command segments) that the previous frame also ran: the same GPU address and bytes
/// ("exact"), the same bytes anywhere ("bytes"), and exact with the same 3D register state at the
/// entry's start ("state"; the front's register mirror; macro code and data RAM not included).
/// The ceiling of memoizing the back's work per segment. Entries the front never parses
/// (GPU-written list draws taken whole) count as "unparsed".
namespace VideoCommon::Nx2SegmentProbe {

inline const bool g_enabled = [] {
    const char* const value = std::getenv("EDEN_NX2_SEGMENT_PROBE");
    return value != nullptr && value[0] == '1';
}();

/// Bumped by the renderer once a frame (any thread).
inline std::atomic<u64> g_frame{0};

struct State {
    std::unordered_set<u64> prev_exact, cur_exact, prev_bytes, cur_bytes, prev_state, cur_state;
    u64 frame{~u64{0}};
    bool parsed{};
    bool exact{};
    bool bytes{};
    bool same_state{};
    u64 frames{};
    u64 entries{};
    u64 entries_exact{};
    u64 words{};
    u64 words_exact{};
    u64 draws{};
    u64 draws_unparsed{};
    u64 draws_exact{};
    u64 draws_bytes{};
    u64 draws_state{};
    std::chrono::steady_clock::time_point window{};
};

inline State& Get() {
    static State state;
    return state;
}

[[nodiscard]] inline u64 Hash(const u32* words, size_t count, u64 seed) {
    u64 hash = seed ^ 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < count; ++i) {
        hash ^= words[i];
        hash *= 0xff51afd7ed558ccdULL;
        hash ^= hash >> 29;
    }
    return hash;
}

inline void Rotate(State& s) {
    const u64 frame = g_frame.load(std::memory_order_relaxed);
    if (frame == s.frame) {
        return;
    }
    if (s.frame != ~u64{0}) {
        ++s.frames;
    }
    s.frame = frame;
    s.prev_exact.swap(s.cur_exact);
    s.cur_exact.clear();
    s.prev_bytes.swap(s.cur_bytes);
    s.cur_bytes.clear();
    s.prev_state.swap(s.cur_state);
    s.cur_state.clear();
}

/// At the start of each GPFIFO entry.
inline void BeginEntry() {
    State& s = Get();
    s.parsed = s.exact = s.bytes = s.same_state = false;
}

/// An entry the front parses: its address, words and the 3D register state it starts from.
inline void ParsedEntry(u64 address, const u32* words, size_t count, u64 state_hash) {
    State& s = Get();
    Rotate(s);
    const u64 bytes = Hash(words, count, count);
    const u64 exact = bytes ^ (address * 0x9E3779B97F4A7C15ULL);
    const u64 with_state = exact ^ (state_hash * 0xc2b2ae3d27d4eb4fULL);
    s.parsed = true;
    s.bytes = s.prev_bytes.contains(bytes);
    s.exact = s.prev_exact.contains(exact);
    s.same_state = s.prev_state.contains(with_state);
    s.cur_bytes.insert(bytes);
    s.cur_exact.insert(exact);
    s.cur_state.insert(with_state);
    ++s.entries;
    s.words += count;
    if (s.exact) {
        ++s.entries_exact;
        s.words_exact += count;
    }
}

inline void Report(State& s) {
    const auto now = std::chrono::steady_clock::now();
    if (now - s.window < std::chrono::seconds{10}) {
        return;
    }
    s.window = now;
    if (s.frames != 0 && s.draws != 0) {
        const double frames = static_cast<double>(s.frames);
        const auto pct = [&](u64 part) {
            return 100.0 * static_cast<double>(part) / static_cast<double>(s.draws);
        };
        LOG_INFO(HW_GPU,
                 "Segment probe over {} frames: {:.0f} entries/frame ({:.1f}% as the previous "
                 "frame's: address and bytes), {:.0f} words/frame ({:.1f}%) | {:.0f} draws/frame: "
                 "{:.1f}% from entries the previous frame ran (address and bytes), {:.1f}% same "
                 "bytes anywhere, {:.1f}% exact with the same 3D registers at the entry, {:.1f}% "
                 "from unparsed (GPU-written) entries",
                 s.frames, static_cast<double>(s.entries) / frames,
                 s.entries ? 100.0 * static_cast<double>(s.entries_exact) / static_cast<double>(s.entries) : 0.0,
                 static_cast<double>(s.words) / frames,
                 s.words ? 100.0 * static_cast<double>(s.words_exact) / static_cast<double>(s.words) : 0.0,
                 static_cast<double>(s.draws) / frames, pct(s.draws_exact), pct(s.draws_bytes),
                 pct(s.draws_state), pct(s.draws_unparsed));
    }
    s.frames = s.entries = s.entries_exact = s.words = s.words_exact = 0;
    s.draws = s.draws_unparsed = s.draws_exact = s.draws_bytes = s.draws_state = 0;
}

/// A 3D draw.end the front sends.
inline void Draw() {
    State& s = Get();
    ++s.draws;
    if (!s.parsed) {
        ++s.draws_unparsed;
    } else {
        s.draws_exact += s.exact ? 1 : 0;
        s.draws_bytes += s.bytes ? 1 : 0;
        s.draws_state += s.same_state ? 1 : 0;
    }
    if ((s.draws & 1023) == 0) {
        Report(s);
    }
}

} // namespace VideoCommon::Nx2SegmentProbe
