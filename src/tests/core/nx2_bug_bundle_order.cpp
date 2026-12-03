// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/debugger/nx2_bug_bundle_order.h"

namespace {
using Core::Nx2Debug::BUNDLE_NO_PASS;
using Core::Nx2Debug::PresentFirstOrder;

std::vector<u32> Order(std::vector<u32> passes) {
    return PresentFirstOrder(passes);
}
} // Anonymous namespace

TEST_CASE("Bug bundle sampled order puts the nearest pass first", "[bug_bundle_order]") {
    CHECK(Order({1, 2, 3}) == std::vector<u32>{2, 1, 0});
    CHECK(Order({}) == std::vector<u32>{});
    CHECK(Order({4}) == std::vector<u32>{0});
    CHECK(Order({0, 0, 0}) == std::vector<u32>{0, 1, 2});
}

TEST_CASE("Bug bundle sampled order gives every pass a sample before a second", "[bug_bundle_order]") {
    CHECK(Order({5, 5, 1, 5}) == std::vector<u32>{0, 2, 1, 3});
    CHECK(Order({10, 10, 10, 3, 3, 8}) == std::vector<u32>{0, 5, 3, 1, 4, 2});
}

TEST_CASE("Bug bundle sampled order takes a compute dispatch's textures first",
          "[bug_bundle_order]") {
    CHECK(Order({7, BUNDLE_NO_PASS, 7}) == std::vector<u32>{1, 0, 2});
    CHECK(Order({BUNDLE_NO_PASS, BUNDLE_NO_PASS}) == std::vector<u32>{0, 1});
}
