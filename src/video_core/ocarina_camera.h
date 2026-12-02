// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <span>

#include "common/common_types.h"

namespace VideoCommon {

// The last field used is the previous view-projection matrix at 0x180, ending at 0x1c0.
inline constexpr size_t OcarinaCameraBytes = 0x1c0;
using OcarinaCameraBuffer = std::array<f32, OcarinaCameraBytes / sizeof(f32)>;

enum class OcarinaCameraIssue { None, ShortBuffer, Extent, Projection };

struct OcarinaCamera {
    OcarinaCameraIssue issue{OcarinaCameraIssue::ShortBuffer};
    u32 width{}, height{};
    std::array<f32, 16> current{}, previous{};
};

inline OcarinaCamera DecodeOcarinaCamera(std::span<const f32> values, u32 target_width,
                                        u32 target_height, bool allow_padding) {
    OcarinaCamera camera;
    if (values.size_bytes() < OcarinaCameraBytes) {
        return camera;
    }
    const f32 width = values[0x120 / sizeof(f32)];
    const f32 height = values[0x124 / sizeof(f32)];
    camera.issue = OcarinaCameraIssue::Extent;
    if (!std::isfinite(width) || !std::isfinite(height) || width < 640.0f || height < 360.0f ||
        static_cast<f64>(width) > target_width || static_cast<f64>(height) > target_height) {
        return camera;
    }
    camera.width = static_cast<u32>(width);
    camera.height = static_cast<u32>(height);
    // DLSS Balanced draws 2276x1280 into 2288x1280 (QuincyForbes' f7d0938b5b).
    // Only DLSS accepts that padding, with the existing limit of 15 pixels per dimension.
    if (static_cast<f32>(camera.width) != width || static_cast<f32>(camera.height) != height ||
        target_width - camera.width >= 16 || target_height - camera.height >= 16 ||
        (!allow_padding && (camera.width != target_width || camera.height != target_height))) {
        return camera;
    }
    camera.issue = OcarinaCameraIssue::Projection;
    if (values[0xa8 / sizeof(f32)] != -1.0f || values[0xac / sizeof(f32)] != 0.0f) {
        return camera;
    }
    std::copy_n(values.begin() + 0x30 / sizeof(f32), 16, camera.current.begin());
    std::copy_n(values.begin() + 0x180 / sizeof(f32), 16, camera.previous.begin());
    camera.issue = OcarinaCameraIssue::None;
    return camera;
}

/// Reproject the current frame's clip space into the previous camera's clip space. Row-major, as the
/// motion shader reads it; empty when the current matrix has no inverse.
inline std::optional<std::array<f32, 16>> OcarinaClipToPreviousClip(
    const std::array<f32, 16>& current, const std::array<f32, 16>& previous) {
    std::array<std::array<f64, 8>, 4> rows{};
    for (size_t i = 0; i < 4; ++i) {
        std::copy_n(current.begin() + i * 4, 4, rows[i].begin());
        rows[i][i + 4] = 1.0;
    }
    for (size_t col = 0; col < 4; ++col) {
        const auto pivot = std::max_element(rows.begin() + col, rows.end(),
            [col](const auto& a, const auto& b) { return std::abs(a[col]) < std::abs(b[col]); });
        std::swap(rows[col], *pivot);
        const f64 divisor = rows[col][col];
        if (!std::isfinite(divisor) || std::abs(divisor) < 1e-10) {
            return std::nullopt;
        }
        for (f64& value : rows[col]) {
            value /= divisor;
        }
        for (size_t row = 0; row < 4; ++row) {
            if (row == col) {
                continue;
            }
            const f64 scale = rows[row][col];
            for (size_t i = 0; i < 8; ++i) {
                rows[row][i] -= scale * rows[col][i];
            }
        }
    }
    std::array<f32, 16> result{};
    for (size_t row = 0; row < 4; ++row) {
        for (size_t col = 0; col < 4; ++col) {
            f64 value{};
            for (size_t i = 0; i < 4; ++i) {
                value += previous[row * 4 + i] * rows[i][col + 4];
            }
            result[row * 4 + col] = static_cast<f32>(value);
        }
    }
    if (!std::ranges::all_of(result, [](f32 value) { return std::isfinite(value); })) {
        return std::nullopt;
    }
    return result;
}

/// How far a reprojection moves the frame, as the largest NDC displacement it gives the far plane
/// over the frame's corners. Ordinary motion leaves this well inside the screen however fast the
/// camera turns; a cut throws the far plane across it or puts a corner behind the camera.
inline f32 OcarinaReprojectionReach(const std::array<f32, 16>& motion) {
    f32 reach = 0.0f;
    for (const f32 x : {-1.0f, 1.0f}) {
        for (const f32 y : {-1.0f, 1.0f}) {
            // The captured path keeps [-1, 1] clip depth, where 1 is the far plane.
            const f32 w = motion[12] * x + motion[13] * y + motion[14] + motion[15];
            if (!(w > 1e-6f)) {
                return std::numeric_limits<f32>::infinity();
            }
            const f32 ndc_x = (motion[0] * x + motion[1] * y + motion[2] + motion[3]) / w;
            const f32 ndc_y = (motion[4] * x + motion[5] * y + motion[6] + motion[7]) / w;
            reach = (std::max)(reach,
                               (std::max)(std::abs(ndc_x - x), std::abs(ndc_y - y)));
        }
    }
    return reach;
}

/// Half the screen. A cut puts a corner of the far plane behind the camera or throws it off the
/// frame, while a turn stays inside this even at a few frames per second.
inline constexpr f32 OcarinaCutReach = 1.0f;

/// The temporal upscalers keep their history across camera motion, because the motion pass supplies
/// the vectors for it; only a break in the frame sequence, or a frame the history cannot be warped
/// into, invalidates that history. Comparing the two cameras element by element cannot tell the two
/// apart: an absolute tolerance resets on every frame once an element reaches the hundreds, and a
/// relative one resets on any rotation, because the rotation terms are the small ones.
inline bool OcarinaHistoryReset(std::optional<u64> last_frame, u64 frame,
                                const std::optional<std::array<f32, 16>>& recorded_motion) {
    if (!last_frame || frame != *last_frame + 1 || !recorded_motion) {
        return true;
    }
    return OcarinaReprojectionReach(*recorded_motion) > OcarinaCutReach;
}

/// History is stale after a stall, but a machine that is merely slow has to keep accumulating, so
/// this limit sits well above a plausible frame time rather than at one.
inline constexpr f32 OcarinaHistoryStallMs = 1000.0f;

/// The FSR jitter for a phase (from 1) as a Halton (2, 3) offset in render pixels, applied to the
/// scene's viewport. AMD's own drivers (PAL) clip each viewport to an integer scissor that drops
/// the fraction of its right and bottom edges, so a negative offset loses the last column and row
/// of every jittered draw there; on those drivers the offsets stay in [0, 1) instead of
/// [-0.5, 0.5).
inline std::array<f32, 2> OcarinaJitter(u32 index, bool truncated_viewport_edges) {
    const auto halton = [](u32 value, u32 base) {
        f32 fraction = 1.0f;
        f32 result = 0.0f;
        while (value > 0) {
            fraction /= static_cast<f32>(base);
            result += fraction * static_cast<f32>(value % base);
            value /= base;
        }
        return result;
    };
    const f32 center = truncated_viewport_edges ? 0.0f : 0.5f;
    return {halton(index, 2) - center, halton(index, 3) - center};
}

} // namespace VideoCommon
