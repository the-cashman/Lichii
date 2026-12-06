// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <climits>
#include <optional>
#include <string_view>

namespace EmuWindow {

// Whether a --display <index> launch option names a connected display. When it does, that
// display is the target; when it does not, the caller falls back to the primary display and
// logs the fallback. A negative index means the option was not given, and the caller skips
// window placement entirely.
inline bool DisplayTargetInRange(int requested, int display_count) {
    return requested >= 0 && requested < display_count;
}

// Parses the value of --display. Digits only: anything else (empty, signed, text) is malformed
// and gives nullopt, so the option stays unset. A numeric value of any size is a valid index;
// one too large for an int saturates, so it later names no connected display and takes the
// primary-display fallback like any other out-of-range index.
inline std::optional<int> ParseDisplayIndex(std::string_view text) {
    if (text.empty()) {
        return std::nullopt;
    }
    long long value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return std::nullopt;
        }
        value = value * 10 + (c - '0');
        if (value > INT_MAX) {
            value = INT_MAX;
        }
    }
    return static_cast<int>(value);
}

} // namespace EmuWindow
