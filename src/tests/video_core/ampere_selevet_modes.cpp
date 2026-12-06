// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <bit>
#include <cmath>
#include <catch2/catch_test_macros.hpp>
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"

namespace {
using Shader::Ampere::Instruction;
using Shader::Ampere::LowerToMaxwell;
constexpr Instruction Exit{{0x794d, 0, 0x03800000, 0}};

bool Compare(u32 a, u32 b, u32 operation, bool signed_compare) {
    const bool lt = signed_compare ? s32(a) < s32(b) : a < b;
    const bool eq = a == b;
    return operation == 0 ? false : operation == 1 ? lt : operation == 2 ? eq :
           operation == 3 ? lt || eq : operation == 4 ? !lt && !eq :
           operation == 5 ? !eq : operation == 6 ? !lt : true;
}

struct ModeMachine {
    std::array<u32, 256> registers{};
    std::array<bool, 8> predicates{true, false, true, true, false, true, false, true};

    void Run(std::span<const u64> code) {
        const auto read = [&](u32 reg) { return reg == 255 ? 0U : registers[reg]; };
        for (const u64 word : code) {
            const u32 guard = (word >> 16) & 15;
            if (predicates[guard & 7] == bool(guard & 8)) continue;
            const u32 dest = word & 255, a = (word >> 8) & 255, b = (word >> 20) & 255;
            const u32 immediate = word >> 20;
            if ((word >> 48) == 0x38e8) {
                const u32 mask = immediate & 127;
                u32 packed = 0;
                for (u32 i = 0; i < 7; ++i) packed |= u32{predicates[i]} << i;
                if (dest != 255) registers[dest] = (read(a) & ~mask) | (packed & mask);
            } else if ((word >> 48) == 0x38f0) {
                const u32 value = read(a), mask = immediate & 127;
                for (u32 i = 0; i < 7; ++i) if (mask & (1U << i)) predicates[i] = (value >> i) & 1;
            } else if ((word >> 48) == 0x0100 || (word >> 56) == 1) {
                if (dest != 255) registers[dest] = immediate;
            } else if ((word >> 48) == 0x5b60 || ((word >> 48) & 0xfff0) == 0x5b60) {
                const u32 output = (word >> 3) & 7, input = (word >> 39) & 7;
                const bool cmp = Compare(read(a), read(b), (word >> 49) & 7, (word >> 48) & 1);
                const bool other = predicates[input] != bool((word >> 42) & 1);
                const u32 op = (word >> 45) & 3;
                if (output != 7) predicates[output] = op == 0 ? cmp && other : op == 1 ? cmp || other : cmp != other;
            } else if (((word >> 48) & 0xfffe) == 0x3800) {
                const u32 width = (word >> 28) & 255;
                REQUIRE(width <= 32);
                u32 value = width == 32 ? read(a) : read(a) & ((1U << width) - 1);
                if (width && width < 32 && ((word >> 48) & 1) && (value & (1U << (width - 1))))
                    value |= ~0U << width;
                if (dest != 255) registers[dest] = value;
            } else if (((word >> 48) & 0xfffc) == 0x5c10) {
                const u32 lhs = ((word >> 49) & 1) ? -read(a) : read(a);
                const u32 rhs = ((word >> 48) & 1) ? -read(b) : read(b);
                if (dest != 255) registers[dest] = lhs + rhs;
            } else if ((word >> 56) == 0x1c || (word >> 56) == 0x1d) {
                if (dest != 255) registers[dest] = (((word >> 56) & 1) ? -read(a) : read(a)) + immediate;
            } else if (((word >> 48) & 0xfffe) == 0x5c18) {
                if (dest != 255) registers[dest] = (read(a) << ((word >> 39) & 31)) +
                    (((word >> 48) & 1) ? -read(b) : read(b));
            } else if ((word >> 48) == 0x5ca0) {
                const bool select = predicates[(word >> 39) & 7] != bool((word >> 42) & 1);
                if (dest != 255) registers[dest] = select ? read(a) : read(b);
            } else if ((word >> 48) == 0x5c98) {
                if (dest != 255) registers[dest] = read(b);
            } else if ((word >> 48) == 0x5c28 || (word >> 48) == 0x5c48) {
                const u32 shift = read(b);
                const u32 value = shift >= 32 ? 0U : (word >> 48) == 0x5c28 ? read(a) >> shift : read(a) << shift;
                if (dest != 255) registers[dest] = value;
            } else if (((word >> 48) & 0xfff8) == 0x5c40) {
                const u32 op = (word >> 41) & 3;
                REQUIRE(op < 3);
                const u32 value = op == 0 ? read(a) & read(b) : op == 1 ? read(a) | read(b) : read(a) ^ read(b);
                if (dest != 255) registers[dest] = value;
            } else if ((word >> 48) == 0x5080) {
                const float value = std::bit_cast<float>(read(a));
                const u32 op = (word >> 20) & 15;
                REQUIRE(op == 2);
                if (dest != 255) registers[dest] = std::bit_cast<u32>(std::exp2(value));
            } else {
                REQUIRE(word == 0xe30000000007000fULL);
            }
        }
    }
};
}

TEST_CASE("Ampere signed SGXT extends the selected low bits",
          "[video_core][ampere][selevet_modes]") {
    for (u32 width : {0U, 1U, 8U, 16U, 31U, 32U}) {
        for (bool sign : {false, true}) {
            const auto lowered = LowerToMaxwell(std::array{
                Instruction{{0x0201781a, width, u32{sign} << 9, 0}}, Exit});
            REQUIRE(lowered);
            for (u32 value : {0U, 1U, 0xffU, 0x8000U, 0x7fffffffU, 0x80000000U, 0xffffffffU}) {
                ModeMachine machine;
                machine.registers[2] = value;
                machine.Run(lowered.instructions);
                const u32 mask = width == 32 ? ~0U : (1U << width) - 1;
                const u32 truncated = value & mask;
                const s64 modulus = s64{1} << width;
                const bool negative = sign && width && (s64{truncated} >= modulus / 2);
                const u32 expected = negative ? u32(s64{truncated} - modulus) : truncated;
                REQUIRE(machine.registers[1] == expected);
            }
        }
    }
    REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x0201781a, 33, 0x200, 0}}, Exit}));
    REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x0201781a, 8, 0xa00, 0}}, Exit}));
}

TEST_CASE("Ampere USGXT extends the selected low bits of a uniform register",
          "[video_core][ampere][selevet_modes]") {
    // USGXT.U32 UR4, UR4, 0x1, from Drag x Drive's stadium pixel shaders.
    REQUIRE(LowerToMaxwell(std::array{Instruction{{0x0404789a, 0x1, 0x08000000, 0x000fe200}}, Exit}));
    for (u32 width : {0U, 1U, 8U, 16U, 31U, 32U}) {
        for (bool sign : {false, true}) {
            const auto lowered = LowerToMaxwell(std::array{
                Instruction{{0x0201789a, width, 0x08000000U | (u32{sign} << 9), 0}}, Exit});
            INFO(lowered.error);
            REQUIRE(lowered);
            for (u32 value : {0U, 1U, 0xffU, 0x8000U, 0x7fffffffU, 0x80000000U, 0xffffffffU}) {
                ModeMachine machine;
                machine.registers[218] = value;
                const auto predicates = machine.predicates;
                machine.Run(lowered.instructions);
                const u32 mask = width == 32 ? ~0U : (1U << width) - 1;
                const u32 truncated = value & mask;
                const s64 modulus = s64{1} << width;
                const bool negative = sign && width && (s64{truncated} >= modulus / 2);
                REQUIRE(machine.registers[217] == (negative ? u32(s64{truncated} - modulus) : truncated));
                REQUIRE(machine.registers[218] == value);
                REQUIRE(machine.predicates == predicates);
            }
        }
    }
    REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x0201789a, 33, 0x08000000, 0}}, Exit}));
    REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x0201089a, 1, 0x08000000, 0}}, Exit}));
    REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x0201789a, 1, 0x08000400, 0}}, Exit}));
}

TEST_CASE("Ampere USHF.R.U64 on uniform registers takes the low word of the 64-bit shift",
          "[video_core][ampere][selevet_modes]") {
    // @UP3 USHF.R.U64 UR33, UR32, UR34, UR33, as Drag x Drive's pixel shaders use it.
    REQUIRE(LowerToMaxwell(std::array{Instruction{{0x20213299, 0x22, 0x08001221, 0x000fe200}}, Exit}));
    for (u32 guard : {3U, 7U, 11U}) {
        // USHF.R.U64 UR1, UR2, UR3, UR4 under @UP3, no guard and @!UP3.
        const Instruction instruction{{0x02010299U | (guard << 12), 3, 0x08001204, 0}};
        const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
        for (bool condition : {false, true}) {
            for (u32 shift : {0U, 1U, 13U, 31U, 32U, 33U, 45U, 63U, 64U, 100U}) {
                ModeMachine machine;
                machine.registers[217] = 0xdeadbeef;
                machine.registers[218] = 0x89abcdef;
                machine.registers[219] = shift;
                machine.registers[220] = 0x01234567;
                machine.registers[239] = u32{condition} << 3;
                const auto predicates = machine.predicates;
                machine.Run(lowered.instructions);
                const bool executes = guard == 7 || condition != bool(guard & 8);
                const u64 wide = (u64{0x01234567} << 32) | 0x89abcdef;
                const u32 expected = shift >= 64 ? 0U : static_cast<u32>(wide >> shift);
                REQUIRE(machine.registers[217] == (executes ? expected : 0xdeadbeef));
                REQUIRE(machine.registers[239] == u32{condition} << 3);
                REQUIRE(machine.predicates == predicates);
            }
        }
    }
}

TEST_CASE("Ampere guarded ULEA with a carry out writes the carry UPn only when the guard holds",
          "[video_core][ampere][selevet_modes]") {
    // @!UP6 ULEA UR16, UP1, UR34, UR16, 0x4 and @!UP0 ULEA UR16, UP5, UR29, UR16, 0x4, from
    // Drag x Drive's stadium pixel shaders.
    for (const Instruction logged : {Instruction{{0x2210e291, 0x10, 0x0f82203f, 0x000fe200}},
                                     Instruction{{0x1d108291, 0x10, 0x0f8a203f, 0x000fe200}}}) {
        const auto lowered = LowerToMaxwell(std::array{logged, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
    }
    constexpr std::array<std::array<u32, 2>, 3> Values{{{0x12345678, 41}, {0x10000000, 0xffffff00}, {0xffffffff, 0x10}}};
    for (u32 guard = 0; guard < 15; ++guard) {
        for (u32 carry = 0; carry < 7; ++carry) {
            // ULEA UR4, UPcarry, UR6, UR4, 0x4 under each guard.
            const Instruction instruction{{0x06040291U | (guard << 12), 4, 0x0f80203fU | (carry << 17), 0}};
            const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
            if ((guard & 7) == carry) {
                REQUIRE_FALSE(lowered);
                continue;
            }
            INFO(lowered.error);
            REQUIRE(lowered);
            for (u32 upreds : {0U, 0x55U, 0x2aU, 0x7fU}) {
                for (const auto values : Values) {
                    ModeMachine machine;
                    machine.registers[220] = values[1];
                    machine.registers[222] = values[0];
                    machine.registers[239] = upreds | 0xa5a50000U;
                    const auto predicates = machine.predicates;
                    machine.Run(lowered.instructions);
                    const bool executes = (guard & 7) == 7 ||
                        (bool((upreds >> (6 - (guard & 7))) & 1) != bool(guard & 8));
                    const u32 sum = (values[0] << 4) + values[1];
                    const u32 bit = 1U << (6 - carry);
                    const u32 expected_upreds = executes ? (sum < values[1] ? upreds | bit : upreds & ~bit) : upreds;
                    REQUIRE(machine.registers[220] == (executes ? sum : values[1]));
                    REQUIRE(machine.registers[239] == (expected_upreds | 0xa5a50000U));
                    REQUIRE(machine.predicates == predicates);
                }
            }
        }
    }
}

TEST_CASE("Ampere guarded UIADD3.X adds its carry UPn only when the guard holds",
          "[video_core][ampere][selevet_modes]") {
    // @!UP6 UIADD3.X UR17, URZ, UR17, URZ, UP1, !UPT and @!UP0 UIADD3.X UR17, URZ, UR17, URZ, UP5,
    // !UPT, the high words after the guarded ULEA carries in Drag x Drive's stadium pixel shaders.
    for (const Instruction logged : {Instruction{{0x3f11e290, 0x11, 0x08ffe43f, 0x000fe200}},
                                     Instruction{{0x3f118290, 0x11, 0x0affe43f, 0x000fc400}}}) {
        const auto lowered = LowerToMaxwell(std::array{logged, Exit});
        INFO(lowered.error);
        REQUIRE(lowered);
    }
    for (u32 guard = 0; guard < 15; ++guard) {
        for (u32 carry = 0; carry < 8; ++carry) {
            for (bool negate : {false, true}) {
                // UIADD3.X UR1, UR2, UR3, URZ, [!]UPcarry, !UPT under each guard.
                const Instruction instruction{{0x02010290U | (guard << 12), 3,
                    0x087fe43fU | ((carry & 1) << 23) | ((carry >> 1) << 24) | (u32{negate} << 26), 0}};
                const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
                INFO(lowered.error);
                REQUIRE(lowered);
                for (u32 upreds : {0U, 0x55U, 0x2aU, 0x7fU}) {
                    ModeMachine machine;
                    machine.registers[217] = 0xdeadbeef;
                    machine.registers[218] = 0xfffffff0;
                    machine.registers[219] = 0x0000000f;
                    machine.registers[239] = upreds | 0xa5a50000U;
                    const auto predicates = machine.predicates;
                    machine.Run(lowered.instructions);
                    const bool executes = (guard & 7) == 7 ||
                        (bool((upreds >> (6 - (guard & 7))) & 1) != bool(guard & 8));
                    const bool carry_set = (carry == 7 || ((upreds >> (6 - carry)) & 1)) != negate;
                    REQUIRE(machine.registers[217] == (executes ? 0xffffffffU + u32{carry_set} : 0xdeadbeef));
                    REQUIRE(machine.registers[239] == (upreds | 0xa5a50000U));
                    REQUIRE(machine.predicates == predicates);
                }
            }
        }
    }
}

TEST_CASE("Ampere UISETP combines uniform predicates without changing ordinary predicates",
          "[video_core][ampere][selevet_modes]") {
    constexpr std::array<std::array<u32, 2>, 4> Values{{{0, 0}, {1, 2}, {~0U, 0}, {0x80000000, 0x7fffffff}}};
    for (u32 output = 0; output < 7; ++output) {
        for (u32 input = 0; input < 8; ++input) {
            for (u32 combine = 0; combine < 3; ++combine) {
                for (bool negate : {false, true}) {
                    for (bool sign : {false, true}) {
                        for (u32 cmp : {1U, 2U, 5U, 6U}) {
                            for (const auto values : Values) {
                                for (bool immediate : {false, true}) {
                                    const Instruction instruction{{immediate ? 0x0000788cU : 0x0000728cU,
                                        immediate ? values[1] : 1U,
                                        0x08700070U | (u32{sign} << 9) | (combine << 10) | (cmp << 12) |
                                            (output << 17) | (input << 23) | (u32{negate} << 26), 0}};
                                    const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
                                    INFO(lowered.error);
                                    REQUIRE(lowered);
                                    ModeMachine machine;
                                    machine.registers[216] = values[0];
                                    machine.registers[217] = values[1];
                                    machine.registers[239] = 0xa5a50055;
                                    const auto predicates = machine.predicates;
                                    machine.Run(lowered.instructions);
                                    const bool lhs = Compare(values[0], values[1], cmp, sign);
                                    const bool rhs = (input == 7 || ((0x55U >> (6 - input)) & 1)) != negate;
                                    const bool expected = combine == 0 ? lhs && rhs : combine == 1 ? lhs || rhs : lhs != rhs;
                                    const u32 mask = 1U << (6 - output);
                                    REQUIRE(machine.registers[239] == ((0xa5a50055U & ~mask) | (u32{expected} << (6 - output))));
                                    REQUIRE(machine.predicates == predicates);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

TEST_CASE("Ampere immediate MUFU materializes the full float bit pattern",
          "[video_core][ampere][selevet_modes]") {
    for (float value : {-2.0f, -0.0f, 0.0f, 1.0f, 10.0f}) {
        const auto lowered = LowerToMaxwell(std::array{
            Instruction{{0x00017908, std::bit_cast<u32>(value), 2U << 10, 0}}, Exit});
        REQUIRE(lowered);
        ModeMachine machine;
        machine.Run(lowered.instructions);
        REQUIRE(machine.registers[1] == std::bit_cast<u32>(std::exp2(value)));
    }
    for (u32 invalid : {0x200U, 0x100U, 6U << 10, 7U << 10, 10U << 10})
        REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x00017908, 0x3f800000, invalid, 0}}, Exit}));
}

TEST_CASE("Ampere simple uniform adds and LEAs obey positive and inverted guards",
          "[video_core][ampere][selevet_modes]") {
    for (u32 guard = 0; guard < 15; ++guard) {
        for (u32 upreds : {0U, 0x55U, 0x7fU}) {
            for (bool immediate : {false, true}) {
                for (bool lea : {false, true}) {
                    const u32 op = lea ? (immediate ? 0x891 : 0x291) : (immediate ? 0x890 : 0x290);
                    const Instruction instruction{{op | (guard << 12) | (1U << 24),
                        immediate ? 13U : 2U, lea ? 0x080e183fU : 0x0fffe03fU, 0}};
                    const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
                    INFO(lowered.error);
                    REQUIRE(lowered);
                    ModeMachine machine;
                    machine.registers[216] = 0xdeadbeef;
                    machine.registers[217] = 0x12345678;
                    machine.registers[218] = 41;
                    machine.registers[239] = upreds;
                    const auto predicates = machine.predicates;
                    machine.Run(lowered.instructions);
                    const bool executes = (guard & 7) == 7 ||
                        (bool((upreds >> (6 - (guard & 7))) & 1) != bool(guard & 8));
                    const u32 expected = (0x12345678U << (lea ? 3 : 0)) + (immediate ? 13 : 41);
                    REQUIRE(machine.registers[216] == (executes ? expected : 0xdeadbeef));
                    REQUIRE(machine.registers[239] == upreds);
                    REQUIRE(machine.predicates == predicates);
                }
            }
        }
    }
    REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x01000890, 13, 0x0ff3e03f, 0}}, Exit}));
    REQUIRE_FALSE(LowerToMaxwell(std::array{Instruction{{0x01000891, 13, 0x080e1c3f, 0}}, Exit}));
}

TEST_CASE("Ampere guarded three-input adds preserve the sign of full-width immediates",
          "[video_core][ampere][selevet_modes]") {
    for (u32 guard : {0U, 8U}) {
        for (bool condition : {false, true}) {
            for (s32 immediate : {-13, 13, -2147483647}) {
                const Instruction instruction{{0x01000890U | (guard << 12), u32(immediate),
                                                0x0fffe003, 0}};
                const auto lowered = LowerToMaxwell(std::array{instruction, Exit});
                REQUIRE(lowered);
                ModeMachine machine;
                machine.registers[216] = 0xdeadbeef;
                machine.registers[217] = 100;
                machine.registers[219] = 7;
                machine.registers[239] = u32{condition} << 6;
                const auto predicates = machine.predicates;
                machine.Run(lowered.instructions);
                const bool executes = condition != bool(guard & 8);
                REQUIRE(machine.registers[216] == (executes ? 107U + u32(immediate) : 0xdeadbeef));
                REQUIRE(machine.registers[239] == u32{condition} << 6);
                REQUIRE(machine.predicates == predicates);
            }
        }
    }
}
