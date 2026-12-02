// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/surface.h"

namespace VideoCommon {

/// The slot of the depth target, after the colour targets' slots.
inline constexpr u32 ClearDepthSlot = Tegra::Engines::Maxwell3D::Regs::NumRenderTargets;
/// A target not known by slot: it is identified by its address alone.
inline constexpr u32 ClearAnySlot = ~0U;

/// Whether the clear set up in `regs`, writing `layer_count` layers, writes the first layer of
/// what is bound: clear_surface.layer 0 and at least one layer.
[[nodiscard]] inline bool ClearWritesFirstLayer(const Tegra::Engines::Maxwell3D::Regs& regs,
                                                u32 layer_count) {
    return regs.clear_surface.layer == 0 && layer_count != 0;
}

/// Whether the clear set up in `regs` writes every channel or aspect of the bound target at
/// `gpu_addr`, of `format`, bound at `slot` (a colour slot, ClearDepthSlot, or ClearAnySlot).
/// - A colour target is written only if it is the one the clear names (clear_surface.RT, mapped
///   to itself) with R, G, B and A all set. A format with fewer channels cleared with only its
///   own channels set is written whole too, but is not counted as written: a known conservative
///   case, which only keeps its upload.
/// - A depth target needs Z, a stencil one S with a full stencil mask, and a combined one both.
///   The mask is full when its 8 bits are set. A mask of 0 is not: OpenGL's clear honours it and
///   writes no stencil bits (Vulkan's clears the whole stencil then, a host quirk this does not
///   rely on; there it costs only an upload the clear overwrites).
/// It says nothing about the area the clear covers.
[[nodiscard]] inline bool ClearWritesTarget(const Tegra::Engines::Maxwell3D::Regs& regs,
                                            VideoCore::Surface::PixelFormat format,
                                            GPUVAddr gpu_addr, u32 slot) {
    using Tegra::Engines::Maxwell3D;
    const auto& surface = regs.clear_surface;
    const bool depth_slot = slot == ClearDepthSlot || slot == ClearAnySlot;
    const bool is_depth_target = depth_slot && regs.zeta_enable && regs.zeta.Address() == gpu_addr;
    const u32 stencil_mask = regs.stencil_front_mask;
    const bool full_stencil = surface.S && (stencil_mask & 0xFF) == 0xFF;
    switch (VideoCore::Surface::GetFormatType(format)) {
    case VideoCore::Surface::SurfaceType::ColorTexture: {
        // OpenGL clears draw buffer RT, which writes target rt_control.Map(RT).
        const u32 index = surface.RT;
        return surface.R && surface.G && surface.B && surface.A &&
               (slot == ClearAnySlot || slot == index) &&
               index < Maxwell3D::Regs::NumRenderTargets && index < regs.rt_control.count &&
               regs.rt_control.Map(index) == index && regs.rt[index].Address() == gpu_addr;
    }
    case VideoCore::Surface::SurfaceType::Depth:
        return is_depth_target && surface.Z;
    case VideoCore::Surface::SurfaceType::Stencil:
        return is_depth_target && full_stencil;
    case VideoCore::Surface::SurfaceType::DepthStencil:
        return is_depth_target && surface.Z && full_stencil;
    default:
        return false;
    }
}

} // namespace VideoCommon
