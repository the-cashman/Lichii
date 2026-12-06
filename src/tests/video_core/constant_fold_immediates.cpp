// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <stdexcept>

#include <catch2/catch_test_macros.hpp>

#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/ir/basic_block.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/ir_opt/passes.h"

namespace {
namespace IR = Shader::IR;

class FoldEnvironment final : public Shader::Environment {
public:
    u64 ReadInstruction(u32) override {
        throw std::logic_error("Unexpected instruction read");
    }
    u32 ReadCbufValue(u32, u32) override {
        throw std::logic_error("Unexpected cbuf read");
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat::A8B8G8R8_UNORM;
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        return 0;
    }
    u32 LocalMemorySize() const override {
        return 0;
    }
    u32 SharedMemorySize() const override {
        return 0;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {1, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}
};

// Runs constant propagation on the instruction `emit` builds from immediates and returns the
// folded value.
template <typename Emit>
u32 Fold(Emit&& emit) {
    Shader::ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::IREmitter ir{block};
    FoldEnvironment env;
    IR::Program program;
    program.blocks = {&block};
    program.post_order_blocks = {&block};

    const IR::Value result{emit(ir)};
    Shader::Optimization::ConstantPropagationPass(env, program);

    const IR::Value folded{result.Resolve()};
    REQUIRE(folded.IsImmediate());
    return folded.U32();
}

u32 FoldInsert(u32 base, u32 insert, u32 offset, u32 bits) {
    return Fold([&](IR::IREmitter& ir) {
        return ir.BitFieldInsert(ir.Imm32(base), ir.Imm32(insert), ir.Imm32(offset),
                                 ir.Imm32(bits));
    });
}

u32 FoldExtract(u32 base, u32 offset, u32 count, bool is_signed) {
    return Fold([&](IR::IREmitter& ir) {
        return ir.BitFieldExtract(ir.Imm32(base), ir.Imm32(offset), ir.Imm32(count), is_signed);
    });
}

u32 FoldShiftRightArithmetic(u32 base, u32 shift) {
    return Fold([&](IR::IREmitter& ir) {
        return IR::Value{ir.ShiftRightArithmetic(ir.Imm32(base), ir.Imm32(shift))};
    });
}

} // Anonymous namespace

TEST_CASE("BitFieldInsert folds an in-range field", "[shader][constant_propagation]") {
    CHECK(FoldInsert(0xFFFF'FFFF, 0x5, 4, 4) == 0xFFFF'FF5F);
    CHECK(FoldInsert(0, 0xABCD, 16, 16) == 0xABCD'0000);
}

TEST_CASE("BitFieldInsert folds only the low bits of the insert",
          "[shader][constant_propagation]") {
    // The insert's bits above the field width must not reach base.
    CHECK(FoldInsert(0, 0xFFFF'FFFF, 8, 4) == 0x0000'0F00);
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FF0A, 0, 4) == 0x1234'567A);
}

TEST_CASE("BitFieldInsert of zero bits leaves base unchanged", "[shader][constant_propagation]") {
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 0, 0) == 0x1234'5678);
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 12, 0) == 0x1234'5678);
}

TEST_CASE("BitFieldInsert of 32 bits replaces the whole word", "[shader][constant_propagation]") {
    CHECK(FoldInsert(0x1234'5678, 0x9ABC'DEF0, 0, 32) == 0x9ABC'DEF0);
}

TEST_CASE("BitFieldInsert past the word folds without throwing", "[shader][constant_propagation]") {
    // An offset past bit 31 inserts nothing; a field that runs past bit 31 keeps what fits.
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 32, 8) == 0x1234'5678);
    CHECK(FoldInsert(0x1234'5678, 0xFFFF'FFFF, 40, 8) == 0x1234'5678);
    CHECK(FoldInsert(0, 0xFFFF'FFFF, 28, 8) == 0xF000'0000);
    CHECK(FoldInsert(0, 0xFFFF'FFFF, 31, 1) == 0x8000'0000);
    CHECK(FoldInsert(0, 0xFFFF'FFFF, 31, 4) == 0x8000'0000);
    CHECK(FoldInsert(0x1234'5678, 0xAABB'CCDD, 8, 32) == 0xBBCC'DD78);
}

TEST_CASE("BitFieldInsert wider than the word takes the whole word",
          "[shader][constant_propagation]") {
    CHECK(FoldInsert(0x1234'5678, 0x9ABC'DEF0, 0, 40) == 0x9ABC'DEF0);
    // A count from a register-sized field, as BFI can produce.
    CHECK(FoldInsert(0x1234'5678, 0x9ABC'DEF0, 0, 0xFFFF'FFFF) == 0x9ABC'DEF0);
}

TEST_CASE("BitFieldInsert in the int64 lowering's shapes", "[shader][constant_propagation]") {
    // A 64-bit shift by 0 inserts zero bits at offset 32; the lowering then selects its input.
    CHECK(FoldInsert(0x1234'5678, 0, 32, 0) == 0x1234'5678);
}

TEST_CASE("BitFieldUExtract folds out-of-range fields without throwing",
          "[shader][constant_propagation]") {
    CHECK(FoldExtract(0xABCD'1234, 8, 8, false) == 0x12);
    CHECK(FoldExtract(0xABCD'1234, 0, 32, false) == 0xABCD'1234);
    CHECK(FoldExtract(0xABCD'1234, 4, 0, false) == 0);
    // An unsigned BFE that runs past bit 31 keeps the bits that fit.
    CHECK(FoldExtract(0xABCD'1234, 28, 8, false) == 0xA);
    CHECK(FoldExtract(0xABCD'1234, 32, 4, false) == 0);
    // The int64 lowering's extract of a 33..63-bit shift.
    CHECK(FoldExtract(0xABCD'1234, 0, 40, false) == 0xABCD'1234);
}

TEST_CASE("BitFieldSExtract folds out-of-range fields without throwing",
          "[shader][constant_propagation]") {
    CHECK(FoldExtract(0x0000'0F00, 8, 4, true) == 0xFFFF'FFFF);
    CHECK(FoldExtract(0x0000'0700, 8, 4, true) == 0x7);
    // A zero count is 0, as BFE's own select makes it.
    CHECK(FoldExtract(0xFFFF'FFFF, 4, 0, true) == 0);
    // Past bit 31: the bits that fit, sign-extended from bit 31.
    CHECK(FoldExtract(0x8000'0000, 28, 8, true) == 0xFFFF'FFF8);
    CHECK(FoldExtract(0x7000'0000, 28, 8, true) == 0x7);
    // A field past the word is the sign.
    CHECK(FoldExtract(0x8000'0000, 32, 4, true) == 0xFFFF'FFFF);
    CHECK(FoldExtract(0x7FFF'FFFF, 40, 4, true) == 0);
}

TEST_CASE("ShiftRightArithmetic32 folds shifts of 32 or more as a sign fill",
          "[shader][constant_propagation]") {
    CHECK(FoldShiftRightArithmetic(0x8000'0000, 4) == 0xF800'0000);
    CHECK(FoldShiftRightArithmetic(0x8000'0000, 31) == 0xFFFF'FFFF);
    CHECK(FoldShiftRightArithmetic(0x8000'0000, 32) == 0xFFFF'FFFF);
    CHECK(FoldShiftRightArithmetic(0x7FFF'FFFF, 40) == 0);
    // The int64 lowering's shift - 32 for a shift under 32 wraps to a huge count.
    CHECK(FoldShiftRightArithmetic(0x8000'0000, 0xFFFF'FFF0) == 0xFFFF'FFFF);
}
