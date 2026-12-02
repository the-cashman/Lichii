// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstdlib>

#include "common/settings.h"

namespace Service {

inline u32 Nx2ConfiguredFpsLimit() {
    static const u32 forced_fps_limit = [] {
        const char* value = std::getenv("EDEN_NX2_FPS_LIMIT");
        return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
    }();
    return forced_fps_limit != 0 ? forced_fps_limit : Settings::values.fps_limit.GetValue();
}

/// Rate of the nx2:vi2 vsync event the game starts frames on: Settings frame_rate_limit, or
/// EDEN_NX2_VSYNC_HZ=<rate> for experiments. A mode that needs a faster event raises the setting to
/// at_least; the online speed lock and EDEN_NX2_VSYNC_HZ stay as they are.
inline u32 Nx2VsyncRateHz(bool online_locked, u32 at_least = 0) {
    if (online_locked) {
        return Settings::OnlineFrameRate;
    }
    static const long long forced = [] {
        const char* text = std::getenv("EDEN_NX2_VSYNC_HZ");
        return text ? (std::max)(std::strtoll(text, nullptr, 10), 1LL) : 0LL;
    }();
    return forced != 0
               ? static_cast<u32>(forced)
               : (std::max)({u32{Settings::values.frame_rate_limit.GetValue()}, u32{1}, at_least});
}

/// TotK's Switch 2 Edition asks for swap interval 2 once a frame, its present included, takes
/// about 16 ms, and waits for its buffers' release fences outside that time. Held in the present
/// until its deadline, it measured every frame at 33 ms and stayed at 30 fps: its presents return
/// at once and the release fence paces it, as on the console. It doesn't start frames on the vsync
/// event either.
inline bool Nx2ReleasePaced(u64 program_id) {
    return program_id == 0x0400F2C0115B6001ULL;
}

}
