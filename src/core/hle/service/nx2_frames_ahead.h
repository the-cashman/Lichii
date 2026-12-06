// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

namespace Service {

/// Titles with their own frames-ahead default.
namespace Nx2FramesAheadTitles {
// Its channels wait on each other every frame, so it always ran a frame ahead, where it rewrote
// memory the GPU thread hadn't read yet (misread commands, then a freeze or crash;
// rubberbanding while moving).
inline constexpr u64 DonkeyKongBananza = 0x040074A01BF12000ULL;
// Reuses its command memory as if the GPU were at most a frame behind.
inline constexpr u64 SplatoonRaiders = 0x0400380020056000ULL;
// Waited ~12 ms a frame on its previous frame's fence (#161).
inline constexpr u64 OcarinaOfTime = 0x0400486024DEC000ULL;
// Waited for every frame's fence while the GPU stayed about a third busy (#1725): handheld
// 1.5x, uncapped, 33-37 FPS with 200-300 frames of 50 ms or more in 90 s, against 53 FPS and
// under 10 such frames a frame ahead.
inline constexpr u64 FireEmblemFortunesWeave = 0x04007EF01F8AE000ULL;
// Its GPU channels wait on semaphores the game releases only after the present returns.
inline constexpr u64 DuskbloodsNetworkTest = 0x0400D1D02399A000ULL;
// City Trial waited ~5 ms a frame per worker for its own frame; a frame ahead it renders
// correctly and runs ~17% faster (42 -> 49 fps).
inline constexpr u64 KirbyAirRiders = 0x040077201BE50000ULL;
} // namespace Nx2FramesAheadTitles

/// Which fence a present waits for: this frame's (0), the previous frame's, so the game prepares
/// the next frame meanwhile (1), or this frame's unless a suspended channel needs the present to
/// return first (-1, every title without its own default). `env_setting` is EDEN_NX2_FRAMES_AHEAD
/// (-1 when unset), which overrides the per-title choice for every game.
[[nodiscard]] constexpr int Nx2FramesAhead(int env_setting, u64 program_id) {
    if (env_setting != -1) {
        return env_setting;
    }
    using namespace Nx2FramesAheadTitles;
    if (program_id == DonkeyKongBananza || program_id == SplatoonRaiders) {
        return 0;
    }
    if (program_id == OcarinaOfTime || program_id == FireEmblemFortunesWeave ||
        program_id == DuskbloodsNetworkTest || program_id == KirbyAirRiders) {
        return 1;
    }
    return -1;
}

/// A frame ahead with the previous frame still on the GPU, the present also waits for this
/// frame. Whether that wait gives up once a GPU channel suspends, as the adaptive mode does,
/// instead of holding the present for up to 4 s: a suspended channel may need the present to
/// return before this frame can finish. Only for the per-title defaults that need it; Ocarina of
/// Time and an explicit EDEN_NX2_FRAMES_AHEAD=1 keep the fixed wait.
[[nodiscard]] constexpr bool Nx2AheadWaitYields(int env_setting, u64 program_id) {
    using namespace Nx2FramesAheadTitles;
    return env_setting == -1 &&
           (program_id == FireEmblemFortunesWeave || program_id == DuskbloodsNetworkTest);
}

} // namespace Service
