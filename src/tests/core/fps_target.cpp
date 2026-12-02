// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstring>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/loader/fps_target.h"

namespace {
using Loader::FpsTarget::Target;

constexpr u64 TextOffset = 0x1000;
constexpr u64 TextSize = 0xF00;
constexpr u64 DataOffset = 0x4000;
constexpr u64 Global = 0x8000;
constexpr u32 Field = 0x1DC;

u32 Adrp(u32 reg, u64 pc, u64 target) {
    const s64 pages =
        (static_cast<s64>(target & ~u64{0xFFF}) - static_cast<s64>(pc & ~u64{0xFFF})) / 0x1000;
    return 0x90000000 | ((static_cast<u32>(pages) & 3) << 29) |
           (((static_cast<u32>(pages) >> 2) & 0x7FFFF) << 5) | reg;
}

u32 AddImm(u32 rd, u32 rn, u32 imm) {
    return 0x91000000 | ((imm & 0xFFF) << 10) | (rn << 5) | rd;
}

u32 LdrX(u32 rt, u32 rn, u32 offset) {
    return 0xF9400000 | (((offset / 8) & 0xFFF) << 10) | (rn << 5) | rt;
}

u32 LdrS(u32 rt, u32 rn, u32 offset) {
    return 0xBD400000 | (((offset / 4) & 0xFFF) << 10) | (rn << 5) | rt;
}

u32 Scvtf(u32 rd, u32 rn) {
    return 0x5E21D800 | (rn << 5) | rd;
}

u32 Fdiv(u32 rd, u32 rn, u32 rm) {
    return 0x1E201800 | (rm << 16) | (rn << 5) | rd;
}

u32 FmovSw(u32 rd, u32 rn) {
    return 0x1E270000 | (rn << 5) | rd;
}

u32 Movz(u32 rd, u32 imm, u32 shift) {
    return 0x52800000 | ((shift / 16) << 21) | ((imm & 0xFFFF) << 5) | rd;
}

u32 StrW(u32 rt, u32 rn, u32 offset) {
    return 0xB9000000 | (((offset / 4) & 0xFFF) << 10) | (rn << 5) | rt;
}

class Image {
public:
    Image() : bytes(0x10000, 0) {}

    void Word(u64 offset, u32 value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    }

    void DoubleWord(u64 offset, u64 value) {
        std::memcpy(bytes.data() + offset, &value, sizeof(value));
    }

    u64 Put(u32 value) {
        const u64 at = pc;
        Word(at, value);
        pc += sizeof(u32);
        return at;
    }

    void Gap(u32 words = 2) {
        pc += words * sizeof(u32);
    }

    /// `between` (if not 0) goes between the field's load and its conversion, `after` between the
    /// conversion and the division.
    void Reader(u64 global = Global, u32 field = Field, u32 constant = 0x4270, u32 between = 0,
                u32 after = 0) {
        Put(Adrp(1, pc, global));
        Put(AddImm(1, 1, static_cast<u32>(global & 0xFFF)));
        Put(LdrX(0, 1, 0));
        Put(Movz(4, constant, 16));
        Put(FmovSw(1, 4));
        Put(LdrS(2, 0, field));
        if (between != 0) {
            Put(between);
        }
        Put(Scvtf(3, 2));
        if (after != 0) {
            Put(after);
        }
        Put(Fdiv(3, 1, 3));
    }

    void Store(u32 value, u64 global = Global, u32 field = Field) {
        Put(Adrp(1, pc, global));
        Put(AddImm(1, 1, static_cast<u32>(global & 0xFFF)));
        Put(LdrX(0, 1, 0));
        Put(Movz(5, value, 0));
        Put(StrW(5, 0, field));
    }

    void GotReader(u64 global, u64 got_page, u32 slot, u32 field = Field) {
        Put(Adrp(1, pc, got_page));
        Put(LdrX(1, 1, slot * 8));
        Put(LdrX(0, 1, 0));
        Put(Movz(4, 0x4270, 16));
        Put(FmovSw(1, 4));
        Put(LdrS(2, 0, field));
        Put(Scvtf(3, 2));
        Put(Fdiv(3, 1, 3));
        DoubleWord(got_page + slot * 8, global);
    }

    [[nodiscard]] std::optional<Target> Find() const {
        return Loader::FpsTarget::Find(bytes, TextOffset, TextSize, DataOffset);
    }

    std::vector<u8> bytes;
    u64 pc = TextOffset;
};
} // namespace

TEST_CASE("FPS target finds the target frame rate field", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader();
        image.Gap();
    }
    image.Store(30);

    const auto found = image.Find();
    REQUIRE(found);
    CHECK(found->global_offset == Global);
    CHECK(found->field_offset == Field);
    CHECK(found->readers == 8);
    CHECK(found->stores_of_thirty == 1);
}

TEST_CASE("FPS target needs eight readers", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 7; ++i) {
        image.Reader();
        image.Gap();
    }
    image.Store(30);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target needs a store of 30", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader();
        image.Gap();
    }
    image.Store(60);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target ignores a store to another field", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader();
        image.Gap();
    }
    image.Store(30, Global, Field + 4);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target ignores another constant", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader(Global, Field, 0x41F0); // 30.0f
        image.Gap();
    }
    image.Store(30);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target ignores a global outside the data segment", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader(0x2000);
        image.Gap();
    }
    image.Store(30, 0x2000);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target refuses two qualifying fields", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader(Global, Field);
        image.Gap();
    }
    image.Store(30, Global, Field);
    for (int i = 0; i < 8; ++i) {
        image.Reader(Global, Field + 4);
        image.Gap();
    }
    image.Store(30, Global, Field + 4);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target follows a global through its GOT slot", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.GotReader(Global, 0x6000, 0);
        image.Gap();
    }
    image.Store(30);
    const auto found = image.Find();
    REQUIRE(found);
    CHECK(found->global_offset == Global);
    CHECK(found->field_offset == Field);
}

TEST_CASE("FPS target ignores a GOT slot address that wraps around", "[core][fps_target]") {
    // adrp to the page below 0 and slot 0x1ff: the slot's address is 2^64 - 8, and adding the
    // slot's size wrapped to 0, inside the image.
    using Loader::FpsTarget::detail::Fits;
    CHECK_FALSE(Fits(~u64{7}, sizeof(u64), 0x10000));
    CHECK(Fits(0xFFF8, sizeof(u64), 0x10000));
    CHECK_FALSE(Fits(0xFFF9, sizeof(u64), 0x10000));
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Put(Adrp(1, image.pc, ~u64{0xFFF}));
        image.Put(LdrX(1, 1, 0x1FF * 8));
        image.Put(LdrX(0, 1, 0));
        image.Put(Movz(4, 0x4270, 16));
        image.Put(FmovSw(1, 4));
        image.Put(LdrS(2, 0, Field));
        image.Put(Scvtf(3, 2));
        image.Put(Fdiv(3, 1, 3));
        image.Gap();
    }
    image.Store(30);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target: a general register write doesn't hide the dividend", "[core][fps_target]") {
    // mov w1, #0 between the dividend's fmov s1, w4 and the fdiv: s1 still holds 60.0f.
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader(Global, Field, 0x4270, Movz(1, 0, 0));
        image.Gap();
    }
    image.Store(30);
    const auto found = image.Find();
    REQUIRE(found);
    CHECK(found->readers == 8);
}

TEST_CASE("FPS target: a dividend replaced by an FP write is not 60", "[core][fps_target]") {
    // fadd s1, s1, s1 between the fmov and the fdiv: the dividend is 120.0f.
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader(Global, Field, 0x4270, 0x1E212821);
        image.Gap();
    }
    image.Store(30);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target: register writes by instruction class", "[core][fps_target]") {
    using Loader::FpsTarget::detail::WritesFloat;
    using Loader::FpsTarget::detail::WritesGeneral;
    CHECK(WritesFloat(FmovSw(1, 4), 1));      // fmov s1, w4
    CHECK_FALSE(WritesGeneral(FmovSw(1, 4), 1));
    CHECK(WritesFloat(0x1E212821, 1));        // fadd s1, s1, s1
    CHECK(WritesFloat(LdrS(1, 0, 0), 1));     // ldr s1, [x0]
    CHECK_FALSE(WritesFloat(0xBD000001, 1));  // str s1, [x0]
    CHECK(WritesFloat(0x1C000001, 1));        // ldr s1, <literal>
    CHECK(WritesFloat(0x2D400801, 2));        // ldp s1, s2, [x0]
    CHECK_FALSE(WritesFloat(Movz(1, 0, 0), 1));
    CHECK(WritesGeneral(Movz(1, 0, 0), 1));
    CHECK_FALSE(WritesFloat(0x1E380008, 8));  // fcvtzs w8, s0
    CHECK(WritesGeneral(0x1E380008, 8));
    CHECK(WritesGeneral(0x1E260008, 8));      // fmov w8, s0
    CHECK_FALSE(WritesGeneral(0x1E220008, 8)); // scvtf s8, w0
    CHECK(WritesFloat(0x1E220008, 8));
    CHECK(WritesGeneral(0x18000001, 1));      // ldr w1, <literal>
}

TEST_CASE("FPS target: a second load into the field's register is not a reader",
          "[core][fps_target]") {
    // ldr s2, [x0, #field + 4] before the scvtf: the conversion reads the other field.
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader(Global, Field, 0x4270, LdrS(2, 0, Field + 4));
        image.Gap();
    }
    image.Store(30);
    CHECK_FALSE(image.Find());
}

TEST_CASE("FPS target: a converted value replaced before the division is not a reader",
          "[core][fps_target]") {
    // ldr s3, [x0, #field + 4] between the scvtf and the fdiv.
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.Reader(Global, Field, 0x4270, 0, LdrS(3, 0, Field + 4));
        image.Gap();
    }
    image.Store(30);
    CHECK_FALSE(image.Find());
    // An instruction that leaves s2 and s3 alone keeps the reader.
    Image other;
    for (int i = 0; i < 8; ++i) {
        other.Reader(Global, Field, 0x4270, Movz(2, 0, 0), Movz(3, 0, 0));
        other.Gap();
    }
    other.Store(30);
    REQUIRE(other.Find());
    CHECK(other.Find()->readers == 8);
}

TEST_CASE("FPS target: general register writes of load pairs and writeback", "[core][fps_target]") {
    using Loader::FpsTarget::detail::WritesGeneral;
    CHECK(WritesGeneral(0xA9400801, 1));       // ldp x1, x2, [x0]
    CHECK(WritesGeneral(0xA9400801, 2));       // its second destination
    CHECK_FALSE(WritesGeneral(0xA9400801, 0)); // its base, no writeback
    CHECK_FALSE(WritesGeneral(0xA9400801, 3));
    CHECK(WritesGeneral(0xA9C00801, 0));       // ldp x1, x2, [x0, #0]!
    CHECK_FALSE(WritesGeneral(0xA9000801, 2)); // stp x1, x2, [x0]
    CHECK(WritesGeneral(0xA8800801, 0));       // stp x1, x2, [x0], #0
    CHECK(WritesGeneral(0xF8408C01, 0));       // ldr x1, [x0, #8]!
    CHECK(WritesGeneral(0xF8008401, 0));       // str x1, [x0], #8
    CHECK_FALSE(WritesGeneral(0xF8400001, 0)); // ldur x1, [x0]
    CHECK_FALSE(WritesGeneral(LdrX(1, 0, 8), 0));
}

TEST_CASE("FPS target ignores a GOT slot that points outside the module", "[core][fps_target]") {
    Image image;
    for (int i = 0; i < 8; ++i) {
        image.GotReader(0x20000, 0x6000, 0);
        image.Gap();
    }
    image.Store(30);
    CHECK_FALSE(image.Find());
}

TEST_CASE("EDEN_NX2_FE_TARGET parses a top rate and an optional fallback rate", "[core][fps_target]") {
    using Loader::FpsTarget::ParseForced;
    CHECK(ParseForced(nullptr).top == 0);
    CHECK(ParseForced("").top == 0);
    CHECK(ParseForced("29").top == 0);
    CHECK(ParseForced("241").top == 0);
    const auto plain = ParseForced("120");
    CHECK(plain.top == 120);
    CHECK(plain.fallback == 60);
    const auto pair = ParseForced("120:90");
    CHECK(pair.top == 120);
    CHECK(pair.fallback == 90);
    // A fallback at or above the top rate, or below 20, keeps the half rate.
    CHECK(ParseForced("100:100").fallback == 50);
    CHECK(ParseForced("100:10").fallback == 50);
    CHECK(ParseForced("90:x").fallback == 45);
    CHECK_FALSE(ParseForced("120:90").dynamic);
}

TEST_CASE("EDEN_NX2_FE_TARGET=dynamic parses its range", "[core][fps_target]") {
    using Loader::FpsTarget::ParseForced;
    const auto plain = ParseForced("dynamic");
    CHECK(plain.dynamic);
    CHECK(plain.top == 120);
    CHECK(plain.fallback == 30);
    const auto range = ParseForced("dynamic:40:144");
    CHECK(range.dynamic);
    CHECK(range.top == 144);
    CHECK(range.fallback == 40);
    // A range that makes no sense keeps 30..120.
    const auto bad = ParseForced("dynamic:120:60");
    CHECK(bad.top == 120);
    CHECK(bad.fallback == 30);
}

TEST_CASE("Fortune's Weave mode: the env var overrides the dynamic setting", "[core][fps_target]") {
    using Loader::FpsTarget::ParseForced;
    using Loader::FpsTarget::SelectMode;
    CHECK(SelectMode({}, false).top == 0);
    const auto setting = SelectMode({}, true);
    CHECK(setting.dynamic);
    CHECK(setting.top == 120);
    CHECK(setting.fallback == 30);
    const auto fixed = SelectMode(ParseForced("100"), true);
    CHECK_FALSE(fixed.dynamic);
    CHECK(fixed.top == 100);
    CHECK(SelectMode(ParseForced("dynamic:40:90"), false).top == 90);
}

TEST_CASE("Fortune's Weave result list step: patched only where the original words are",
          "[core][fps_target]") {
    using Loader::FpsTarget::PatchResultStep;
    constexpr u64 Site = 0x1800;
    const std::array<u32, 4> original{0x1E380008, 0x7100051F, 0x1A9FC508, 0x1E230108};
    const std::array<u32, 4> patched{0x1E204008, 0x7100051F, 0xD503201F, 0xD503201F};
    const auto words_at = [](const Image& image, u64 at) {
        std::array<u32, 4> words{};
        std::memcpy(words.data(), image.bytes.data() + at, sizeof(words));
        return words;
    };
    Image image;
    for (u32 i = 0; i < 4; ++i) {
        image.Word(Site + i * 4, original[i]);
    }
    CHECK(PatchResultStep(image.bytes, Site, TextOffset, TextSize));
    CHECK(words_at(image, Site) == patched);
    // A second load sees the patched words: a mismatch.
    CHECK_FALSE(PatchResultStep(image.bytes, Site, TextOffset, TextSize));
    CHECK(words_at(image, Site) == patched);

    // One word differs (another build): left as is.
    Image other;
    for (u32 i = 0; i < 4; ++i) {
        other.Word(Site + i * 4, original[i]);
    }
    other.Word(Site + 8, 0x1A9FD508);
    CHECK_FALSE(PatchResultStep(other.bytes, Site, TextOffset, TextSize));
    CHECK(words_at(other, Site)[0] == original[0]);

    // Outside the text segment, or past the image.
    CHECK_FALSE(PatchResultStep(image.bytes, TextOffset + TextSize - 8, TextOffset, TextSize));
    CHECK_FALSE(PatchResultStep(image.bytes, TextOffset - 4, TextOffset, TextSize));
    CHECK_FALSE(PatchResultStep(image.bytes, 0xFFF8, TextOffset, 0x20000));
}

TEST_CASE("Fortune's Weave mode: above 60 only with the result list patch, never above the FPS "
          "limit",
          "[core][fps_target]") {
    using Loader::FpsTarget::DynamicDefault;
    using Loader::FpsTarget::Forced;
    using Loader::FpsTarget::Limit;
    using Loader::FpsTarget::ParseForced;
    CHECK(Limit({}, false, 0) == Forced{});
    CHECK(Limit(DynamicDefault, true, 0) == DynamicDefault);
    CHECK(Limit(DynamicDefault, false, 0) == Forced{60, 30, true});
    CHECK(Limit(ParseForced("dynamic:30:60"), false, 0) == Forced{60, 30, true});
    CHECK(Limit(ParseForced("dynamic:70:120"), false, 0) == Forced{60, 30, false});
    CHECK(Limit(ParseForced("120"), false, 0) == Forced{60, 30, false});
    CHECK(Limit(ParseForced("100:90"), true, 0) == Forced{100, 90, false});
    // The FPS limit.
    CHECK(Limit(DynamicDefault, true, 90) == Forced{90, 30, true});
    CHECK(Limit(DynamicDefault, true, 144) == DynamicDefault);
    CHECK(Limit(DynamicDefault, true, 30) == Forced{30, 30, false});
    // Below 30 no target fits (the game's slowest step is 2.0): the mode is off, and only the
    // present path's hold to the limit applies.
    CHECK(Limit(DynamicDefault, true, 29) == Forced{});
    CHECK(Limit(DynamicDefault, true, 20) == Forced{});
    CHECK(Limit(ParseForced("120"), false, 20) == Forced{});
    CHECK(Limit(ParseForced("120:90"), true, 100) == Forced{100, 90, false});
    CHECK(Limit(ParseForced("120:110"), true, 100) == Forced{100, 50, false});
    CHECK(Limit(ParseForced("120"), true, 45) == Forced{45, 30, false});
}
