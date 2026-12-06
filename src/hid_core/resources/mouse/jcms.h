// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "common/common_types.h"
#include "core/hle/kernel/k_auto_object.h"
#include "core/hle/result.h"
#include "hid_core/hid_types.h"
#include "hid_core/resources/ring_lifo.h"

namespace Kernel {
class KTransferMemory;
} // namespace Kernel

namespace Core::HID {
class HIDCore;
struct MousePosition;
}

namespace Service::HID {

constexpr std::size_t JcmsTransferMemorySize = 0x4000;
constexpr std::size_t JcmsNpadCount = 8;
constexpr std::size_t JcmsHandCount = 2;

enum class JcmsHand : u8 {
    Left,
    Right,
};

struct JcmsHandInput {
    bool connected{};
    bool on_surface{};
    s32 dx{};
    s32 dy{};
};

using JcmsInputs = std::array<std::array<JcmsHandInput, JcmsHandCount>, JcmsNpadCount>;

// The mouse button held for both-hands mode, as stored in joycon2_mouse_both_hands_button.
enum class JcmsBothHandsButton : u8 {
    MouseBack,
    MouseForward,
    MouseRight,
};

JcmsBothHandsButton GetJcmsBothHandsButton();

inline bool IsJcmsBothHandsHeld(Core::HID::MouseButton buttons, JcmsBothHandsButton button) {
    switch (button) {
    case JcmsBothHandsButton::MouseBack:
        return buttons.back != 0;
    case JcmsBothHandsButton::MouseForward:
        return buttons.forward != 0;
    case JcmsBothHandsButton::MouseRight:
        return buttons.right != 0;
    }
    return false;
}

// A Joy-Con 2 in mouse mode lies on its rail: gravity points out of the rail side, which is +X on
// the left Joy-Con and -X on the right one.
inline void ApplyJcmsPlacedPose(Core::HID::SixAxisSensorState& state, JcmsHand hand) {
    const f32 rail = hand == JcmsHand::Left ? 1.0f : -1.0f;
    state.accel = {rail, 0.0f, 0.0f};
    state.gyro = {};
    state.orientation = {
        Common::Vec<f32, 3>{0.0f, 0.0f, -rail},
        Common::Vec<f32, 3>{0.0f, 1.0f, 0.0f},
        Common::Vec<f32, 3>{rail, 0.0f, 0.0f},
    };
    state.attribute.is_connected.Assign(1);
}

// A hand counts as lifted off its surface while its controller turns fast enough for a throw.
// Resting noise and hand tremor stay far below LiftRate, and a lifted hand comes back down only
// after LandAfterNs below LandRate.
class JcmsLiftDetector {
public:
    static constexpr f32 LiftRate = 0.75f; // Rotations per second.
    static constexpr f32 LandRate = 0.1f;
    static constexpr s64 LandAfterNs = 300'000'000;

    bool Update(f32 gyro_rate, s64 now_ns);

private:
    bool lifted{};
    std::optional<s64> calm_since_ns;
};

class DesktopJcms {
public:
    /// With motion, the deltas come from it (touch screen units) instead of from the change in
    /// the absolute position.
    JcmsInputs Sample(Core::HID::MousePosition position, bool connected, bool active,
                      bool other_contact, JcmsHand hand, s32 width, s32 height,
                      bool both_hands = false,
                      std::optional<std::array<f64, 2>> motion = std::nullopt);

private:
    enum class Moving : u8 { Left, Right, Both };

    std::array<f64, 2> last_position{};
    std::array<f64, 2> motion_remainder{};
    std::optional<Moving> last_moving;
};

struct JcmsState {
    u64 reserved0{};
    u64 sampling_number{};
    s32 dx{};
    s32 dy{};
    u32 attributes{};
    u32 reserved1{};
};
static_assert(sizeof(JcmsState) == 0x20);
static_assert(offsetof(JcmsState, sampling_number) == 0x08);
static_assert(offsetof(JcmsState, dx) == 0x10);
static_assert(offsetof(JcmsState, dy) == 0x14);
static_assert(offsetof(JcmsState, attributes) == 0x18);

constexpr std::size_t JcmsRingCapacity = 17;
using JcmsEntry = AtomicStorage<JcmsState>;
using JcmsLifo = Lifo<JcmsState, JcmsRingCapacity>;
static_assert(sizeof(JcmsEntry) == 0x28);
static_assert(offsetof(JcmsEntry, state) == 0x08);
static_assert(sizeof(JcmsLifo) == 0x2c8);
static_assert(offsetof(JcmsLifo, buffer_tail) == 0x10);
static_assert(offsetof(JcmsLifo, buffer_count) == 0x18);
static_assert(offsetof(JcmsLifo, entries) == 0x20);

struct JcmsTransferMemoryLayout {
    std::array<JcmsLifo, JcmsNpadCount * JcmsHandCount> rings{};
    std::array<u8, JcmsTransferMemorySize - sizeof(rings)> padding{};
};
static_assert(sizeof(JcmsTransferMemoryLayout) == JcmsTransferMemorySize);

constexpr std::optional<std::size_t> GetJcmsRingIndex(u32 handle) {
    const u32 npad = handle & 0xff;
    const u32 hand = handle >> 8;
    if (npad >= JcmsNpadCount || hand >= JcmsHandCount) {
        return std::nullopt;
    }
    return npad * JcmsHandCount + hand;
}

class JcmsPublisher {
public:
    bool SetStarted(u32 handle, bool started) {
        const auto index = GetJcmsRingIndex(handle);
        if (!index) {
            return false;
        }
        rings[*index].started = started;
        return true;
    }

    bool IsStarted(u32 handle) const {
        const auto index = GetJcmsRingIndex(handle);
        return index && rings[*index].started;
    }

    template <typename Write>
    bool Publish(const JcmsInputs& inputs, u64 timestamp, const Write& write) {
        for (std::size_t index = 0; index < rings.size(); ++index) {
            auto& ring = rings[index];
            if (!ring.started) {
                continue;
            }
            const auto& input = inputs[index / JcmsHandCount][index % JcmsHandCount];
            const bool on_surface = input.connected && input.on_surface;
            const JcmsState state{
                .sampling_number = ring.sampling_number + 1,
                .dx = on_surface ? input.dx : 0,
                .dy = on_surface ? input.dy : 0,
                .attributes = (input.connected ? 1u : 0u) | (on_surface ? 2u : 0u),
            };
            const auto tail = (ring.tail + 1) % JcmsRingCapacity;
            const auto count = ring.count < JcmsRingCapacity - 1 ? ring.count + 1 : ring.count;
            const auto base = index * sizeof(JcmsLifo);
            const auto entry = base + offsetof(JcmsLifo, entries) + tail * sizeof(JcmsEntry);
            const u64 sequence = state.sampling_number << 1;

            if (!write(entry, sequence - 1)) {
                return false;
            }
            std::atomic_thread_fence(std::memory_order_release);
            if (!write(entry + offsetof(JcmsEntry, state), state) ||
                !write(entry, sequence) ||
                !write(base + offsetof(JcmsLifo, timestamp), timestamp) ||
                !write(base + offsetof(JcmsLifo, buffer_tail), tail)) {
                return false;
            }
            ring.sampling_number = state.sampling_number;
            ring.tail = tail;
            if (count != ring.count) {
                if (!write(base + offsetof(JcmsLifo, buffer_count), count)) {
                    return false;
                }
                ring.count = count;
            }
        }
        return true;
    }

    u64 SamplingNumber(JcmsHand hand) const {
        return rings[static_cast<std::size_t>(hand)].sampling_number;
    }

private:
    struct Ring {
        u64 sampling_number{};
        u64 tail{};
        u64 count{};
        bool started{};
    };

    std::array<Ring, JcmsNpadCount * JcmsHandCount> rings{};
};

class Jcms {
public:
    explicit Jcms(Core::HID::HIDCore& hid_core);
    ~Jcms();

    Result Initialize(u64 aruid, u64 size, Kernel::KTransferMemory* transfer_memory, JcmsHand hand);
    void Finalize(u64 aruid);
    Result SetStarted(u64 aruid, u32 handle, bool started);
    std::optional<Core::HID::NpadButton> Update(u64 aruid, bool pair_active, s32 width, s32 height);

private:
    struct Session {
        Session(Kernel::KernelCore& kernel, Kernel::KTransferMemory* transfer_memory, JcmsHand hand);
        ~Session();

        Kernel::KScopedAutoObject<Kernel::KTransferMemory> transfer_memory;
        JcmsPublisher publisher;
        DesktopJcms desktop;
        JcmsHand hand;
        s64 last_sample_ns{};
        bool pair_active{};
        bool active{};
        bool other_contact{};
        bool both_hands{};
        bool relative{};
        std::array<s64, 2> motion_seen{};
        std::array<JcmsLiftDetector, JcmsHandCount> lift_detectors{};
        std::array<bool, JcmsHandCount> lifted{};
        bool logged_lift{};
        std::optional<s64> paired_contact_since_ns;
        bool logged_paired_hold{};
        bool logged_both_hands{};
        u8 placed{};
        std::array<bool, JcmsHandCount> logged_sample{};
        std::array<bool, JcmsHandCount> logged_contact{};
    };

    void PublishHostState();

    Core::HID::HIDCore& hid_core;
    std::mutex mutex;
    std::unordered_map<u64, Session> sessions;
};

} // namespace Service::HID
