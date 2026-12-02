// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <memory>

#include <catch2/catch_test_macros.hpp>

#include "video_core/texture_cache/clear_targets.h"

namespace {

using Tegra::Engines::Maxwell3D;
using VideoCommon::ClearAnySlot;
using VideoCommon::ClearDepthSlot;
using VideoCommon::ClearWritesFirstLayer;
using VideoCommon::ClearWritesTarget;
using VideoCore::Surface::PixelFormat;

constexpr GPUVAddr ColorAddress = 0x100000;
constexpr GPUVAddr OtherColorAddress = 0x200000;
constexpr GPUVAddr DepthAddress = 0x300000;
constexpr PixelFormat Color = PixelFormat::A8B8G8R8_UNORM;
constexpr PixelFormat Depth = PixelFormat::D32_FLOAT;
constexpr PixelFormat DepthStencil = PixelFormat::D24_UNORM_S8_UINT;
constexpr PixelFormat Stencil = PixelFormat::S8_UINT;

// Two colour targets mapped to themselves and a depth-stencil target, no clear set up yet.
std::unique_ptr<Maxwell3D::Regs> BoundTargets() {
    auto regs = std::make_unique<Maxwell3D::Regs>();
    regs->rt_control.count.Assign(2);
    regs->rt_control.target0.Assign(0);
    regs->rt_control.target1.Assign(1);
    regs->rt[0].address_low = static_cast<u32>(ColorAddress);
    regs->rt[1].address_low = static_cast<u32>(OtherColorAddress);
    regs->zeta_enable = 1;
    regs->zeta.address_low = static_cast<u32>(DepthAddress);
    regs->stencil_front_mask = 0xFF;
    return regs;
}

void ClearColor(Maxwell3D::Regs& regs, u32 target) {
    regs.clear_surface.R.Assign(1);
    regs.clear_surface.G.Assign(1);
    regs.clear_surface.B.Assign(1);
    regs.clear_surface.A.Assign(1);
    regs.clear_surface.RT.Assign(target);
}

} // Anonymous namespace

TEST_CASE("A colour clear writes only the target it names", "[video_core][texture_cache]") {
    const auto regs = BoundTargets();
    ClearColor(*regs, 0);
    CHECK(ClearWritesTarget(*regs, Color, ColorAddress, 0));
    CHECK(ClearWritesTarget(*regs, Color, ColorAddress, ClearAnySlot));
    // The other colour target and the depth target are bound, but not written.
    CHECK_FALSE(ClearWritesTarget(*regs, Color, OtherColorAddress, 1));
    CHECK_FALSE(ClearWritesTarget(*regs, DepthStencil, DepthAddress, ClearDepthSlot));
    // The named target's address, seen at another slot, is not the named target.
    CHECK_FALSE(ClearWritesTarget(*regs, Color, ColorAddress, 1));
    ClearColor(*regs, 1);
    CHECK(ClearWritesTarget(*regs, Color, OtherColorAddress, 1));
    CHECK_FALSE(ClearWritesTarget(*regs, Color, ColorAddress, 0));
}

TEST_CASE("A colour clear writes nothing through a remapped or unbound target",
          "[video_core][texture_cache]") {
    auto regs = BoundTargets();
    ClearColor(*regs, 0);
    regs->rt_control.target0.Assign(1);
    CHECK_FALSE(ClearWritesTarget(*regs, Color, ColorAddress, 0));
    regs = BoundTargets();
    ClearColor(*regs, 1);
    regs->rt_control.count.Assign(1);
    CHECK_FALSE(ClearWritesTarget(*regs, Color, OtherColorAddress, 1));
}

TEST_CASE("A colour clear with a channel masked does not write the target whole",
          "[video_core][texture_cache]") {
    for (int channel = 0; channel < 4; ++channel) {
        const auto regs = BoundTargets();
        ClearColor(*regs, 0);
        auto& surface = regs->clear_surface;
        switch (channel) {
        case 0:
            surface.R.Assign(0);
            break;
        case 1:
            surface.G.Assign(0);
            break;
        case 2:
            surface.B.Assign(0);
            break;
        default:
            surface.A.Assign(0);
            break;
        }
        CHECK_FALSE(ClearWritesTarget(*regs, Color, ColorAddress, 0));
    }
}

TEST_CASE("A depth or stencil clear writes the depth target by its aspects",
          "[video_core][texture_cache]") {
    const auto regs = BoundTargets();
    regs->clear_surface.Z.Assign(1);
    CHECK(ClearWritesTarget(*regs, Depth, DepthAddress, ClearDepthSlot));
    // Not at another address, nor at a colour slot.
    CHECK_FALSE(ClearWritesTarget(*regs, Depth, ColorAddress, ClearDepthSlot));
    CHECK_FALSE(ClearWritesTarget(*regs, Depth, DepthAddress, 0));
    // A combined target needs its stencil written too, and a stencil one needs nothing else.
    CHECK_FALSE(ClearWritesTarget(*regs, DepthStencil, DepthAddress, ClearDepthSlot));
    CHECK_FALSE(ClearWritesTarget(*regs, Stencil, DepthAddress, ClearDepthSlot));
    regs->clear_surface.S.Assign(1);
    CHECK(ClearWritesTarget(*regs, DepthStencil, DepthAddress, ClearDepthSlot));
    CHECK(ClearWritesTarget(*regs, Stencil, DepthAddress, ClearDepthSlot));
    // S without Z writes a stencil target, not a depth or a combined one.
    regs->clear_surface.Z.Assign(0);
    CHECK(ClearWritesTarget(*regs, Stencil, DepthAddress, ClearDepthSlot));
    CHECK_FALSE(ClearWritesTarget(*regs, Depth, DepthAddress, ClearDepthSlot));
    CHECK_FALSE(ClearWritesTarget(*regs, DepthStencil, DepthAddress, ClearDepthSlot));
    // A depth clear writes no colour target.
    CHECK_FALSE(ClearWritesTarget(*regs, Color, ColorAddress, 0));
    // Without a depth target bound, nothing at its address is one.
    regs->clear_surface.Z.Assign(1);
    regs->zeta_enable = 0;
    CHECK_FALSE(ClearWritesTarget(*regs, DepthStencil, DepthAddress, ClearDepthSlot));
}

TEST_CASE("A stencil clear writes the whole stencil only with the mask's eight bits set",
          "[video_core][texture_cache]") {
    const auto regs = BoundTargets();
    regs->clear_surface.S.Assign(1);
    const auto writes = [&](u32 mask) {
        regs->stencil_front_mask = mask;
        return ClearWritesTarget(*regs, Stencil, DepthAddress, ClearDepthSlot);
    };
    CHECK(writes(0xFF));
    CHECK(writes(0x1FF));
    // OpenGL's clear writes no stencil bits through a mask of 0.
    CHECK_FALSE(writes(0));
    CHECK_FALSE(writes(0x0F));
    CHECK_FALSE(writes(0x7F));
    CHECK_FALSE(writes(0x100));
}

TEST_CASE("A clear writes a target's first layer only from layer 0 and with a layer to write",
          "[video_core][texture_cache]") {
    const auto regs = BoundTargets();
    CHECK(ClearWritesFirstLayer(*regs, 1));
    CHECK_FALSE(ClearWritesFirstLayer(*regs, 0));
    regs->clear_surface.layer.Assign(1);
    CHECK_FALSE(ClearWritesFirstLayer(*regs, 1));
}
