// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "video_core/engines/maxwell_3d.h"
#include "video_core/renderer_vulkan/vertex_bind_tracker.h"

namespace {

using Attribute = Tegra::Engines::Maxwell3D::Regs::VertexAttribute;
using Vulkan::VertexBindTracker;
using Vulkan::VertexBuffersRead;

Attribute MakeAttribute(u32 buffer, bool constant) {
    Attribute attribute{};
    attribute.buffer.Assign(buffer);
    attribute.constant.Assign(constant ? 1 : 0);
    return attribute;
}

} // namespace

TEST_CASE("Vertex buffers read come from loaded non-constant attributes",
          "[video_core][vertex_bind_tracker]") {
    std::array<Attribute, 32> attributes{};
    attributes[0] = MakeAttribute(0, false);
    attributes[1] = MakeAttribute(3, false);
    attributes[2] = MakeAttribute(5, true);
    attributes[3] = MakeAttribute(7, false);
    attributes[4] = MakeAttribute(31, false);

    REQUIRE(VertexBuffersRead(attributes, 0b11111, 32) == ((1U << 0) | (1U << 3) | (1U << 7) | (1U << 31)));
    // Attribute 3 isn't loaded and attribute 2 is constant.
    REQUIRE(VertexBuffersRead(attributes, 0b00110, 32) == (1U << 3));
    // Buffers past the device's bindings aren't read.
    REQUIRE(VertexBuffersRead(attributes, 0b10000, 16) == 0);
    REQUIRE(VertexBuffersRead(attributes, 0, 32) == 0);
}

TEST_CASE("A draw first in its command buffer misses the buffers bound in the one before",
          "[video_core][vertex_bind_tracker]") {
    VertexBindTracker tracker;
    const u32 reads = (1U << 0) | (1U << 4);
    REQUIRE(tracker.Missing(1, reads) == reads);

    tracker.Note(1, 0, 2);
    REQUIRE(tracker.Bound(1) == 0b11);
    REQUIRE(tracker.Missing(1, reads) == (1U << 4));
    tracker.Note(1, 4, 1);
    REQUIRE(tracker.Missing(1, reads) == 0);

    // A submit: nothing recorded in tick 1 is bound in tick 2.
    REQUIRE(tracker.Bound(2) == 0);
    REQUIRE(tracker.Missing(2, reads) == reads);
    tracker.Note(2, 4, 1);
    REQUIRE(tracker.Missing(2, reads) == (1U << 0));
    REQUIRE(tracker.Bound(1) == 0);
}

TEST_CASE("Bindings past the last vertex buffer are dropped", "[video_core][vertex_bind_tracker]") {
    VertexBindTracker tracker;
    tracker.Note(7, 30, 4);
    REQUIRE(tracker.Bound(7) == ((1U << 30) | (1U << 31)));
    tracker.Note(7, 32, 1);
    REQUIRE(tracker.Bound(7) == ((1U << 30) | (1U << 31)));
}
