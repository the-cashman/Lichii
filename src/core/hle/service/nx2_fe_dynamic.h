// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>

#include "common/common_types.h"

namespace Service::Nx2FeDynamic {

// Fire Emblem: Fortune's Weave steps its logic by 60 / target per frame (target = the frame rate
// word the emulator writes, loader/fps_target.h). EDEN_NX2_FE_TARGET=dynamic lets the frame rate
// follow what the PC holds, between min and max, while the game keeps real time.
//
// Two parts of the game keep time differently, and both need even frames:
// - most of its logic adds the step 60 / target each frame;
// - app::time::Manager (main+0x180eea0) adds max(step, elapsed) when elapsed reaches step + 0.1
//   60 Hz frames, else the step: a frame shorter than its step still counts a whole step. Uneven
//   frames (a short catch-up frame after a slow one) therefore run it ahead of real time
//   (measured: 2-5 % ahead with a floating, unheld rate at 110-120 fps).
// So the controller paces as well: each present is released no earlier than the previous
// release plus the hold (1000 / rate), and the rate follows the game's work time (80th
// percentile of the last 32 frames, +3 % and 0.3 ms margin; down at once, up by at most 1 % a
// frame), so frames are even. The target written for the next frame is the one whose step equals
// the hold plus 1/CarryFrames of the carried error (real frame time minus the time credited,
// 1000 / target of the target that frame ran with), so integer rounding and late frames are paid
// back. The step can therefore differ from the frame (rounding: target 93, a 10.75 ms step, in a
// 10.6 ms frame; payback: longer or shorter steps). For any frame shorter than step + 0.1 60 Hz
// frames both parts of the game count the step, and the carried error accounts for it. They
// differ only for a frame late by more than that: app::time::Manager counts its real length, the
// rest of the logic the step. The error follows the step logic, so paying it back runs
// app::time::Manager ahead by those frames' lateness (a model in the unit tests: none with even
// work, 0.3-5 % with the jittery loads tried); not paying it back would leave the step logic behind by as much instead. Targets stay between min and max (TargetFor): above 60 the game needs
// the loader's result list patch, which max accounts for (loader/fps_target.h Limit), and steps
// beyond the game's 30 FPS step (2.0) are not used. Time the game ran ahead at max stays carried
// (at most MaxCarryMs).
class Controller {
public:
    static constexpr double CarryFrames = 8.0;   // error paid back over this many frames
    static constexpr double MaxCarryMs = 33.4;   // at most two 60 Hz frames of debt or credit
    static constexpr double MaxFrameMs = 100.0;  // longer: a load or a pause, not a frame rate
    static constexpr double Percentile = 0.8;
    static constexpr double Margin = 1.03;
    static constexpr double MarginMs = 0.3;
    static constexpr double RiseLimit = 1.01; // rate rises at most 1 % a frame

    struct Step {
        u32 target;        ///< write this for the next frame
        double release_ms; ///< hold the present until this time (same clock as now_ms)
        double hold_ms;    ///< the pacing interval in effect
    };

    /// The target whose step is hold_ms plus 1/CarryFrames of error_ms, between low and high
    /// (fps): a carried error never takes it above high.
    [[nodiscard]] static u32 TargetFor(double hold_ms, double error_ms, u32 low, u32 high) {
        const double want =
            std::clamp(hold_ms + error_ms / CarryFrames, 1000.0 / high, 1000.0 / low);
        return std::clamp(static_cast<u32>(std::lround(1000.0 / want)), low, high);
    }

    Controller(u32 min_fps_, u32 max_fps_)
        : min_fps{min_fps_}, max_fps{max_fps_}, rate{static_cast<double>(max_fps_)} {}

    /// now_ms: when the present arrived (monotonic ms).
    Step Update(double now_ms) {
        const double hold = 1000.0 / rate;
        if (!started) {
            started = true;
            last_release = now_ms;
            current = max_fps;
            return {current, now_ms, hold};
        }
        if (now_ms < last_release) {
            // The previous present wasn't held to its release: start from this one.
            last_release = now_ms - hold;
        }
        const double work = now_ms - last_release;
        const double release = (std::max)(now_ms, last_release + hold);
        const double frame = release - last_release;
        if (frame > MaxFrameMs) {
            // Not a frame rate: forget the debt.
            dropped_ms += error_ms + frame - 1000.0 / current;
            error_ms = 0.0;
        } else {
            const double raw = error_ms + frame - 1000.0 / current;
            error_ms = std::clamp(raw, -MaxCarryMs, MaxCarryMs);
            dropped_ms += raw - error_ms;
            works[next++ % works.size()] = work;
            filled = (std::min<size_t>)(filled + 1, works.size());
        }
        if (filled > 0) {
            std::array<double, 32> sorted{};
            std::copy_n(works.begin(), filled, sorted.begin());
            const size_t k = (std::min)(filled - 1, static_cast<size_t>(Percentile * filled));
            std::nth_element(sorted.begin(), sorted.begin() + k, sorted.begin() + filled);
            const double wanted = std::clamp(1000.0 / (sorted[k] * Margin + MarginMs),
                                             static_cast<double>(min_fps),
                                             static_cast<double>(max_fps));
            rate = wanted < rate ? wanted : (std::min)(wanted, rate * RiseLimit);
        }
        const double next_hold = 1000.0 / rate;
        current = TargetFor(next_hold, error_ms, min_fps, max_fps);
        last_release = release;
        return {current, release, next_hold};
    }

    [[nodiscard]] double ErrorMs() const {
        return error_ms;
    }
    /// Real minus credited time left unpaid: loads (> MaxFrameMs) and what the clamp cut off.
    /// Positive: the game fell behind real time; negative: it ran ahead.
    [[nodiscard]] double DroppedMs() const {
        return dropped_ms;
    }
    [[nodiscard]] u32 Current() const {
        return current;
    }
    [[nodiscard]] double Rate() const {
        return rate;
    }

private:
    u32 min_fps;
    u32 max_fps;
    double rate;
    bool started{};
    u32 current{};
    double last_release{};
    std::array<double, 32> works{};
    size_t next{};
    size_t filled{};
    double error_ms{};
    double dropped_ms{};
};

} // namespace Service::Nx2FeDynamic
