// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <span>

namespace ConfigurationShared {

/// What a player's vibration slider on the Controls page shows: its strength, or 0 when off.
template <typename Player>
[[nodiscard]] int VibrationSliderValue(const Player& player) noexcept {
    return player.vibration_enabled ? player.vibration_strength : 0;
}

/// Writes the Controls page's vibration sliders (0 is off) into the global players of `players`
/// (Settings::values.players), as ConfigureInput::ApplyConfiguration writes the rest of the page.
/// While a game runs, the setting points at the game's copy, which the global config saved
/// afterwards never writes (#2894).
///
/// Only the sliders in `touched` are written: one the player moved, or one the Vibration dialog's
/// changes were copied into. Turning a player off keeps the strength it had. The touched flags are
/// cleared once written.
template <typename PlayersSetting>
void ApplyVibrationSliders(PlayersSetting& players, std::span<const int> sliders,
                           std::span<bool> touched) {
    auto& global = players.GetValue(true);
    const std::size_t count = (std::min)({std::size(global), sliders.size(), touched.size()});
    for (std::size_t i = 0; i < count; ++i) {
        if (!touched[i]) {
            continue;
        }
        touched[i] = false;
        global[i].vibration_enabled = sliders[i] > 0;
        if (sliders[i] > 0) {
            global[i].vibration_strength = sliders[i];
        }
    }
}

} // namespace ConfigurationShared
