// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// A 64-bit atomic exchange on a storage buffer is emitted like the other 64-bit storage atomics:
// the info pass records the 64-bit view it needs, and without descriptor aliasing it falls back
// as they do instead of using a view that was never declared. The program is written by hand
// from the instruction encodings.

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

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
// LDC.64 R2, c[0x0][0x110]: a storage buffer address. The tracking pass looks for them in
// c[0x0][0x100..0x700), the range of NVN's storage buffer descriptors across the stages.
constexpr u64 LoadStorageAddress = 0xEF90000000000000ULL | (5ULL << 48) | (0x110ULL << 20) |
                                   (0xFFULL << 8) | 2;
// ATOM.E.EXCH.64 R0, [R2], R4: op EXCH (8) in bits 52..55, size U64 (2) in 49..51, .E in 48.
constexpr u64 AtomicExchange64 = 0xED00000000000000ULL | (8ULL << 52) | (2ULL << 49) |
                                 (1ULL << 48) | (4ULL << 20) | (2ULL << 8) | 0;

class HandWrittenEnvironment final : public Shader::Environment {
public:
    explicit HandWrittenEnvironment(const std::vector<u64>& instructions) {
        stage = Shader::Stage::Compute;
        start_address = 0;
        // A scheduling word wherever the decoder expects one.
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

struct Emitted {
    bool uses_int64_bit_atomics{};
    std::size_t storage_buffers{};
    std::vector<u32> words;
};

struct Host {
    bool int64 = true;
    bool int64_atomics = true;
    bool descriptor_aliasing = true;
};

Emitted Emit(Host host_caps) {
    HandWrittenEnvironment env{{LoadStorageAddress, AtomicExchange64, Exit}};
    Shader::ObjectPool<Shader::IR::Inst> inst_pool{8192};
    Shader::ObjectPool<Shader::IR::Block> block_pool{32};
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_pool{32};
    Shader::HostTranslateInfo host{};
    host.support_int64 = host_caps.int64;
    Shader::Maxwell::Flow::CFG cfg{env, flow_pool, 0};
    Shader::IR::Program program{
        Shader::Maxwell::TranslateProgram(inst_pool, block_pool, env, cfg, host)};
    Shader::Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_int64 = host_caps.int64;
    profile.support_int64_atomics = host_caps.int64_atomics;
    profile.support_descriptor_aliasing = host_caps.descriptor_aliasing;
    Shader::Backend::Bindings bindings;
    Emitted emitted{.uses_int64_bit_atomics = program.info.uses_int64_bit_atomics,
                    .storage_buffers = program.info.storage_buffers_descriptors.size()};
    emitted.words = Shader::Backend::SPIRV::EmitSPIRV(profile, {}, program, bindings);
    return emitted;
}

std::size_t CountOpcode(const std::vector<u32>& words, spv::Op opcode) {
    std::size_t count = 0;
    for (std::size_t at = 5; at < words.size();) {
        const u32 length = words[at] >> 16;
        if (length == 0) {
            break;
        }
        if ((words[at] & 0xFFFF) == static_cast<u32>(opcode)) {
            ++count;
        }
        at += length;
    }
    return count;
}

/// Whether an opcode's operands start with a result type and a result id.
bool HasResultType(u32 opcode) {
    return opcode == 1 || (opcode >= 43 && opcode <= 46) || opcode == 55 || opcode == 57 ||
           opcode == 61 || opcode == 65 || (opcode >= 79 && opcode <= 81) ||
           (opcode >= 109 && opcode <= 200) || (opcode >= 227 && opcode <= 245);
}

/// How many OpStores write a 64-bit integer, and how many a vector of two 32-bit integers.
std::pair<std::size_t, std::size_t> StoredTypes(const std::vector<u32>& words) {
    std::vector<u32> int64_types, uvec2_types, int32_types;
    std::vector<std::pair<u32, u32>> result_types;
    std::vector<u32> stored;
    for (std::size_t at = 5; at < words.size();) {
        const u32 length = words[at] >> 16;
        const u32 opcode = words[at] & 0xFFFF;
        if (length == 0) {
            break;
        }
        if (opcode == static_cast<u32>(spv::Op::OpTypeInt)) {
            (words[at + 2] == 64 ? int64_types : int32_types).push_back(words[at + 1]);
        } else if (opcode == static_cast<u32>(spv::Op::OpTypeVector) && words[at + 3] == 2 &&
                   std::ranges::find(int32_types, words[at + 2]) != int32_types.end()) {
            uvec2_types.push_back(words[at + 1]);
        } else if (opcode == static_cast<u32>(spv::Op::OpStore)) {
            stored.push_back(words[at + 2]);
        } else if (HasResultType(opcode) && length >= 3) {
            result_types.emplace_back(words[at + 2], words[at + 1]);
        }
        at += length;
    }
    std::size_t int64_stores = 0;
    std::size_t uvec2_stores = 0;
    for (const u32 object : stored) {
        const auto it = std::ranges::find(result_types, object, &std::pair<u32, u32>::first);
        if (it == result_types.end()) {
            continue;
        }
        int64_stores += std::ranges::find(int64_types, it->second) != int64_types.end() ? 1 : 0;
        uvec2_stores += std::ranges::find(uvec2_types, it->second) != uvec2_types.end() ? 1 : 0;
    }
    return {int64_stores, uvec2_stores};
}

} // Anonymous namespace

TEST_CASE("A 64-bit storage atomic exchange records the 64-bit view it uses",
          "[shader][spirv][storage]") {
    const Emitted emitted = Emit({});
    CHECK(emitted.storage_buffers == 1);
    CHECK(emitted.uses_int64_bit_atomics);
    CHECK(CountOpcode(emitted.words, spv::Op::OpAtomicExchange) == 1);
}

TEST_CASE("Without descriptor aliasing a 64-bit storage atomic exchange falls back",
          "[shader][spirv][storage]") {
    const Emitted emitted = Emit({.descriptor_aliasing = false});
    CHECK(emitted.storage_buffers == 1);
    CHECK(CountOpcode(emitted.words, spv::Op::OpAtomicExchange) == 0);
    CHECK_FALSE(emitted.words.empty());
}

TEST_CASE("Without 64-bit atomics a 64-bit storage atomic exchange stores two 32-bit words",
          "[shader][spirv][storage]") {
    const Emitted emitted = Emit({.int64_atomics = false});
    CHECK(emitted.storage_buffers == 1);
    CHECK(CountOpcode(emitted.words, spv::Op::OpAtomicExchange) == 0);
    const auto [int64_stores, uvec2_stores] = StoredTypes(emitted.words);
    CHECK(int64_stores == 0);
    CHECK(uvec2_stores >= 1);
}

TEST_CASE("Without 64-bit integers or descriptor aliasing the lowered exchange falls back",
          "[shader][spirv][storage]") {
    const Emitted emitted = Emit({.int64 = false, .int64_atomics = false,
                                  .descriptor_aliasing = false});
    CHECK(emitted.storage_buffers == 1);
    CHECK_FALSE(emitted.uses_int64_bit_atomics);
    CHECK_FALSE(emitted.words.empty());
}
