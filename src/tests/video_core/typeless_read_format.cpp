// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <spirv/unified1/spirv.hpp11>

#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/ir_opt/passes.h"
#include "shader_recompiler/typeless_read_format.h"

namespace {
using namespace Shader;

class TypelessReadEnvironment final : public Environment {
public:
    explicit TypelessReadEnvironment(TexturePixelFormat format_) : format{format_} {
        stage = Stage::Compute;
    }
    TexturePixelFormat format;

    u64 ReadInstruction(u32) override { throw LogicError("Unexpected instruction read"); }
    u32 ReadCbufValue(u32 index, u32 offset) override {
        REQUIRE(index == 0);
        REQUIRE(offset == 0x264);
        return 0x99;
    }
    TextureType ReadTextureType(u32) override { return TextureType::Color2D; }
    TexturePixelFormat ReadTexturePixelFormat(u32) override { return format; }
    bool IsTexturePixelFormatInteger(u32) override {
        switch (format) {
        case TexturePixelFormat::A8B8G8R8_UINT:
        case TexturePixelFormat::R32_UINT:
        case TexturePixelFormat::R16G16_UINT:
            return true;
        default:
            return false;
        }
    }
    u32 ReadViewportTransformState() override { return 1; }
    u32 TextureBoundBuffer() const override { return 0; }
    u32 LocalMemorySize() const override { return 0; }
    u32 SharedMemorySize() const override { return 0; }
    std::array<u32, 3> WorkgroupSize() const override { return {32, 1, 1}; }
    bool HasHLEMacroState() const override { return false; }
    std::optional<ReplaceConstant> GetReplaceConstBuffer(u32, u32) override { return std::nullopt; }
    void Dump(u64, u64) override {}
};

struct Translated {
    std::optional<TexturePixelFormat> read_format;
    std::vector<u32> spirv;
};

Translated Translate(TexturePixelFormat format, bool formatless_reads, bool extended_formats) {
    ObjectPool<IR::Inst> pool;
    IR::Block block{pool};
    IR::Program program;
    program.stage = Stage::Compute;
    program.workgroup_size = {32, 1, 1};
    program.blocks = {&block};
    program.post_order_blocks = {&block};
    program.syntax_list = {{{.block = &block}, IR::AbstractSyntaxNode::Type::Block},
                           {{}, IR::AbstractSyntaxNode::Type::Return}};
    IR::IREmitter ir{block};
    IR::TextureInstInfo flags{};
    flags.type.Assign(TextureType::Color2D);
    flags.image_format.Assign(ImageFormat::Typeless);
    static_cast<void>(
        ir.ImageRead(ir.Imm32(0x264), ir.CompositeConstruct(ir.Imm32(1), ir.Imm32(2)), flags));

    TypelessReadEnvironment env{format};
    HostTranslateInfo host;
    host.needs_typeless_read_formats = !formatless_reads;
    host.support_storage_image_extended_formats = extended_formats;
    host.ApplyDescriptorLimitPolicy();
    Optimization::TexturePass(env, program, host);
    Optimization::CollectShaderInfoPass(env, program);
    REQUIRE(program.info.image_descriptors.size() == 1);
    REQUIRE(program.info.image_descriptors.front().format == ImageFormat::Typeless);

    Profile profile{};
    profile.supported_spirv = 0x00010300;
    profile.support_typeless_image_loads = formatless_reads;
    return {program.info.image_descriptors.front().read_format,
            Backend::SPIRV::EmitSPIRV(profile, program)};
}

std::vector<std::vector<u32>> Instructions(const std::vector<u32>& code, spv::Op opcode) {
    std::vector<std::vector<u32>> result;
    for (size_t i = 5; i < code.size();) {
        const u32 count{code[i] >> 16};
        REQUIRE(count > 0);
        REQUIRE(i + count <= code.size());
        if ((code[i] & 0xffff) == static_cast<u32>(opcode)) {
            result.emplace_back(code.begin() + i + 1, code.begin() + i + count);
        }
        i += count;
    }
    return result;
}

bool HasCapability(const std::vector<u32>& spirv, spv::Capability capability) {
    for (const auto& op : Instructions(spirv, spv::Op::OpCapability)) {
        if (op.at(0) == static_cast<u32>(capability)) {
            return true;
        }
    }
    return false;
}

spv::ImageFormat StorageImageFormat(const std::vector<u32>& spirv) {
    std::optional<spv::ImageFormat> format;
    for (const auto& op : Instructions(spirv, spv::Op::OpTypeImage)) {
        if (op.at(6) == 2) {
            REQUIRE_FALSE(format);
            format = static_cast<spv::ImageFormat>(op.at(7));
        }
    }
    REQUIRE(format);
    return *format;
}
} // namespace

TEST_CASE("Typeless reads declare the bound image's format without formatless reads",
          "[video_core][typeless_read_format]") {
    struct Case {
        TexturePixelFormat bound;
        TexturePixelFormat declared;
        spv::ImageFormat spirv;
        bool extended;
    };
    constexpr std::array cases{
        Case{TexturePixelFormat::A8B8G8R8_UNORM, TexturePixelFormat::A8B8G8R8_UNORM,
             spv::ImageFormat::Rgba8, false},
        Case{TexturePixelFormat::A8B8G8R8_SRGB, TexturePixelFormat::A8B8G8R8_UNORM,
             spv::ImageFormat::Rgba8, false},
        Case{TexturePixelFormat::A8B8G8R8_UINT, TexturePixelFormat::A8B8G8R8_UINT,
             spv::ImageFormat::Rgba8ui, false},
        Case{TexturePixelFormat::R16G16B16X16_FLOAT, TexturePixelFormat::R16G16B16A16_FLOAT,
             spv::ImageFormat::Rgba16f, false},
        Case{TexturePixelFormat::R32_UINT, TexturePixelFormat::R32_UINT, spv::ImageFormat::R32ui,
             false},
        Case{TexturePixelFormat::B10G11R11_FLOAT, TexturePixelFormat::B10G11R11_FLOAT,
             spv::ImageFormat::R11fG11fB10f, true},
        Case{TexturePixelFormat::R16G16_UINT, TexturePixelFormat::R16G16_UINT,
             spv::ImageFormat::Rg16ui, true},
        Case{TexturePixelFormat::R8_UNORM, TexturePixelFormat::R8_UNORM, spv::ImageFormat::R8,
             true},
    };
    for (const Case& test : cases) {
        CAPTURE(test.bound);
        const auto translated{Translate(test.bound, false, true)};
        REQUIRE(translated.read_format == test.declared);
        CHECK(StorageImageFormat(translated.spirv) == test.spirv);
        CHECK(Instructions(translated.spirv, spv::Op::OpImageRead).size() == 1);
        CHECK_FALSE(HasCapability(translated.spirv, spv::Capability::StorageImageReadWithoutFormat));
        CHECK(HasCapability(translated.spirv, spv::Capability::StorageImageExtendedFormats) ==
              test.extended);
        CHECK(IsExtendedStorageFormat(test.declared) == test.extended);
    }
}

TEST_CASE("Typeless reads stay null without a declarable format",
          "[video_core][typeless_read_format]") {
    for (const auto& [bound, extended_formats] :
         {std::pair{TexturePixelFormat::B8G8R8A8_UNORM, true},
          std::pair{TexturePixelFormat::R5G6B5_UNORM, true},
          std::pair{TexturePixelFormat::R16G16_FLOAT, false}}) {
        CAPTURE(bound, extended_formats);
        const auto translated{Translate(bound, false, extended_formats)};
        CHECK_FALSE(translated.read_format);
        CHECK(StorageImageFormat(translated.spirv) == spv::ImageFormat::Unknown);
        CHECK(Instructions(translated.spirv, spv::Op::OpImageRead).empty());
        CHECK_FALSE(HasCapability(translated.spirv, spv::Capability::StorageImageReadWithoutFormat));
    }
}

TEST_CASE("Hosts with formatless reads keep typeless reads unformatted",
          "[video_core][typeless_read_format]") {
    const auto translated{Translate(TexturePixelFormat::A8B8G8R8_UNORM, true, true)};
    CHECK_FALSE(translated.read_format);
    CHECK(StorageImageFormat(translated.spirv) == spv::ImageFormat::Unknown);
    CHECK(Instructions(translated.spirv, spv::Op::OpImageRead).size() == 1);
    CHECK(HasCapability(translated.spirv, spv::Capability::StorageImageReadWithoutFormat));
}
