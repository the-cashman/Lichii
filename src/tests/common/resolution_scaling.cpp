// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include "common/settings.h"

TEST_CASE("Splatoon 2 and 3 use native resolution without changing preferences",
          "[resolution_scaling]") {
    using Settings::ResolutionSetup;
    const auto program_id = GENERATE(0x01003BC0000A0000ULL, 0x0100F8F0000A2000ULL,
                                     0x01003C700009C000ULL, 0x0100C2500FC20000ULL);
    const bool use_global = GENERATE(false, true);
    CAPTURE(program_id, use_global);

    const auto settings = std::make_unique<Settings::Values>();
    auto& setup = settings->resolution_setup;
    const auto& info = settings->resolution_info;
    setup.SetValue(ResolutionSetup::Res2X);
    setup.SetGlobal(false);
    setup.SetValue(ResolutionSetup::Res3_2X);
    setup.SetGlobal(use_global);

    settings->UpdateRescalingInfo(program_id);
    CHECK(info.ScaleUp(100U) == 100);
    CHECK_FALSE(info.active);
    CHECK(setup.UsingGlobal() == use_global);
    CHECK(setup.GetValue(true) == ResolutionSetup::Res2X);
    setup.SetGlobal(false);
    CHECK(setup.GetValue() == ResolutionSetup::Res3_2X);
    setup.SetGlobal(use_global);

    settings->UpdateRescalingInfo(0);
    CHECK(info.active);
    CHECK(info.ScaleUp(100U) == (use_global ? 200 : 150));

    settings->UpdateRescalingInfo(0x0400380020056000ULL);
    CHECK(info.ScaleUp(100U) == (use_global ? 200 : 150));
    settings->UpdateRescalingInfo(0x0100152000022000ULL);
    CHECK(info.ScaleUp(100U) == (use_global ? 200 : 150));
}
