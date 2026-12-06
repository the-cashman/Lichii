// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <string_view>

#include <catch2/catch_test_macros.hpp>

#include "common/string_util.h"

namespace {
const std::string ReplacementUTF8 = "\xEF\xBF\xBD";
const std::u16string ReplacementUTF16{char16_t{0xFFFD}};

std::u16string Units(std::initializer_list<char16_t> units) {
    return std::u16string{units};
}
} // namespace

TEST_CASE("Well-formed UTF-8 is told from malformed at every boundary", "[common][string_util]") {
    // The first and last code point of each length and of each narrowed second byte.
    using namespace std::string_view_literals;
    constexpr std::array<std::string_view, 13> valid{
        "",
        "a",
        "\x7F",
        "\xC2\x80",
        "\xDF\xBF",
        "\xE0\xA0\x80",     // U+0800, the first three-byte code point
        "\xED\x9F\xBF",     // U+D7FF, just below the surrogates
        "\xEE\x80\x80",     // U+E000, just above them
        "\xEF\xBF\xBF",     // U+FFFF
        "\xF0\x90\x80\x80", // U+10000, the first four-byte code point
        "\xF4\x8F\xBF\xBF", // U+10FFFF, the last code point
        "a\xC3\xA9"
        "b",
        "a\0b"sv, // an embedded U+0000
    };
    for (std::size_t index = 0; index < valid.size(); ++index) {
        INFO("valid #" << index);
        CHECK(Common::IsValidUTF8(valid[index]));
    }
    constexpr std::array<std::string_view, 19> invalid{
        "\x80", // a continuation byte alone
        "\xBF",
        "\xC0\x80", // overlong two-byte forms
        "\xC1\xBF",
        "\xC2",     // cut short
        "\xC2\x7F", // a second byte that is not a continuation byte
        "\xC2\xC0",
        "\xE0\x9F\xBF",     // overlong three-byte form
        "\xED\xA0\x80",     // U+D800, an encoded surrogate
        "\xED\xBF\xBF",     // U+DFFF
        "\xE4\xB8",         // cut short
        "\xE1\x80\xC0",     // a third byte that is not a continuation byte
        "\xF0\x8F\xBF\xBF", // overlong four-byte form
        "\xF4\x90\x80\x80", // U+110000, past the last code point
        "\xF5\x80\x80\x80", // a lead byte past F4
        "\xF0\x90\x80",     // cut short
        "\xFF",
        "a\xE4\xB8", // valid text, then a sequence cut short at the end
        "\xE4\xB8"
        "a", // a sequence cut short by valid text
    };
    for (std::size_t index = 0; index < invalid.size(); ++index) {
        INFO("invalid #" << index);
        CHECK_FALSE(Common::IsValidUTF8(invalid[index]));
    }
}

TEST_CASE("Well-formed UTF-16 needs every surrogate in a pair", "[common][string_util]") {
    for (const auto& text : {Units({}), Units({u'a'}), Units({0xD7FF}), Units({0xE000}),
                             Units({0xFFFF}), Units({0xD800, 0xDC00}), Units({0xDBFF, 0xDFFF}),
                             Units({u'a', 0xD83D, 0xDE00, u'b'}), Units({u'a', 0x0000, u'b'})}) {
        CHECK(Common::IsValidUTF16(text));
    }
    // A lone surrogate at the start, the middle and the end, and pairs in the wrong order.
    for (const auto& text :
         {Units({0xD800}), Units({0xDBFF}), Units({0xDC00}), Units({0xDFFF}), Units({0xD800, u'a'}),
          Units({u'a', 0xD800}), Units({u'a', 0xDC00, u'b'}), Units({0xDC00, 0xD800}),
          Units({0xD800, 0xD800, 0xDC00}), Units({0xD800, 0xDC00, 0xDC00})}) {
        CHECK_FALSE(Common::IsValidUTF16(text));
    }
}

TEST_CASE("UTF-8 and UTF-16 text converts both ways", "[common][string_util]") {
    const std::u16string text = Units({u'a', 0x00E9, 0x4E2D, 0xD83D, 0xDE00});
    const std::string utf8 = "a\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x98\x80";
    CHECK(Common::UTF16ToUTF8(text) == utf8);
    CHECK(Common::UTF8ToUTF16(utf8) == text);
    CHECK(Common::UTF16ToUTF8(Units({0xDBFF, 0xDFFF})) == "\xF4\x8F\xBF\xBF");
    CHECK(Common::UTF8ToUTF16("\xF4\x8F\xBF\xBF") == Units({0xDBFF, 0xDFFF}));
    CHECK(Common::UTF16ToUTF8(u"").empty());
    CHECK(Common::UTF8ToUTF16("").empty());
}

TEST_CASE("Valid text at the edges converts exactly on every library", "[common][string_util]") {
    // A byte order mark is text like any other: neither consumed nor generated.
    CHECK(Common::UTF8ToUTF16("\xEF\xBB\xBF"
                              "a") == Units({0xFEFF, u'a'}));
    CHECK(Common::UTF16ToUTF8(Units({0xFEFF, u'a'})) == "\xEF\xBB\xBF"
                                                        "a");
    CHECK(Common::UTF8ToUTF16("a") == Units({u'a'}));
    CHECK(Common::UTF16ToUTF8(Units({u'a'})) == "a");
    // An embedded U+0000 does not end the text.
    const std::string nul_utf8("a\0b", 3);
    CHECK(Common::UTF8ToUTF16(nul_utf8) == Units({u'a', 0x0000, u'b'}));
    CHECK(Common::UTF16ToUTF8(Units({u'a', 0x0000, u'b'})) == nul_utf8);
    // U+FFFF, a noncharacter, is still a valid code point.
    CHECK(Common::UTF8ToUTF16("\xEF\xBF\xBF") == Units({0xFFFF}));
    CHECK(Common::UTF16ToUTF8(Units({0xFFFF})) == "\xEF\xBF\xBF");
}

TEST_CASE("Malformed text converts to exactly one replacement character", "[common][string_util]") {
    // The same on every standard library: the input is checked before the library sees it.
    for (const std::string_view text :
         {std::string_view{"a\xFF"}, std::string_view{"\xED\xA0\x80"},
          std::string_view{"a\xE4\xB8"}, std::string_view{"\xC0\x80"}}) {
        std::u16string result;
        CHECK_NOTHROW(result = Common::UTF8ToUTF16(text));
        CHECK(result == ReplacementUTF16);
    }
    for (const auto& text : {Units({0xD800, u'a'}), Units({u'a', 0xDC00}), Units({u'a', 0xD800}),
                             Units({0xDC00, 0xD800})}) {
        std::string result;
        CHECK_NOTHROW(result = Common::UTF16ToUTF8(text));
        CHECK(result == ReplacementUTF8);
    }
}
