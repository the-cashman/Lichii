// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cmath>
#include <optional>
#include <string_view>
#include <utility>
#include "common/common_types.h"
#include "video_core/textures/texture.h"

namespace VideoCommon::FireEmblemUpscale {

constexpr u64 ProgramId = 0x04007EF01F8AE000ULL;
// NativeProgramKey of the captured DLSS final output pass, not its lowered shader hash.
constexpr u64 OutputProgramKey = 0x14b4222bbe23abeeULL;
constexpr u64 PrepassProgramKey = 0x4cbf6eff32525aecULL;
// The prepass of other game versions, with the same output pass (#450): a shader dump of 1.0.0
// has this one and not PrepassProgramKey.
constexpr u64 PrepassProgramKeyV111 = 0x5e8d8dc58bed8ba4ULL;
constexpr u64 StarFoxProgramId = 0x0400E88025B1A000ULL;
constexpr u64 StarFoxPrepassProgramKey = 0xd686ca0b9fad9e6dULL;
constexpr u64 StarFoxCutscenePrepassProgramKey = 0xebab31dd6f0fc08dULL;
constexpr u64 StarFoxOutputProgramKey = 0x7d3764ff101bec27ULL;
// The game's own upscale to 3840x2160: one sampled image, one stored A8B8G8R8 sRGB image, every
// frame (gameplay and cutscenes). One program per ratio: 2x from 1920x1080 (translated
// a2884a1f4cd841e7) and 1.5x from 2560x1440 (render.resolution_scale_console 0.6667, translated
// b2dc199d950e9440).
constexpr u64 StarFoxUpscaleProgramKey = 0x4027797e061f5eb4ULL;
constexpr u64 StarFoxUpscale1440ProgramKey = 0x3ce869c4af978538ULL;

constexpr bool IsStarFoxUpscale(u64 key) {
    return key == StarFoxUpscaleProgramKey || key == StarFoxUpscale1440ProgramKey;
}
constexpr u64 DuskbloodsProgramId = 0x0400D1D02399A000ULL;
constexpr u64 DuskbloodsPrepassProgramKey = 0xe5efe04581720f15ULL;
constexpr u64 DuskbloodsOutputProgramKey = 0x50e47e31c31fc1f8ULL;
// Fast Fusion's race network: two dispatches of one shader. The prepass's constants give the
// colour at OutputColorInputOffset, with depth and motion vectors in the next two texture
// handles, and the jitter at FastFusionJitterOffset (the previous frame's is 8 bytes before it).
constexpr u64 FastFusionProgramId = 0x040041E0212AE000ULL;
constexpr u64 FastFusionPrepassProgramKey = 0x7a06618494a29bcdULL;
constexpr u64 FastFusionOutputProgramKey = 0xd4ae33b8c2daa40dULL;
constexpr u32 FastFusionJitterOffset = 0x388;
// The output pass's input colour and output handles.
constexpr u32 FastFusionOutputInputOffset = 0x220;
constexpr u32 FastFusionOutputOffset = 0x26c;
constexpr u32 PrepassColorOffset = 0x278;
constexpr u32 JitterOffset = 0x1b0;
constexpr u32 OutputColorInputOffset = 0x328;
constexpr u32 OutputColorOffset = 0x348;
constexpr u32 RenderLastRowOffset = 0x394;
constexpr u32 RenderLastColumnOffset = 0x39c;

struct Passes {
    u64 prepass;
    u64 output;
    bool spatial_only;
    // The game renders a varying region of a target the size of the output, and the network's
    // constants give that region.
    bool render_region = false;
    u64 alternate_prepass{};
    /// The prepass's colour is at OutputColorInputOffset, with depth and motion vectors in the
    /// texture handles after it (Fast Fusion).
    bool adjacent_handles = false;

    /// Match either captured prepass; a zero alternate key means no alternate is configured.
    constexpr bool IsPrepass(u64 key) const {
        return key == prepass || (alternate_prepass != 0 && key == alternate_prepass);
    }
};

/// Return validated prepass/output fingerprints only for the supported game titles.
constexpr std::optional<Passes> CapturedPasses(u64 program_id) {
    if (program_id == ProgramId) {
        return Passes{PrepassProgramKey, OutputProgramKey, false, false, PrepassProgramKeyV111};
    }
    if (program_id == StarFoxProgramId) {
        return Passes{StarFoxPrepassProgramKey, StarFoxOutputProgramKey, true, false,
                      StarFoxCutscenePrepassProgramKey};
    }
    if (program_id == DuskbloodsProgramId) {
        return Passes{DuskbloodsPrepassProgramKey, DuskbloodsOutputProgramKey, false, true};
    }
    if (program_id == FastFusionProgramId) {
        return Passes{FastFusionPrepassProgramKey, FastFusionOutputProgramKey, false, false, 0,
                      true};
    }
    return std::nullopt;
}

struct JitterSample {
    GPUVAddr color{};
    u32 width{}, height{};
    std::array<f32, 2> offset{};
};

class FrameJitter {
public:
    void Capture(GPUVAddr color, u32 width, u32 height, std::array<f32, 2> offset) {
        sample.reset();
        if (color == 0 || width == 0 || height == 0 ||
            !std::isfinite(offset[0]) || !std::isfinite(offset[1]) ||
            std::abs(offset[0]) > 0.5f || std::abs(offset[1]) > 0.5f) {
            return;
        }
        sample = JitterSample{color, width, height, offset};
    }

    // Consume on every output attempt, even if its resources cannot be used.
    std::optional<JitterSample> Take() {
        return std::exchange(sample, std::nullopt);
    }

private:
    std::optional<JitterSample> sample;
};

inline bool UseReplacement(u64 program_id, u64 native_key, const char* option) {
    const auto passes = CapturedPasses(program_id);
    return passes && native_key == passes->output &&
           (option == nullptr || std::string_view{option} == "fsr" || std::string_view{option} == "dlss" ||
            std::string_view{option} == "spatial");
}

inline bool PlainImage(const Tegra::Texture::TICEntry& image) {
    using namespace Tegra::Texture;
    return (image.texture_type == TextureType::Texture2D ||
            image.texture_type == TextureType::Texture2DNoMipmap) && image.IsBlockLinear() &&
           image.Depth() == 1 && image.BaseLayer() == 0 &&
           image.max_mip_level == 0 && image.Address() != 0;
}

inline bool StarFoxColor(const Tegra::Texture::TICEntry& image,
                         Tegra::Texture::TextureFormat format,
                         Tegra::Texture::ComponentType component, bool srgb,
                         bool opaque_alpha = false) {
    using namespace Tegra::Texture;
    return PlainImage(image) && image.format == format && (image.srgb_conversion != 0) == srgb &&
           image.r_type == component && image.g_type == component &&
           image.b_type == component && image.a_type == component &&
           image.x_source == SwizzleSource::R && image.y_source == SwizzleSource::G &&
           image.z_source == SwizzleSource::B && (image.w_source == SwizzleSource::A ||
            (opaque_alpha && image.w_source == SwizzleSource::OneFloat)) &&
           image.res_min_mip_level == 0 && image.res_max_mip_level == 0 &&
           image.msaa_mode == MsaaMode::Msaa1x1 && image.block_width == 0 &&
           image.block_depth == 0 && image.is_sparse == 0;
}

inline bool ValidInput(const Tegra::Texture::TICEntry& input, bool spatial_only = false) {
    using namespace Tegra::Texture;
    if (spatial_only) {
        // The SDR colour, or the HDR mode's B10G11R11 colour, whose alpha is read as one.
        return StarFoxColor(input, TextureFormat::A8B8G8R8, ComponentType::UNORM, true) ||
               StarFoxColor(input, TextureFormat::B10G11R11, ComponentType::FLOAT, false, true);
    }
    return input.format == TextureFormat::B10G11R11 && input.IsBlockLinear();
}

inline bool ValidPair(const Tegra::Texture::TICEntry& input,
                      const Tegra::Texture::TICEntry& output, bool spatial_only = false) {
    using namespace Tegra::Texture;
    if (spatial_only) {
        return ValidInput(input, true) &&
               StarFoxColor(output, TextureFormat::R16G16B16A16, ComponentType::FLOAT, false) &&
               input.Address() != output.Address() && input.Width() == output.Width() &&
               input.Height() == output.Height();
    }
    return PlainImage(input) && PlainImage(output) &&
           input.format == TextureFormat::B10G11R11 && output.format == TextureFormat::B10G11R11 &&
           input.Address() != output.Address() && output.Width() > input.Width() &&
           output.Height() > input.Height();
}

// A successful substitute dispatch, not a shader rejection. Never cache it as a failure.
struct DispatchReplaced {};

} // namespace VideoCommon::FireEmblemUpscale
