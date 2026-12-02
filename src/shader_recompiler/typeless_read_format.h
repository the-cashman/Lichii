// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include "shader_recompiler/shader_info.h"

namespace Shader {

/// True for the formats SPIR-V declares only with StorageImageExtendedFormats.
constexpr bool IsExtendedStorageFormat(TexturePixelFormat format) {
    switch (format) {
    case TexturePixelFormat::A8B8G8R8_UNORM:
    case TexturePixelFormat::A8B8G8R8_SNORM:
    case TexturePixelFormat::A8B8G8R8_UINT:
    case TexturePixelFormat::A8B8G8R8_SINT:
    case TexturePixelFormat::R16G16B16A16_FLOAT:
    case TexturePixelFormat::R16G16B16A16_UINT:
    case TexturePixelFormat::R16G16B16A16_SINT:
    case TexturePixelFormat::R32G32B32A32_FLOAT:
    case TexturePixelFormat::R32G32B32A32_UINT:
    case TexturePixelFormat::R32G32B32A32_SINT:
    case TexturePixelFormat::R32_FLOAT:
    case TexturePixelFormat::R32_UINT:
    case TexturePixelFormat::R32_SINT:
        return false;
    default:
        return true;
    }
}

/// The format a typeless image read declares on a host without formatless storage image reads:
/// that of the image bound when the shader was translated, sRGB read as UNORM since storage
/// images have no sRGB. Empty when SPIR-V has no such format (BGRA, packed 16-bit, compressed,
/// depth) or it is an extended format the host doesn't support.
constexpr std::optional<TexturePixelFormat> TypelessReadFormat(TexturePixelFormat bound,
                                                               bool extended_formats) {
    TexturePixelFormat format{bound};
    switch (bound) {
    case TexturePixelFormat::A8B8G8R8_SRGB:
        format = TexturePixelFormat::A8B8G8R8_UNORM;
        break;
    case TexturePixelFormat::R16G16B16X16_FLOAT:
        format = TexturePixelFormat::R16G16B16A16_FLOAT;
        break;
    case TexturePixelFormat::A8B8G8R8_UNORM:
    case TexturePixelFormat::A8B8G8R8_SNORM:
    case TexturePixelFormat::A8B8G8R8_UINT:
    case TexturePixelFormat::A8B8G8R8_SINT:
    case TexturePixelFormat::A2B10G10R10_UNORM:
    case TexturePixelFormat::A2B10G10R10_UINT:
    case TexturePixelFormat::B10G11R11_FLOAT:
    case TexturePixelFormat::R16G16B16A16_FLOAT:
    case TexturePixelFormat::R16G16B16A16_UNORM:
    case TexturePixelFormat::R16G16B16A16_SNORM:
    case TexturePixelFormat::R16G16B16A16_UINT:
    case TexturePixelFormat::R16G16B16A16_SINT:
    case TexturePixelFormat::R32G32B32A32_FLOAT:
    case TexturePixelFormat::R32G32B32A32_UINT:
    case TexturePixelFormat::R32G32B32A32_SINT:
    case TexturePixelFormat::R32G32_FLOAT:
    case TexturePixelFormat::R32G32_UINT:
    case TexturePixelFormat::R32G32_SINT:
    case TexturePixelFormat::R16G16_FLOAT:
    case TexturePixelFormat::R16G16_UNORM:
    case TexturePixelFormat::R16G16_SNORM:
    case TexturePixelFormat::R16G16_UINT:
    case TexturePixelFormat::R16G16_SINT:
    case TexturePixelFormat::R8G8_UNORM:
    case TexturePixelFormat::R8G8_SNORM:
    case TexturePixelFormat::R8G8_UINT:
    case TexturePixelFormat::R8G8_SINT:
    case TexturePixelFormat::R32_FLOAT:
    case TexturePixelFormat::R32_UINT:
    case TexturePixelFormat::R32_SINT:
    case TexturePixelFormat::R16_FLOAT:
    case TexturePixelFormat::R16_UNORM:
    case TexturePixelFormat::R16_SNORM:
    case TexturePixelFormat::R16_UINT:
    case TexturePixelFormat::R16_SINT:
    case TexturePixelFormat::R8_UNORM:
    case TexturePixelFormat::R8_SNORM:
    case TexturePixelFormat::R8_UINT:
    case TexturePixelFormat::R8_SINT:
        break;
    default:
        return std::nullopt;
    }
    if (IsExtendedStorageFormat(format) && !extended_formats) {
        return std::nullopt;
    }
    return format;
}

} // namespace Shader
