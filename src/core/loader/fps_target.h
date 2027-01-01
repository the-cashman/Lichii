// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Loader::FpsTarget {

/// A game's target frame rate: the global pointer at global_offset points to an object that
/// holds an int32 frame rate at field_offset. Games step their logic by 60 / target and present
/// by display / target, so the field is both their speed and their present interval.
struct Target {
    u64 global_offset{};
    u32 field_offset{};
    u32 readers{};
    u32 stores_of_thirty{};
};

/// Fortune's Weave's frame rate above the 60 FPS mode's 60: the top rate the target goes up to
/// and the rate the fallback drops to (top 0: not above 60, the 60 FPS mode or off). Dynamic: the
/// target follows the measured frame rate between fallback (min) and top (max), so the game's
/// step (60 / target) tracks real time while the rate floats (core/hle/service/nx2_fe_dynamic.h).
/// Needs a guest vsync of at least the top rate.
struct Forced {
    u32 top{};
    u32 fallback{};
    bool dynamic{};

    friend constexpr bool operator==(const Forced&, const Forced&) = default;
};

/// The fe_dynamic_fps setting's range.
inline constexpr Forced DynamicDefault{120, 30, true};

/// EDEN_NX2_FE_TARGET, for testing: <fps>[:<fallback fps>] (e.g. 100, or 120:90; fallback
/// default half, at least 30; top 0 when out of 30..240), or dynamic[:<min>:<max>] (default
/// 30:120). No rate below 30, the game's slowest target (a step of 2.0).
inline Forced ParseForced(const char* text) {
    if (text == nullptr) {
        return {};
    }
    if (std::strncmp(text, "dynamic", 7) == 0) {
        unsigned long low = DynamicDefault.fallback;
        unsigned long high = DynamicDefault.top;
        const char* rest = text + 7;
        if (*rest == ':') {
            char* end = nullptr;
            low = std::strtoul(rest + 1, &end, 10);
            if (end != nullptr && *end == ':') {
                high = std::strtoul(end + 1, nullptr, 10);
            }
        }
        if (low < 30 || high > 240 || low >= high) {
            return DynamicDefault;
        }
        return {static_cast<u32>(high), static_cast<u32>(low), true};
    }
    char* end = nullptr;
    const unsigned long top = std::strtoul(text, &end, 10);
    if (top < 30 || top > 240) {
        return {};
    }
    unsigned long fallback = (std::max)(top / 2, 30UL);
    if (end != nullptr && *end == ':') {
        const unsigned long value = std::strtoul(end + 1, nullptr, 10);
        if (value >= 30 && value < top) {
            fallback = value;
        }
    }
    return {static_cast<u32>(top), static_cast<u32>(fallback)};
}

/// The mode in effect: EDEN_NX2_FE_TARGET when set, else the fe_dynamic_fps setting's 30..120,
/// else none (top 0).
inline Forced SelectMode(const Forced& env, bool dynamic_setting) {
    if (env.top != 0) {
        return env;
    }
    return dynamic_setting ? DynamicDefault : Forced{};
}

inline Forced Mode(bool dynamic_setting) {
    static const Forced env = ParseForced(std::getenv("EDEN_NX2_FE_TARGET"));
    return SelectMode(env, dynamic_setting);
}

/// The mode the emulator may use: no target above 60 unless the loader applied its patches for
/// above 60 (above_60_patched: PatchResultStep and PatchTalkText), and none above an explicit
/// FPS limit (fps_limit, 0: none). A dynamic range keeps its floor while the cap is above it;
/// otherwise the mode becomes a fixed rate at the cap that falls back to 30 at or below 60, as the
/// 60 FPS mode does, or to its own fallback (or half) above. The game's slowest target is 30 (a
/// step of 2.0), so a limit below 30 leaves no target the mode could write: it is off (top 0), the
/// game keeps its own targets, and only the present path's hold to the limit applies.
inline Forced Limit(const Forced& mode, bool above_60_patched, u32 fps_limit) {
    if (mode.top == 0) {
        return mode;
    }
    if (fps_limit != 0 && fps_limit < 30) {
        return {};
    }
    u32 cap = mode.top;
    if (!above_60_patched) {
        cap = (std::min)(cap, 60U);
    }
    if (fps_limit != 0) {
        cap = (std::min)(cap, fps_limit);
    }
    if (cap >= mode.top) {
        return mode;
    }
    if (mode.dynamic && cap > mode.fallback) {
        return {cap, mode.fallback, true};
    }
    const u32 top = cap;
    if (top <= 60) {
        return {top, 30, false};
    }
    return {top, mode.fallback < top ? mode.fallback : top / 2, false};
}

/// Fortune's Weave's result list count step (game::telop::ListResultMenuBase; build
/// DB93B0125F485060: main+0x17885f8) truncates the target's step 60 / target to an integer of at
/// least 1: fcvtzs w8, s0; cmp w8, #1; csinc w8, w8, wzr, gt; ucvtf s8, w8. Above 60 the step is
/// below 1, and the lists would count twice as fast at 120. fmov s8, s0 keeps the step itself
/// (the same value at 30 and 60, half at 120); csinc and ucvtf become nop. Patches `image` only
/// when the four original words are at `site` inside the text segment; returns whether it did.
inline bool PatchResultStep(std::span<u8> image, u64 site, u64 text_offset, u64 text_size) {
    constexpr std::array<u32, 4> Original{0x1E380008, 0x7100051F, 0x1A9FC508, 0x1E230108};
    constexpr std::array<u32, 4> Patched{0x1E204008, 0x7100051F, 0xD503201F, 0xD503201F};
    if (site < text_offset || site - text_offset > text_size ||
        sizeof(Original) > text_size - (site - text_offset) || site > image.size() ||
        sizeof(Original) > image.size() - site) {
        return false;
    }
    u8* const at = image.data() + site;
    if (std::memcmp(at, Original.data(), sizeof(Original)) != 0) {
        return false;
    }
    std::memcpy(at, Patched.data(), sizeof(Patched));
    return true;
}

namespace detail {

/// Whether size bytes at offset lie within total bytes, without the offset + size overflowing.
constexpr bool Fits(u64 offset, u64 size, u64 total) {
    return offset <= total && size <= total - offset;
}

inline u32 ReadWord(std::span<const u8> image, u64 offset) {
    u32 value{};
    std::memcpy(&value, image.data() + offset, sizeof(value));
    return value;
}

constexpr bool IsAdrp(u32 word) {
    return (word & 0x9F000000) == 0x90000000;
}

constexpr bool IsLdrX(u32 word) {
    return (word & 0xFFC00000) == 0xF9400000;
}

/// Whether the instruction may write the general register. Stores, branches and FP/SIMD data
/// processing do not; conversions and moves from FP to a general register (fcvt*, fmov) do, and
/// so do both destinations of ldp and the base register of a pre- or post-indexed access.
constexpr bool WritesGeneral(u32 word, u32 reg) {
    if ((word & 0x0A000000) == 0x08000000) { // Loads and stores.
        if ((word & 0x3B000000) == 0x18000000) { // ldr (literal): bit 22 is part of the offset.
            // opc = 11 is prfm, whose low bits name a prefetch operation.
            return (word >> 30) != 3 && ((word >> 26) & 1) == 0 && (word & 31) == reg;
        }
        const bool pair = (word & 0x3A000000) == 0x28000000;
        // Writeback: ldr/str [xN, #imm]! or [xN], #imm (bits 11:10 = 01 or 11), ldp/stp likewise
        // (bit 23).
        const bool writeback = pair ? ((word >> 23) & 1) != 0
                                    : (word & 0x3B200000) == 0x38000000 && ((word >> 10) & 1) != 0;
        if (writeback && ((word >> 5) & 31) == reg) {
            return true;
        }
        if (((word >> 26) & 1) != 0) {
            return false; // FP/SIMD access without a matching base writeback.
        }
        // Single-register ldrsb/ldrsh/ldrsw into X have opc = 10, with bit 22 clear
        // like a store. The same opc at size 3 is a prefetch (prfm/prfum).
        const bool single = (word & 0x3A000000) == 0x38000000;
        const bool signed_load = single && ((word >> 22) & 3) == 2 && (word >> 30) != 3;
        if (((word >> 22) & 1) == 0 && !signed_load) {
            return false; // Store or prefetch.
        }
        return (word & 31) == reg || (pair && ((word >> 10) & 31) == reg);
    }
    if ((word & 0x1C000000) == 0x14000000) { // Branches, system instructions.
        return false;
    }
    if ((word & 0x1F000000) == 0x1E000000 && ((word >> 29) & 1) == 0) { // Scalar FP.
        if ((word & 0x5F20FC00) == 0x1E200000) { // Conversion between FP and integer.
            const u32 opcode = (word >> 16) & 7;
            return opcode != 2 && opcode != 3 && opcode != 7 && (word & 31) == reg;
        }
        return false;
    }
    return (word & 31) == reg;
}

/// Whether the instruction may write the FP/SIMD register `reg` (b/h/s/d/q). Loads into FP/SIMD
/// registers and FP/SIMD data processing do; stores, general-register instructions and
/// conversions or moves to a general register do not. Unknown FP/SIMD forms count as writes.
constexpr bool WritesFloat(u32 word, u32 reg) {
    if ((word & 0x0A000000) == 0x08000000) { // Loads and stores.
        if ((word & 0x3B000000) == 0x18000000) { // ldr (literal): bit 22 is part of the offset.
            return ((word >> 26) & 1) != 0 && (word & 31) == reg;
        }
        if (((word >> 26) & 1) == 0 || ((word >> 22) & 1) == 0) {
            return false; // A general register, or a store.
        }
        const u32 rt = word & 31;
        if ((word & 0x3E000000) == 0x0C000000) { // ld1-ld4: up to four registers from rt.
            return ((reg - rt) & 31) < 4;
        }
        if ((word & 0x3A000000) == 0x28000000) { // ldp
            return rt == reg || ((word >> 10) & 31) == reg;
        }
        return rt == reg;
    }
    if ((word & 0x0E000000) != 0x0E000000) { // Not FP/SIMD data processing.
        return false;
    }
    if ((word & 0x5F20FC00) == 0x1E200000) { // Conversion between FP and integer.
        const u32 opcode = (word >> 16) & 7;
        if (opcode != 2 && opcode != 3 && opcode != 7) {
            return false; // fcvt* or fmov to a general register.
        }
    }
    return (word & 31) == reg;
}

inline u64 AdrpTarget(u64 pc, u32 word) {
    s64 pages = static_cast<s64>(((word >> 5) & 0x7FFFF) << 2 | ((word >> 29) & 3));
    if ((pages & (s64{1} << 20)) != 0) {
        pages -= s64{1} << 21;
    }
    return static_cast<u64>(static_cast<s64>(pc & ~u64{0xFFF}) + pages * 0x1000);
}

/// The page an ADRP within eight words before `pc` wrote to `reg`, with nothing else writing the
/// register in between.
inline std::optional<u64> PageOf(std::span<const u8> image, u64 pc, u32 reg, u64 text_offset) {
    for (u32 i = 1; i <= 8; ++i) {
        if (pc < text_offset + i * sizeof(u32)) {
            break;
        }
        const u64 at = pc - i * sizeof(u32);
        const u32 word = ReadWord(image, at);
        if (IsAdrp(word) && (word & 31) == reg) {
            return AdrpTarget(at, word);
        }
        if (WritesGeneral(word, reg)) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

/// The global whose value `base` holds, for `ldr xB, [xA]` and its ADRP/ADD or GOT form.
inline std::optional<u64> GlobalOf(std::span<const u8> image, u64 pc, u32 base, u64 text_offset,
                                   u64 data_offset) {
    for (u32 i = 1; i <= 10; ++i) {
        if (pc < text_offset + i * sizeof(u32)) {
            break;
        }
        const u64 at = pc - i * sizeof(u32);
        const u32 word = ReadWord(image, at);
        if ((word & 31) == base && IsLdrX(word)) {
            if (((word >> 10) & 0xFFF) != 0) {
                return std::nullopt;
            }
            const u32 address_reg = (word >> 5) & 31;
            for (u32 j = 1; j <= 8; ++j) {
                if (at < text_offset + j * sizeof(u32)) {
                    break;
                }
                const u64 maker = at - j * sizeof(u32);
                const u32 next = ReadWord(image, maker);
                if ((next & 0xFFC00000) == 0x91000000 && (next & 31) == address_reg &&
                    ((next >> 5) & 31) == address_reg) {
                    const auto page = PageOf(image, maker, address_reg, text_offset);
                    if (!page) {
                        return std::nullopt;
                    }
                    const u64 global = *page + ((next >> 10) & 0xFFF);
                    if (global >= data_offset && Fits(global, sizeof(u64), image.size())) {
                        return global;
                    }
                    return std::nullopt;
                }
                if (IsLdrX(next) && (next & 31) == address_reg &&
                    ((next >> 5) & 31) == address_reg) {
                    const auto page = PageOf(image, maker, address_reg, text_offset);
                    if (!page) {
                        return std::nullopt;
                    }
                    const u64 entry = *page + ((next >> 10) & 0xFFF) * 8;
                    if (!Fits(entry, sizeof(u64), image.size())) {
                        return std::nullopt;
                    }
                    u64 value{};
                    std::memcpy(&value, image.data() + entry, sizeof(value));
                    // Not relocated yet: a module-relative address is still in the slot.
                    if (value >= data_offset && Fits(value, sizeof(u64), image.size())) {
                        return value;
                    }
                    return std::nullopt;
                }
                if (WritesGeneral(next, address_reg)) {
                    return std::nullopt;
                }
            }
            return std::nullopt;
        }
        if (WritesGeneral(word, base)) {
            return std::nullopt;
        }
    }
    return std::nullopt;
}

} // namespace detail

/// Finds the target frame rate field. Its readers load it into a float register, convert it and
/// divide 60.0 by it (ldr sN, [xB, #F]; scvtf; fdiv), and the game sets it with an immediate 30
/// or 60. A field with at least eight readers and a store of 30 is the target; exactly one field
/// must qualify. The search names no build: it is the same pattern nxnative's fps_target.py uses,
/// which found this field in every main it checked and nothing in any other game.
inline std::optional<Target> Find(std::span<const u8> image, u64 text_offset, u64 text_size,
                                  u64 data_offset) {
    constexpr u32 MinReaders = 8;
    constexpr u32 SixtyBits = 0x52A84E00; // movz wK, #0x4270, lsl #16 (60.0f)

    if (text_size % sizeof(u32) != 0 || text_offset > image.size() ||
        text_size > image.size() - text_offset) {
        return std::nullopt;
    }
    const u64 text_end = text_offset + text_size;
    std::map<std::pair<u64, u32>, std::vector<u64>> readers;
    std::map<std::pair<u64, u32>, std::vector<u32>> stores;

    for (u64 pc = text_offset; pc + sizeof(u32) <= text_end; pc += sizeof(u32)) {
        const u32 word = detail::ReadWord(image, pc);

        // ldr sT, [xB, #F]
        if ((word & 0xFFC00000) == 0xBD400000) {
            const u32 target_reg = word & 31;
            const u32 base = (word >> 5) & 31;
            const u32 field = ((word >> 10) & 0xFFF) * sizeof(u32);

            // scvtf sC, sT
            std::optional<u32> converted;
            u64 conv = 0;
            for (u32 i = 1; i <= 6; ++i) {
                const u64 at = pc + i * sizeof(u32);
                if (at + sizeof(u32) > text_end) {
                    break;
                }
                const u32 next = detail::ReadWord(image, at);
                if ((next & 0xFFFFFFE0) == (0x5E21D800 | (target_reg << 5))) {
                    converted = next & 31;
                    conv = at;
                    break;
                }
                // Another load into sT: the conversion would read that value instead.
                if (detail::WritesFloat(next, target_reg)) {
                    break;
                }
            }
            if (!converted) {
                continue;
            }

            // fdiv sD, sM, sC (dividend sM = 60.0f, divisor sC = the converted target)
            u64 div = 0;
            for (u32 i = 1; i <= 5; ++i) {
                const u64 at = conv + i * sizeof(u32);
                if (at + sizeof(u32) > text_end) {
                    break;
                }
                const u32 next = detail::ReadWord(image, at);
                if ((next & 0xFFE0FC00) == 0x1E201800 && ((next >> 16) & 31) == *converted) {
                    div = at;
                    break;
                }
                // sC replaced before the division: it no longer divides by the target.
                if (detail::WritesFloat(next, *converted)) {
                    break;
                }
            }
            if (div == 0) {
                continue;
            }
            const u32 dividend = (detail::ReadWord(image, div) >> 5) & 31;

            // fmov sM, wK
            u64 fmov = 0;
            for (u32 i = 1; i <= 12; ++i) {
                if (div < text_offset + i * sizeof(u32)) {
                    break;
                }
                const u64 at = div - i * sizeof(u32);
                const u32 next = detail::ReadWord(image, at);
                if ((next & 0xFFFFFC1F) == (0x1E270000 | dividend)) {
                    fmov = at;
                    break;
                }
                // The dividend is an s register: only an FP/SIMD write replaces it.
                if (detail::WritesFloat(next, dividend)) {
                    break;
                }
            }
            if (fmov == 0) {
                continue;
            }

            // movz wK, #0x4270, lsl #16
            const u32 constant_reg = (detail::ReadWord(image, fmov) >> 5) & 31;
            bool is_sixty = false;
            for (u32 i = 1; i <= 8; ++i) {
                if (fmov < text_offset + i * sizeof(u32)) {
                    break;
                }
                const u64 at = fmov - i * sizeof(u32);
                const u32 next = detail::ReadWord(image, at);
                if ((next & 0xFFFFFFE0) == SixtyBits && (next & 31) == constant_reg) {
                    is_sixty = true;
                    break;
                }
                if (detail::WritesGeneral(next, constant_reg)) {
                    break;
                }
            }
            if (!is_sixty) {
                continue;
            }

            if (const auto global =
                    detail::GlobalOf(image, pc, base, text_offset, data_offset)) {
                readers[{*global, field}].push_back(pc);
            }
            continue;
        }

        // str wK, [xB, #F]
        if ((word & 0xFFC00000) == 0xB9000000) {
            const u32 value_reg = word & 31;
            const u32 base = (word >> 5) & 31;
            const u32 field = ((word >> 10) & 0xFFF) * sizeof(u32);

            // movz wK, #30 or #60
            std::optional<u32> value;
            for (u32 i = 1; i <= 8; ++i) {
                if (pc < text_offset + i * sizeof(u32)) {
                    break;
                }
                const u64 at = pc - i * sizeof(u32);
                const u32 next = detail::ReadWord(image, at);
                if ((next & 0xFF800000) == 0x52800000 && (next & 31) == value_reg &&
                    ((next >> 21) & 1) == 0) {
                    value = (next >> 5) & 0xFFFF;
                    break;
                }
                if (detail::WritesGeneral(next, value_reg)) {
                    break;
                }
            }
            if (!value || (*value != 30 && *value != 60)) {
                continue;
            }
            if (const auto global =
                    detail::GlobalOf(image, pc, base, text_offset, data_offset)) {
                stores[{*global, field}].push_back(*value);
            }
        }
    }

    std::optional<Target> found;
    int qualifying = 0;
    for (const auto& [key, pcs] : readers) {
        if (pcs.size() < MinReaders) {
            continue;
        }
        const auto store = stores.find(key);
        if (store == stores.end()) {
            continue;
        }
        if (std::ranges::find(store->second, 30U) == store->second.end()) {
            continue;
        }
        ++qualifying;
        found = Target{
            .global_offset = key.first,
            .field_offset = key.second,
            .readers = static_cast<u32>(pcs.size()),
            .stores_of_thirty = static_cast<u32>(std::ranges::count(store->second, 30U)),
        };
    }
    if (qualifying != 1) {
        return std::nullopt;
    }
    return found;
}

namespace detail {

inline void WriteWord(std::span<u8> image, u64 offset, u32 value) {
    std::memcpy(image.data() + offset, &value, sizeof(value));
}

/// b (link false) or bl (link true) from pc to target.
constexpr u32 EncodeBranch(u64 pc, u64 target, bool link) {
    const s64 words = (static_cast<s64>(target) - static_cast<s64>(pc)) / 4;
    return (link ? 0x94000000U : 0x14000000U) | (static_cast<u32>(words) & 0x03FFFFFF);
}

/// b.<cond>, ldr (literal), cbz/cbnz (base 0x54000000 | cond, 0x18000000 | rt, 0x35000000 | rt
/// ...): the 19-bit word offset at bit 5.
constexpr u32 EncodeImm19(u32 base, u64 pc, u64 target) {
    const s64 words = (static_cast<s64>(target) - static_cast<s64>(pc)) / 4;
    return base | ((static_cast<u32>(words) & 0x7FFFF) << 5);
}

/// Whether a b or bl at pc reaches target: a signed 26-bit word offset (+/-128 MiB).
constexpr bool BranchInRange(u64 pc, u64 target) {
    const s64 bytes = static_cast<s64>(target) - static_cast<s64>(pc);
    return bytes % 4 == 0 && bytes >= -(s64{1} << 27) && bytes < (s64{1} << 27);
}

} // namespace detail

/// Fortune's Weave's talk window (game::talk::Seq's text step, build DB93B0125F485060) reveals its
/// text a fixed 3 characters per frame: it calls the reveal function with w1 = 3 (0x400 while a
/// button skips ahead) from two sites and never reads the target frame rate. That is 180
/// characters a second in the 60 FPS mode and more above it (twice at 120). The patch sends both
/// calls through a stub in the zero padding after .text: for w1 = 3 it passes the word after the
/// stub instead, which nx2:vi2 sets every present (TalkTextFor); a word of 0 (a target above 180)
/// skips the call and reports "not done". The 0x400 skip passes unchanged. The word starts at 3,
/// the game's own value, and stays 3 while no mode above 60 runs, so the patched code then does
/// what the original does.
///   cmp w1, #3; b.ne tail; ldr w1, word; cbnz w1, tail; mov w0, #0; ret; tail: b Reveal; word: 3
struct TalkTextPatch {
    u64 stub{}; ///< module offset of the stub
    u64 word{}; ///< module offset of the characters-per-frame word
};

namespace TalkText {
constexpr u64 NormalSpeed = 0x11546B4; ///< mov w1, #3
constexpr u64 SkipSpeed = 0x11546C0;   ///< mov w1, #0x400
constexpr u64 FirstCall = 0x1154700;   ///< add x0, x19, #0xd8; bl Reveal
constexpr u64 SecondCall = 0x1154754;  ///< mov w1, #3; add x0, x9, #0xd8; bl Reveal
constexpr u64 Reveal = 0x115D330;      ///< pacibsp; sub sp, sp, #0x30
constexpr u32 PerFrame = 3;            ///< the game's characters a frame
constexpr u32 PerSecond = 180;         ///< 3 a frame at 60
constexpr u32 StubWords = 8;           ///< 7 instructions and the word
} // namespace TalkText

/// text_start, text_end: .text (module offsets), which must hold every site; the stub goes at the
/// word after text_end. cave_end: the end of the room for the stub, the earlier of the next
/// segment's start and the end of the executable mapping. Patches `image` only when every
/// expected word is in place, the stub's room is zero and every branch reaches its target; why,
/// when given, gets the reason for a refusal.
inline std::optional<TalkTextPatch> PatchTalkText(std::span<u8> image, u64 text_start,
                                                  u64 text_end, u64 cave_end,
                                                  const char** why = nullptr) {
    using namespace TalkText;
    const auto refuse = [why](const char* reason) {
        if (why != nullptr) {
            *why = reason;
        }
        return std::optional<TalkTextPatch>{};
    };
    const auto expect = [&image](u64 offset, std::initializer_list<u32> words) {
        if (!detail::Fits(offset, words.size() * sizeof(u32), image.size())) {
            return false;
        }
        for (const u32 word : words) {
            if (detail::ReadWord(image, offset) != word) {
                return false;
            }
            offset += sizeof(u32);
        }
        return true;
    };
    const u32 first_bl = detail::EncodeBranch(FirstCall + 4, Reveal, true);
    const u32 second_bl = detail::EncodeBranch(SecondCall + 8, Reveal, true);
    if (text_start > NormalSpeed || text_end < Reveal + 8 || !expect(NormalSpeed, {0x52800061}) ||
        !expect(SkipSpeed, {0x52808001}) || !expect(FirstCall, {0x91036260, first_bl}) ||
        !expect(SecondCall, {0x52800061, 0x91036120, second_bl}) ||
        !expect(Reveal, {0xD503237F, 0xD100C3FF})) {
        return refuse("the instructions differ");
    }
    const u64 stub = (text_end + 3) & ~u64{3};
    const u64 stub_end = stub + StubWords * sizeof(u32);
    if (stub_end > cave_end || stub_end > image.size()) {
        return refuse("no room after .text");
    }
    if (!detail::BranchInRange(FirstCall + 4, stub) ||
        !detail::BranchInRange(SecondCall + 8, stub) ||
        !detail::BranchInRange(stub + 6 * sizeof(u32), Reveal)) {
        return refuse("the stub is out of branch range");
    }
    for (u64 at = stub; at < stub_end; ++at) {
        if (image[at] != 0) {
            return refuse("the padding after .text is not zero");
        }
    }
    const auto at = [stub](u32 index) { return stub + index * sizeof(u32); };
    const u64 tail = at(6);
    const std::array<u32, StubWords> code{
        0x71000C3FU,                                    // cmp w1, #3
        detail::EncodeImm19(0x54000001U, at(1), tail),  // b.ne tail
        detail::EncodeImm19(0x18000001U, at(2), at(7)), // ldr w1, word
        detail::EncodeImm19(0x35000001U, at(3), tail),  // cbnz w1, tail
        0x52800000U,                                    // mov w0, #0
        0xD65F03C0U,                                    // ret
        detail::EncodeBranch(tail, Reveal, false),      // tail: b Reveal
        PerFrame,                                       // word
    };
    for (u32 i = 0; i < StubWords; ++i) {
        detail::WriteWord(image, at(i), code[i]);
    }
    detail::WriteWord(image, FirstCall + 4, detail::EncodeBranch(FirstCall + 4, stub, true));
    detail::WriteWord(image, SecondCall + 8, detail::EncodeBranch(SecondCall + 8, stub, true));
    return TalkTextPatch{.stub = stub, .word = at(7)};
}

/// The talk window's characters for each frame at a varying target: 180 a second, the fraction
/// (in 1/65536 characters) carried to the next frame (at 120: 1, 2, 1, 2, ...). A target outside
/// 1..240 gets the game's 3.
struct TalkTextCarry {
    static constexpr u32 One = 1U << 16;
    u32 carry{};

    u32 Next(u32 target) {
        if (target == 0 || target > 240) {
            carry = 0;
            return TalkText::PerFrame;
        }
        carry += TalkText::PerSecond * One / target;
        const u32 chars = carry / One;
        carry %= One;
        return chars;
    }
};

/// The patched talk window's word for a frame at `target` in `mode` (Limit's result): its share of
/// 180 characters a second while the mode goes above 60, the fallback rates included; else the
/// game's own 3 (the 60 FPS mode keeps the game's text speed, 90 a second at its 30 fallback).
inline u32 TalkTextFor(TalkTextCarry& carry, const Forced& mode, u32 target) {
    if (mode.top <= 60) {
        carry = {};
        return TalkText::PerFrame;
    }
    return carry.Next(target);
}

} // namespace Loader::FpsTarget
