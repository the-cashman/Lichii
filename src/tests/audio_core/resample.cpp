// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <catch2/catch_test_macros.hpp>
#include "audio_core/renderer/command/resample/resample.h"

TEST_CASE("Medium-quality audio resampling selects the filter for the ratio", "[audio]") {
    constexpr std::array<s16, 4> impulse{0, 16384, 0, 0};
    constexpr std::array ratios{1.0f, 1.25f, 1.3f};
    constexpr std::array<s32, 3> first_samples{16319, 13143, 9713};

    for (std::size_t i = 0; i < ratios.size(); ++i) {
        CAPTURE(ratios[i]);
        Common::FixedPoint<49, 15> fraction{};
        std::array<s32, 1> output{};
        AudioCore::Renderer::Resample(output, impulse, ratios[i], fraction, output.size(),
                                      AudioCore::SrcQuality::Medium);
        CHECK(output.front() == first_samples[i]);
    }
}
