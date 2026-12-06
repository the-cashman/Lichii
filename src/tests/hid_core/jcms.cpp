// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstddef>
#include <cstring>
#include <optional>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "hid_core/frontend/emulated_devices.h"
#include "hid_core/resources/mouse/jcms.h"
#include "input_common/drivers/mouse.h"

namespace {

using namespace Service::HID;

TEST_CASE("Desktop JCMS places each hand without mirroring motion", "[hid][jcms]") {
    for (const auto hand : {JcmsHand::Left, JcmsHand::Right}) {
        DesktopJcms desktop;
        const auto selected = static_cast<std::size_t>(hand);
        const auto other = 1 - selected;

        const auto first = desktop.Sample({0.25f, 0.5f}, true, true, false, hand, 1280, 720);
        CHECK(first[0][selected].on_surface);
        CHECK(first[0][selected].dx == 0);
        CHECK(first[0][other].connected);
        CHECK_FALSE(first[0][other].on_surface);
        CHECK_FALSE(first[1][selected].connected);

        const auto move = desktop.Sample({0.5f, 0.25f}, true, true, false, hand, 1280, 720);
        CHECK(move[0][selected].dx == 320 * 4);
        CHECK(move[0][selected].dy == -180 * 4);
        CHECK_FALSE(move[0][other].on_surface);
        CHECK(move[0][other].dx == 0);
        CHECK(move[0][other].dy == 0);

        const auto stationary = desktop.Sample({0.5f, 0.25f}, true, true, true, hand, 1280, 720);
        CHECK(stationary[0][selected].on_surface);
        CHECK(stationary[0][selected].dx == 0);
        CHECK(stationary[0][other].on_surface);
        CHECK(stationary[0][other].dx == 0);

        const auto other_move = desktop.Sample({0.75f, 0.5f}, true, true, true, hand, 1280, 720);
        CHECK(other_move[0][selected].on_surface);
        CHECK(other_move[0][selected].dx == 0);
        CHECK(other_move[0][selected].dy == 0);
        CHECK(other_move[0][other].on_surface);
        CHECK(other_move[0][other].dx == 320 * 4);
        CHECK(other_move[0][other].dy == 180 * 4);

        const auto unfocused = desktop.Sample({0.8f, 0.9f}, true, false, true, hand, 1280, 720);
        CHECK_FALSE(unfocused[0][selected].on_surface);
        CHECK_FALSE(unfocused[0][other].on_surface);

        const auto returned = desktop.Sample({0.8f, 0.9f}, true, true, false, hand, 1280, 720);
        CHECK(returned[0][selected].dx == 0);
        CHECK(returned[0][selected].dy == 0);
        CHECK_FALSE(returned[0][other].on_surface);

        const auto resized = desktop.Sample({0.8f, 0.9f}, true, true, false, hand, 1920, 1080);
        CHECK(resized[0][selected].dx == 0);
        CHECK(resized[0][selected].dy == 0);

        const auto disconnected = desktop.Sample({0.8f, 0.9f}, false, true, true, hand, 1280, 720);
        CHECK_FALSE(disconnected[0][selected].connected);
        CHECK_FALSE(disconnected[0][other].connected);
    }
}

struct TransferMemory {
    JcmsTransferMemoryLayout layout{};
    std::vector<std::size_t> writes;
    std::optional<std::size_t> fail_offset;

    void Publish(JcmsPublisher& publisher, const JcmsInputs& inputs, u64 timestamp = 5000000) {
        writes.clear();
        publisher.Publish(inputs, timestamp, [this](std::size_t offset, const auto& value) {
            REQUIRE(offset + sizeof(value) <= sizeof(layout));
            writes.push_back(offset);
            if (fail_offset == offset) {
                return false;
            }
            std::memcpy(reinterpret_cast<u8*>(&layout) + offset, &value, sizeof(value));
            return true;
        });
    }

    template <typename T>
    T Read(std::size_t offset) const {
        T value;
        std::memcpy(&value, reinterpret_cast<const u8*>(&layout) + offset, sizeof(value));
        return value;
    }
};

TEST_CASE("JCMS publishes the entry before exposing the newest slot", "[hid][jcms]") {
    TransferMemory memory;
    JcmsPublisher publisher;
    JcmsInputs inputs{};
    inputs[7][1] = {.connected = true, .on_surface = true, .dx = -12, .dy = 35};

    constexpr std::size_t ring = 15 * 0x2c8;
    constexpr std::size_t entry = ring + 0x20 + 0x28;
    REQUIRE(sizeof(memory.layout) == 0x4000);
    REQUIRE(memory.Read<u64>(ring + 0x08) == 17);
    REQUIRE(memory.Read<u64>(ring + 0x10) == 0);
    REQUIRE(memory.Read<u64>(ring + 0x18) == 0);

    REQUIRE(publisher.SetStarted(0x107, true));
    memory.Publish(publisher, inputs);
    REQUIRE(memory.writes ==
            std::vector<std::size_t>{entry, entry + 0x08, entry, ring, ring + 0x10, ring + 0x18});
    REQUIRE(memory.Read<u64>(ring) == 5000000);
    REQUIRE(memory.Read<u64>(ring + 0x10) == 1);
    REQUIRE(memory.Read<u64>(ring + 0x18) == 1);
    REQUIRE(memory.Read<u64>(entry) == 2);
    REQUIRE(memory.Read<u64>(entry + 0x08) == 0);
    REQUIRE(memory.Read<u64>(entry + 0x10) == 1);
    REQUIRE(memory.Read<s32>(entry + 0x18) == -12);
    REQUIRE(memory.Read<s32>(entry + 0x1c) == 35);
    REQUIRE(memory.Read<u32>(entry + 0x20) == 3);
    REQUIRE(memory.Read<u32>(entry + 0x24) == 0);
    REQUIRE(memory.Read<u64>(16 * 0x2c8) == 0);
}

TEST_CASE("JCMS handles select one hand of one player", "[hid][jcms]") {
    TransferMemory memory;
    JcmsPublisher publisher;
    JcmsInputs inputs{};
    REQUIRE(GetJcmsRingIndex(0x001) == 2);
    REQUIRE(GetJcmsRingIndex(0x101) == 3);
    REQUIRE_FALSE(publisher.SetStarted(0x008, true));
    REQUIRE_FALSE(publisher.SetStarted(0x020, true));
    REQUIRE_FALSE(publisher.SetStarted(0x200, true));
    REQUIRE_FALSE(publisher.SetStarted(0x10000, true));
    memory.Publish(publisher, inputs);
    REQUIRE(memory.writes.empty());

    REQUIRE(publisher.SetStarted(0x001, true));
    REQUIRE(publisher.SetStarted(0x101, true));
    memory.Publish(publisher, inputs);
    REQUIRE(publisher.SetStarted(0x101, true));
    REQUIRE(publisher.SetStarted(0x001, false));
    memory.Publish(publisher, inputs);
    REQUIRE(memory.layout.rings[0].buffer_count == 0);
    REQUIRE(memory.layout.rings[1].buffer_count == 0);
    REQUIRE(memory.layout.rings[2].ReadCurrentEntry().state.sampling_number == 1);
    REQUIRE(memory.layout.rings[3].ReadCurrentEntry().state.sampling_number == 2);

    TransferMemory other_memory;
    JcmsPublisher other_publisher;
    REQUIRE(other_publisher.SetStarted(0x001, true));
    other_memory.Publish(other_publisher, inputs);
    REQUIRE(other_memory.layout.rings[2].ReadCurrentEntry().state.sampling_number == 1);
    REQUIRE(other_memory.layout.rings[3].buffer_count == 0);
}

TEST_CASE("JCMS contact is independent of movement and of the other hand", "[hid][jcms]") {
    TransferMemory memory;
    JcmsPublisher publisher;
    JcmsInputs inputs{};
    REQUIRE(publisher.SetStarted(0x000, true));
    REQUIRE(publisher.SetStarted(0x100, true));
    inputs[0] = {{{.connected = true, .on_surface = true, .dx = 8, .dy = 5},
                  {.connected = true, .on_surface = true, .dx = -4, .dy = 2}}};
    memory.Publish(publisher, inputs);
    const auto left = [&] { return memory.layout.rings[0].ReadCurrentEntry().state; };
    const auto right = [&] { return memory.layout.rings[1].ReadCurrentEntry().state; };
    REQUIRE(left().dx == 8);
    REQUIRE(left().dy == 5);
    REQUIRE(right().dx == -4);
    REQUIRE(right().dy == 2);

    inputs[0][0].on_surface = false;
    inputs[0][1].dx = 0;
    inputs[0][1].dy = 0;
    memory.Publish(publisher, inputs);
    REQUIRE(left().attributes == 1);
    REQUIRE(left().dx == 0);
    REQUIRE(left().dy == 0);
    REQUIRE(right().attributes == 3);
    REQUIRE(right().dx == 0);
    REQUIRE(right().dy == 0);

    inputs[0][0].on_surface = true;
    inputs[0][0].connected = false;
    memory.Publish(publisher, inputs);
    REQUIRE(left().attributes == 0);
    REQUIRE(left().dx == 0);
    REQUIRE(left().dy == 0);
    REQUIRE(right().attributes == 3);
}

TEST_CASE("JCMS keeps contiguous history through wraparound and an interrupted write",
          "[hid][jcms]") {
    TransferMemory memory;
    JcmsPublisher publisher;
    const JcmsInputs inputs{};
    REQUIRE(publisher.SetStarted(0x000, true));
    auto& ring = memory.layout.rings[0];
    for (int i = 0; i < 17; ++i) {
        memory.Publish(publisher, inputs);
    }
    REQUIRE(ring.buffer_tail == 0);
    REQUIRE(ring.buffer_count == 16);
    REQUIRE(ring.ReadCurrentEntry().state.sampling_number == 17);

    memory.fail_offset = 0x20 + 0x28 + 0x08;
    memory.Publish(publisher, inputs);
    REQUIRE(ring.buffer_tail == 0);
    REQUIRE(ring.buffer_count == 16);
    REQUIRE(ring.entries[1].sampling_number == 35);
    memory.fail_offset.reset();
    memory.Publish(publisher, inputs);
    REQUIRE(ring.buffer_tail == 1);
    REQUIRE(ring.buffer_count == 16);
    for (u64 age = 0; age < 16; ++age) {
        const auto& entry = ring.entries[(18 - age) % 17];
        REQUIRE(entry.state.sampling_number == 18 - age);
        REQUIRE(static_cast<u64>(entry.sampling_number) == (18 - age) * 2);
    }
}

TEST_CASE("JCMS publishes a stationary two-hand hold across ring wrap", "[hid][jcms]") {
    TransferMemory memory;
    JcmsPublisher publisher;
    REQUIRE(publisher.SetStarted(0x000, true));
    REQUIRE(publisher.SetStarted(0x100, true));
    DesktopJcms desktop;
    const auto inputs =
        desktop.Sample({0.5f, 0.5f}, true, true, true, JcmsHand::Right, 1920, 1080);
    for (u64 sample = 1; sample <= 101; ++sample) {
        memory.Publish(publisher, inputs, sample * 5'000'000);
    }
    for (const auto hand : {0, 1}) {
        const auto& ring = memory.layout.rings[hand];
        CHECK(ring.timestamp == 505'000'000);
        CHECK(ring.buffer_count == 16);
        CHECK(ring.ReadCurrentEntry().state.sampling_number == 101);
        for (u64 sample = 86; sample <= 101; ++sample) {
            const auto& entry = ring.entries[sample % 17];
            CHECK(static_cast<u64>(entry.sampling_number) == sample * 2);
            CHECK(entry.state.sampling_number == sample);
            CHECK(entry.state.attributes == 3);
            CHECK(entry.state.dx == 0);
            CHECK(entry.state.dy == 0);
        }
    }
}

TEST_CASE("Placed JCMS pose puts each Joy-Con on its rail", "[hid][jcms]") {
    for (const auto hand : {JcmsHand::Left, JcmsHand::Right}) {
        Core::HID::SixAxisSensorState state{};
        ApplyJcmsPlacedPose(state, hand);
        const auto& [x, y, z] = state.orientation;
        CHECK(state.accel[0] == (hand == JcmsHand::Left ? 1.0f : -1.0f));
        for (std::size_t axis = 0; axis < 3; ++axis) {
            CHECK(state.accel[axis] == -state.orientation[axis][2]);
        }
        CHECK(z[0] == x[1] * y[2] - x[2] * y[1]);
        CHECK(z[1] == x[2] * y[0] - x[0] * y[2]);
        CHECK(z[2] == x[0] * y[1] - x[1] * y[0]);
        CHECK(state.gyro.Length() == 0.0f);
        CHECK(state.attribute.is_connected);
    }
}

TEST_CASE("Desktop JCMS both-hands mode drives forward together and turns sideways",
          "[hid][jcms]") {
    for (const auto hand : {JcmsHand::Left, JcmsHand::Right}) {
        DesktopJcms desktop;
        const auto start = desktop.Sample({0.5f, 0.5f}, true, true, false, hand, 1000, 1000, true);
        CHECK(start[0][0].on_surface);
        CHECK(start[0][1].on_surface);
        CHECK(start[0][0].dy == 0);
        CHECK(start[0][1].dy == 0);

        const auto forward =
            desktop.Sample({0.5f, 0.4f}, true, true, false, hand, 1000, 1000, true);
        CHECK(forward[0][0].dy == -400);
        CHECK(forward[0][1].dy == -400);
        CHECK(forward[0][0].dx == 0);
        CHECK(forward[0][1].dx == 0);

        const auto right = desktop.Sample({0.55f, 0.4f}, true, true, false, hand, 1000, 1000, true);
        CHECK(right[0][0].dy == -200);
        CHECK(right[0][1].dy == 200);

        const auto single = desktop.Sample({0.6f, 0.4f}, true, true, false, hand, 1000, 1000);
        const auto selected = static_cast<std::size_t>(hand);
        CHECK(single[0][selected].on_surface);
        CHECK_FALSE(single[0][1 - selected].on_surface);
        CHECK(single[0][selected].dx == 0);
        CHECK(single[0][selected].dy == 0);
    }
}

TEST_CASE("JCMS both-hands mode follows the chosen mouse button", "[hid][jcms]") {
    Core::HID::MouseButton buttons{};
    buttons.back.Assign(1);
    CHECK(IsJcmsBothHandsHeld(buttons, JcmsBothHandsButton::MouseBack));
    CHECK_FALSE(IsJcmsBothHandsHeld(buttons, JcmsBothHandsButton::MouseForward));
    CHECK_FALSE(IsJcmsBothHandsHeld(buttons, JcmsBothHandsButton::MouseRight));
    buttons.raw = 0;
    buttons.right.Assign(1);
    CHECK(IsJcmsBothHandsHeld(buttons, JcmsBothHandsButton::MouseRight));
    CHECK_FALSE(IsJcmsBothHandsHeld(buttons, JcmsBothHandsButton::MouseBack));
    buttons.raw = 0;
    buttons.middle.Assign(1);
    CHECK_FALSE(IsJcmsBothHandsHeld(buttons, JcmsBothHandsButton::MouseBack));
}

TEST_CASE("Desktop JCMS relative motion keeps driving past the window edge", "[hid][jcms]") {
    DesktopJcms desktop;
    const Core::HID::MousePosition centre{0.5f, 0.5f};
    const auto motion = [](f64 x, f64 y) { return std::optional{std::array<f64, 2>{x, y}}; };
    desktop.Sample(centre, true, true, false, JcmsHand::Right, 1000, 1000, true, motion(0, 0));

    s64 left = 0;
    s64 right = 0;
    for (int step = 0; step < 10; ++step) {
        const auto inputs = desktop.Sample(centre, true, true, false, JcmsHand::Right, 1000, 1000,
                                           true, motion(0, -0.1));
        left += inputs[0][0].dy;
        right += inputs[0][1].dy;
    }
    CHECK(left == -4000);
    CHECK(right == -4000);

    s64 small = 0;
    for (int step = 0; step < 8; ++step) {
        small += desktop
                     .Sample(centre, true, true, false, JcmsHand::Right, 1000, 1000, false,
                             motion(0.0001, 0))[0][1]
                     .dx;
    }
    CHECK(small == 3);
    for (int step = 0; step < 8; ++step) {
        small += desktop
                     .Sample(centre, true, true, false, JcmsHand::Right, 1000, 1000, false,
                             motion(0.0001, 0))[0][1]
                     .dx;
    }
    CHECK(small == 6);
}

TEST_CASE("Native mouse side buttons map to the host's side buttons", "[hid][jcms]") {
    using Settings::NativeMouseButton::Values;
    CHECK(Core::HID::GetHostMouseButton(Values::Left) ==
          static_cast<int>(InputCommon::MouseButton::Left));
    CHECK(Core::HID::GetHostMouseButton(Values::Right) ==
          static_cast<int>(InputCommon::MouseButton::Right));
    CHECK(Core::HID::GetHostMouseButton(Values::Middle) ==
          static_cast<int>(InputCommon::MouseButton::Wheel));
    CHECK(Core::HID::GetHostMouseButton(Values::Forward) ==
          static_cast<int>(InputCommon::MouseButton::Forward));
    CHECK(Core::HID::GetHostMouseButton(Values::Back) ==
          static_cast<int>(InputCommon::MouseButton::Backward));
}

TEST_CASE("JCMS lift detector ignores rest and tremor and lands with hysteresis", "[hid][jcms]") {
    constexpr s64 ms = 1'000'000;
    JcmsLiftDetector detector;
    s64 now = 0;
    for (int step = 0; step < 400; ++step, now += 5 * ms) {
        CHECK_FALSE(detector.Update(step % 2 ? 0.007f : 0.4f, now));
    }
    CHECK(detector.Update(JcmsLiftDetector::LiftRate, now));
    now += 5 * ms;
    CHECK(detector.Update(0.3f, now));

    const s64 calm = now + 5 * ms;
    for (now = calm; now < calm + JcmsLiftDetector::LandAfterNs; now += 5 * ms) {
        CHECK(detector.Update(0.05f, now));
    }
    CHECK(detector.Update(0.2f, now));
    const s64 calm_again = now + 5 * ms;
    for (now = calm_again; now < calm_again + JcmsLiftDetector::LandAfterNs; now += 5 * ms) {
        CHECK(detector.Update(JcmsLiftDetector::LandRate, now));
    }
    CHECK_FALSE(detector.Update(0.0f, now));
    CHECK_FALSE(detector.Update(0.5f, now + 5 * ms));
}

} // namespace
