// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A sparse gather with an offset, translated and emitted as SPIR-V: every word of the gather must
// be there. Sirit's sparse gathers reserve one word too few when given an image operands mask,
// and lose their last word; the emitter passes the mask so that they don't. The program is
// written by hand from the instruction encodings. Without the emitter's workaround the gather's
// last word is written past the stream: this test may then abort (a hardened standard library, or
// a heap overflow) rather than fail its check.

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp>

#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"

namespace {

constexpr u64 Sched = 0x001F8000FC0007E0ULL;
constexpr u64 Exit = 0xE30000000007000FULL;
constexpr u64 ExitIfP0 = 0xE30000000000000FULL;

constexpr u64 Mov32i(u32 reg, u32 value) {
    return (0x010ULL << 52) | (u64{value} << 20) | (0xFULL << 12) | (0x7ULL << 16) | reg;
}

// TLD4.R 2D, all components, from the texture at constant buffer offset 8: coordinates in R0 and
// R1, an offset (AOFFI) in R2, the result in R4..R7, and its residency in P0.
constexpr u64 SparseGatherWithOffset = 0xC8400027A0270004ULL;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& instructions) {
        stage = Shader::Stage::Compute;
        start_address = 0;
        u32 address = 0;
        std::size_t next = 0;
        while (next < instructions.size()) {
            code.push_back(address % 32 == 0 ? Sched : instructions[next++]);
            address += sizeof(u64);
        }
    }

    u64 ReadInstruction(u32 address) override {
        const std::size_t index = address / sizeof(u64);
        return index < code.size() ? code[index] : 0;
    }
    u32 ReadCbufValue(u32, u32) override {
        return 0;
    }
    Shader::TextureType ReadTextureType(u32) override {
        return Shader::TextureType::Color2D;
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return {};
    }
    bool IsTexturePixelFormatInteger(u32) override {
        return false;
    }
    u32 ReadViewportTransformState() override {
        return 0;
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
        return {32, 1, 1};
    }
    bool HasHLEMacroState() const override {
        return false;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32, u32) override {
        return std::nullopt;
    }
    void Dump(u64, u64) override {}

private:
    std::vector<u64> code;
};

} // Anonymous namespace

TEST_CASE("A sparse gather with an offset is emitted with all its words",
          "[shader][spirv][sparse]") {
    HandWrittenEnvironment env{{Mov32i(0, 0x3F000000), Mov32i(1, 0x3F000000), Mov32i(2, 0x0101),
                                SparseGatherWithOffset, ExitIfP0, Exit}};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::IR::Program program = Shader::Maxwell::TranslateProgram(
        inst_pool, block_pool, env, cfg, Shader::HostTranslateInfo{});
    REQUIRE(program.info.uses_sparse_residency);

    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    Shader::Backend::Bindings bindings;
    const std::vector<u32> words =
        Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
    REQUIRE(words.size() > 5);

    // Walk the instructions after the header; the gather has its result type, result, image,
    // coordinates, component, mask and offset, and none of them is 0.
    int gathers = 0;
    for (std::size_t at = 5; at < words.size();) {
        const u32 count = words[at] >> 16;
        REQUIRE(count != 0);
        REQUIRE(at + count <= words.size());
        if ((words[at] & 0xFFFF) == static_cast<u32>(spv::Op::OpImageSparseGather)) {
            ++gathers;
            CHECK(count == 8);
            for (u32 word = 1; word < count; ++word) {
                CHECK(words[at + word] != 0);
            }
        }
        at += count;
    }
    CHECK(gathers == 1);
}
