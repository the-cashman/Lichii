// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/settings.h"
#include "common/settings_input.h"
#include "lichii/configuration/vibration_strengths.h"

namespace {

using Players = std::array<Settings::PlayerInput, 10>;
using PlayersSetting = Settings::InputSetting<Players>;

void Fill(Players& players, int strength) {
    for (auto& player : players) {
        player.vibration_enabled = true;
        player.vibration_strength = strength;
    }
}

/// The players setting as a game's config load leaves it: global and game copies alike, pointing
/// at the game's.
PlayersSetting GameRunning() {
    PlayersSetting setting;
    Fill(setting.GetValue(true), 100);
    setting.SetGlobal(false);
    Fill(setting.GetValue(), 100);
    return setting;
}

} // Anonymous namespace

TEST_CASE("A touched slider is written to the global players while a game runs (#2894)",
          "[lichii][vibration_strengths]") {
    PlayersSetting setting = GameRunning();
    const std::vector<int> sliders{90, 100};
    bool touched[] = {true, false};
    ConfigurationShared::ApplyVibrationSliders(setting, sliders, touched);
    CHECK(setting.GetValue(true)[0].vibration_strength == 90);
    CHECK(setting.GetValue()[0].vibration_strength == 100); // the game's copy is not the target
    CHECK_FALSE(touched[0]);
    // The global config save points the setting back at the global players, and writes them.
    setting.SetGlobal(true);
    CHECK(setting.GetValue()[0].vibration_strength == 90);
}

TEST_CASE("A touched slider back at its loaded value is still written",
          "[lichii][vibration_strengths]") {
    // No game: the Vibration dialog set 40 (into the global players, the setting's selection),
    // its value was copied into the slider, then the slider was dragged back to 100.
    PlayersSetting setting;
    Fill(setting.GetValue(), 100);
    setting.GetValue()[0].vibration_strength = 40;
    const std::vector<int> sliders{100};
    bool touched[] = {true};
    ConfigurationShared::ApplyVibrationSliders(setting, sliders, touched);
    CHECK(setting.GetValue()[0].vibration_strength == 100);
    CHECK(setting.GetValue()[0].vibration_enabled);
}

TEST_CASE("An untouched slider leaves its player as it is", "[lichii][vibration_strengths]") {
    PlayersSetting setting = GameRunning();
    setting.GetValue(true)[1].vibration_strength = 60; // the global players differ from the shown copy
    const std::vector<int> sliders{100, 100};
    bool touched[] = {false, false};
    ConfigurationShared::ApplyVibrationSliders(setting, sliders, touched);
    CHECK(setting.GetValue(true)[1].vibration_strength == 60);
    CHECK(setting.GetValue(true)[0].vibration_strength == 100);
}

TEST_CASE("A slider moved to 0 turns vibration off and keeps the strength",
          "[lichii][vibration_strengths]") {
    PlayersSetting setting;
    Fill(setting.GetValue(), 70);
    const std::vector<int> sliders{0};
    bool touched[] = {true};
    ConfigurationShared::ApplyVibrationSliders(setting, sliders, touched);
    CHECK_FALSE(setting.GetValue()[0].vibration_enabled);
    CHECK(setting.GetValue()[0].vibration_strength == 70);
    CHECK(ConfigurationShared::VibrationSliderValue(setting.GetValue()[0]) == 0);
}

TEST_CASE("Applying twice writes a slider once", "[lichii][vibration_strengths]") {
    PlayersSetting setting;
    Fill(setting.GetValue(), 100);
    std::vector<int> sliders{50};
    bool touched[] = {true};
    ConfigurationShared::ApplyVibrationSliders(setting, sliders, touched);
    setting.GetValue()[0].vibration_strength = 30; // changed elsewhere after the first apply
    ConfigurationShared::ApplyVibrationSliders(setting, sliders, touched);
    CHECK(setting.GetValue()[0].vibration_strength == 30);
}

TEST_CASE("Lists of different lengths stop at the shortest", "[lichii][vibration_strengths]") {
    PlayersSetting setting;
    Fill(setting.GetValue(), 100);
    const std::vector<int> sliders{50, 60};
    bool touched[] = {true};
    ConfigurationShared::ApplyVibrationSliders(setting, sliders, touched);
    CHECK(setting.GetValue()[0].vibration_strength == 50);
    CHECK(setting.GetValue()[1].vibration_strength == 100);
    ConfigurationShared::ApplyVibrationSliders(setting, std::span<const int>{},
                                               std::span<bool>{});
    CHECK(setting.GetValue()[0].vibration_strength == 50);
}
