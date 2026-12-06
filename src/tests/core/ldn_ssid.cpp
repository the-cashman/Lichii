// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <string>

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/ldn/ldn_types.h"

TEST_CASE("An SSID with no NUL is read no further than its field", "[core][ldn]") {
    // The SSID and then more text, as it can sit in a network info received from another
    // console.
    struct Received {
        Service::LDN::Ssid ssid;
        std::array<char, 8> after;
    };
    Received received{};
    received.ssid.length = static_cast<u8>(Service::LDN::SsidLengthMax);
    received.ssid.raw.fill('s');
    received.after = {'m', 'o', 'r', 'e', '\0'};
    CHECK(received.ssid.GetStringValue() == std::string(received.ssid.raw.size(), 's'));
}

TEST_CASE("An SSID ends at its NUL", "[core][ldn]") {
    const Service::LDN::Ssid ssid{"lichii"};
    CHECK(ssid.GetStringValue() == "lichii");
}
