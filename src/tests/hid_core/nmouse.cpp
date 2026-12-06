// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>

#include <catch2/catch_test_macros.hpp>

#include "hid_core/resources/mouse/nmouse.h"

TEST_CASE("Nmouse exposes only the selected Joy-Con and merged pointer", "[hid][nmouse]") {
    using namespace Service::HID::NmouseWire;
    const auto read = []<typename T>(const std::vector<u8>& bytes, std::size_t offset) {
        T value{};
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        return value;
    };

    for (const bool left : {false, true}) {
        const auto layout = MakeLayout(left);
        REQUIRE(layout.size() == 0x8e69);
        CHECK(read.operator()<HandleEntry>(layout, 0x0).valid == 1);
        CHECK(read.operator()<HandleEntry>(layout, 0x10).valid == 1);
        CHECK(read.operator()<HandleEntry>(layout, 0x20).valid == 0);
        CHECK(read.operator()<Info>(layout, 0x8c40).type_set == (left ? 2u : 4u));
        CHECK(read.operator()<Info>(layout, 0x8c40).npad_id_valid == 1);
        CHECK(read.operator()<Info>(layout, 0x8c5c).type_set == 1);
        CHECK(read.operator()<Info>(layout, 0x8c5c).npad_id_valid == 0);
        const auto lifo = read.operator()<DeviceLifo>(layout, 0x220);
        CHECK(lifo.total_buffer_count == 17);
        CHECK(lifo.buffer_count == 0);
    }
}

TEST_CASE("Nmouse publishes positions and stationary clicks only while active", "[hid][nmouse]") {
    using namespace Service::HID::NmouseWire;
    Pointer pointer{};
    pointer.SetRange(1280, 720);

    const auto active = pointer.Sample(0.25f, 0.5f, false, false, true);
    CHECK(active.sampling_number == 1);
    CHECK(active.x == 320);
    CHECK(active.y == 360);
    CHECK(active.width == 1280);
    CHECK(active.height == 720);
    CHECK(active.attributes == 3);

    const auto click = pointer.Sample(0.25f, 0.5f, true, false, true);
    CHECK(click.sampling_number == 2);
    CHECK(click.attributes == 3);
    CHECK(click.buttons == 1);
    CHECK(click.wheel_x == 0);
    CHECK(click.wheel_y == 0);

    const auto unfocused = pointer.Sample(0.25f, 0.5f, true, true, false);
    CHECK(unfocused.sampling_number == 3);
    CHECK(unfocused.attributes == 0);
    CHECK(unfocused.buttons == 0);
    const auto focused = pointer.Sample(1.5f, -0.5f, false, true, true);
    CHECK(focused.x == 1280);
    CHECK(focused.y == 0);
    CHECK(focused.buttons == 2);
}

TEST_CASE("Nmouse guest positioning reanchors desktop movement", "[hid][nmouse]") {
    using namespace Service::HID::NmouseWire;
    Pointer pointer{};
    pointer.SetRange(1280, 720);
    pointer.SetPosition(640, 360);
    const auto first = pointer.Sample(0.25f, 0.25f, false, false, true);
    CHECK(first.x == 640);
    CHECK(first.y == 360);
    const auto moved = pointer.Sample(0.5f, 0.5f, true, false, true);
    CHECK(moved.x == 960);
    CHECK(moved.y == 540);
    CHECK(moved.buttons == 1);

    pointer.SetPosition(-50, 1000);
    const auto clamped = pointer.Sample(0.5f, 0.5f, false, false, true);
    CHECK(clamped.x == 0);
    CHECK(clamped.y == 720);
    const auto at_edge = pointer.Sample(0.0f, 1.0f, false, false, true);
    CHECK(at_edge.x == 0);
    CHECK(at_edge.y == 720);
    const auto inside = pointer.Sample(0.25f, 0.75f, false, false, true);
    CHECK(inside.x == 320);
    CHECK(inside.y == 540);

    pointer.Sample(0.5f, 0.5f, false, false, false);
    const auto refocused = pointer.Sample(1.0f, 0.0f, false, false, true);
    CHECK(refocused.x == inside.x);
    CHECK(refocused.y == inside.y);
}

TEST_CASE("Nmouse keeps both edges reachable after an off-center reanchor", "[hid][nmouse]") {
    using namespace Service::HID::NmouseWire;
    Pointer pointer{};
    pointer.SetRange(1280, 720);
    pointer.SetPosition(640, 360);
    const auto first = pointer.Sample(0.9f, 0.1f, false, false, true);
    CHECK(first.x == 640);
    CHECK(first.y == 360);
    const auto lower_right = pointer.Sample(1.0f, 1.0f, false, false, true);
    CHECK(lower_right.x == 1280);
    CHECK(lower_right.y == 720);
    const auto upper_left = pointer.Sample(0.0f, 0.0f, false, false, true);
    CHECK(upper_left.x == 0);
    CHECK(upper_left.y == 0);
}

TEST_CASE("Nmouse uses the selected Joy-Con shoulder buttons", "[hid][nmouse]") {
    using Core::HID::NpadButton;
    using Service::HID::NmouseWire::GetNpadButtons;
    CHECK(GetNpadButtons(true, false, false) == NpadButton::R);
    CHECK(GetNpadButtons(false, true, false) == NpadButton::ZR);
    CHECK(GetNpadButtons(true, false, true) == NpadButton::L);
    CHECK(GetNpadButtons(false, true, true) == NpadButton::ZL);
    CHECK(GetNpadButtons(false, false, false) == NpadButton::None);
}
