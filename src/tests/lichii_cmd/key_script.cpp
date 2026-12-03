// SPDX-License-Identifier: GPL-3.0-or-later

#include <climits>
#include <optional>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "lichii_cmd/key_script.h"

using KeyScript::ParseKeyCode;

TEST_CASE("Key codes parse only as whole, valid numbers", "[lichii_cmd][key_script]") {
    CHECK(ParseKeyCode("65") == 65);
    CHECK(ParseKeyCode("-65") == -65);
    CHECK(ParseKeyCode(" 66\r\n") == 66);
    CHECK(ParseKeyCode("1073741906") == 1073741906); // an SDL keycode past the character range
    CHECK(ParseKeyCode(std::to_string(INT_MAX)) == INT_MAX);
    CHECK(ParseKeyCode(std::to_string(-INT_MAX)) == -INT_MAX);

    CHECK_FALSE(ParseKeyCode(""));
    CHECK_FALSE(ParseKeyCode("0"));
    CHECK_FALSE(ParseKeyCode("65x"));
    CHECK_FALSE(ParseKeyCode("x65"));
    CHECK_FALSE(ParseKeyCode("6 5"));
    CHECK_FALSE(ParseKeyCode("+"));
    CHECK_FALSE(ParseKeyCode(std::to_string(INT_MIN))); // its negation does not fit an int
    CHECK_FALSE(ParseKeyCode(std::to_string(static_cast<long long>(INT_MAX) + 1)));
    CHECK_FALSE(ParseKeyCode("99999999999999999999999"));
}

TEST_CASE("A key script skips malformed items and keeps the rest", "[lichii_cmd][key_script]") {
    const auto script = KeyScript::Parse("1.5:65,junk,2:-65x,f30:66,f0:67,g2:68,g-1:69,3:,g:70,4:-66");
    CHECK(script.malformed == 6);
    REQUIRE(script.startup.size() == 3);
    CHECK(script.startup[0].seconds == 1.5);
    CHECK(script.startup[0].code == 65);
    CHECK(script.startup[1].frame == 30);
    CHECK(script.startup[1].code == 66);
    CHECK(script.startup[2].seconds == 4.0);
    CHECK(script.startup[2].code == -66);
    REQUIRE(script.go.size() == 1);
    CHECK(script.go[0].seconds == 2.0);
    CHECK(script.go[0].code == 68);
}

TEST_CASE("Go events wait for GO without holding back start-up events", "[lichii_cmd][key_script]") {
    // A go event comes first in the script; the start-up keys after it must still run on time,
    // as they may be what gets the game to the point where the driver creates GO.
    const auto script = KeyScript::Parse("g1:80,0.5:65,1:-65,f10:66,g2:-80");
    KeyScript::Player player;
    std::vector<int> pressed;
    const auto record = [&](int code) { pressed.push_back(code); };

    player.Run(script, 0.6, 1, std::nullopt, record);
    CHECK(pressed == std::vector<int>{65});
    player.Run(script, 1.2, 12, std::nullopt, record);
    CHECK(pressed == std::vector<int>{65, -65, 66});
    CHECK_FALSE(player.Done(script));

    player.Run(script, 5.0, 100, 0.5, record); // GO appeared 0.5 s ago
    CHECK(pressed == std::vector<int>{65, -65, 66});
    player.Run(script, 6.0, 120, 1.5, record);
    CHECK(pressed == std::vector<int>{65, -65, 66, 80});
    player.Run(script, 6.6, 130, 2.1, record);
    CHECK(pressed == std::vector<int>{65, -65, 66, 80, -80});
    CHECK(player.Done(script));
}

TEST_CASE("The key pipe decodes keys split across reads and skips bad ones",
          "[lichii_cmd][key_script]") {
    KeyScript::PipeDecoder pipe;
    std::vector<int> keys;
    const auto record = [&](int code) { keys.push_back(code); };

    pipe.Feed("65,-6", record);
    CHECK(keys == std::vector<int>{65});
    pipe.Feed("5,abc,66", record); // "-65" completed by the second read
    CHECK(keys == std::vector<int>{65, -65});
    CHECK(pipe.Malformed() == 1);
    pipe.Feed(",,-2147483648,67,\r\n", record);
    CHECK(keys == std::vector<int>{65, -65, 66, 67});
    CHECK(pipe.Malformed() == 2);
}

TEST_CASE("The key pipe reads keys on successive lines with the line ending split across reads",
          "[lichii_cmd][key_script]") {
    KeyScript::PipeDecoder pipe;
    std::vector<int> keys;
    const auto record = [&](int code) { keys.push_back(code); };

    pipe.Feed("65,\r", record);
    pipe.Feed("\n-65,\r\n", record);
    pipe.Feed("66,\n", record);
    pipe.Feed("-66,", record);
    CHECK(keys == std::vector<int>{65, -65, 66, -66});
    CHECK(pipe.Malformed() == 0);
}
