// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <optional>

#include <catch2/catch_test_macros.hpp>

#include "lichii_cmd/emu_window/display_target.h"

using EmuWindow::DisplayTargetInRange;
using EmuWindow::ParseDisplayIndex;

TEST_CASE("A --display index targets only a connected display", "[lichii_cmd][display]") {
    CHECK(DisplayTargetInRange(0, 1));        // the only display
    CHECK(DisplayTargetInRange(0, 3));
    CHECK(DisplayTargetInRange(2, 3));        // last valid index
    CHECK_FALSE(DisplayTargetInRange(3, 3));  // one past the end falls back to primary
    CHECK_FALSE(DisplayTargetInRange(99, 3));
    CHECK_FALSE(DisplayTargetInRange(0, 0));  // no displays connected at all
    CHECK_FALSE(DisplayTargetInRange(-1, 3)); // option not given: caller skips placement
}

TEST_CASE("--display parses digits only", "[lichii_cmd][display]") {
    CHECK((ParseDisplayIndex("0") == std::optional<int>{0}));
    CHECK((ParseDisplayIndex("2") == std::optional<int>{2}));
    CHECK((ParseDisplayIndex("007") == std::optional<int>{7}));
    CHECK_FALSE(ParseDisplayIndex("").has_value());
    CHECK_FALSE(ParseDisplayIndex("abc").has_value());
    CHECK_FALSE(ParseDisplayIndex("1x").has_value());
    CHECK_FALSE(ParseDisplayIndex("-1").has_value());
    CHECK_FALSE(ParseDisplayIndex("+1").has_value());
    CHECK_FALSE(ParseDisplayIndex(" 1").has_value());
}

TEST_CASE("--display numeric values past any display count stay set", "[lichii_cmd][display]") {
    // 256 and 99999999999999999999 are numeric: they must not be treated as malformed, so
    // placement takes the primary-display fallback instead of being skipped.
    const auto a = ParseDisplayIndex("256");
    REQUIRE(a.has_value());
    CHECK_FALSE(DisplayTargetInRange(*a, 4));
    const auto b = ParseDisplayIndex("99999999999999999999");
    REQUIRE(b.has_value());
    CHECK((*b >= 0));
    CHECK_FALSE(DisplayTargetInRange(*b, 4));
}
