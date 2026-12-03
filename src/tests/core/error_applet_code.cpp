// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/frontend/applets/error.h"

TEST_CASE("Error applet preserves both words of an explicit guest error code", "[applets]") {
    constexpr auto code = Core::Frontend::ErrorCode::FromU64(0x0000020100000A3A);
    CHECK(code.category == 2618);
    CHECK(code.number == 513);
    CHECK_FALSE(code.result.has_value());
}

TEST_CASE("Error applet retains the raw value of a guest Result", "[applets]") {
    constexpr Result result{0x00147431};
    constexpr auto code = Core::Frontend::ErrorCode::FromResult(result);
    CHECK(code.category == 2049);
    CHECK(code.number == 2618);
    REQUIRE(code.result.has_value());
    CHECK(code.result->raw == result.raw);
}
