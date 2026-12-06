// SPDX-License-Identifier: GPL-3.0-or-later

#include "hid_core/resources/mouse/jcms.h"

#include <algorithm>
#include <cmath>
#include <limits>

#include "common/logging.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/kernel/svc_results.h"
#include "core/memory.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/frontend/emulated_devices.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_result.h"
#include "hid_core/resources/applet_resource.h"

namespace Service::HID {

namespace {

class JcmsMemoryWriter {
public:
    explicit JcmsMemoryWriter(Kernel::KTransferMemory& transfer_memory)
        : memory{transfer_memory.GetOwner()->GetMemory()},
          base{transfer_memory.GetSourceAddress()} {}

    bool operator()(std::size_t offset, u64 value) const {
        auto* word = reinterpret_cast<u64*>(memory.GetPointerSilent(base + offset));
        if (!word) {
            return false;
        }
        std::atomic_ref{*word}.store(value, std::memory_order_release);
        return true;
    }

    bool operator()(std::size_t offset, const JcmsState& state) const {
        return memory.WriteBlock(base + offset, &state, sizeof(state));
    }

private:
    Core::Memory::Memory& memory;
    Common::ProcessAddress base;
};

} // namespace

JcmsBothHandsButton GetJcmsBothHandsButton() {
    const auto value = Settings::values.joycon2_mouse_both_hands_button.GetValue();
    return value <= static_cast<u8>(JcmsBothHandsButton::MouseRight)
               ? static_cast<JcmsBothHandsButton>(value)
               : JcmsBothHandsButton::MouseBack;
}

bool JcmsLiftDetector::Update(f32 gyro_rate, s64 now_ns) {
    if (gyro_rate >= LiftRate) {
        lifted = true;
        calm_since_ns.reset();
    } else if (lifted && gyro_rate > LandRate) {
        calm_since_ns.reset();
    } else if (lifted) {
        if (!calm_since_ns) {
            calm_since_ns = now_ns;
        }
        if (now_ns - *calm_since_ns >= LandAfterNs) {
            lifted = false;
            calm_since_ns.reset();
        }
    }
    return lifted;
}

JcmsInputs DesktopJcms::Sample(Core::HID::MousePosition position, bool connected, bool active,
                               bool other_contact, JcmsHand hand, s32 width, s32 height,
                               bool both_hands, std::optional<std::array<f64, 2>> motion) {
    JcmsInputs inputs{};
    const auto selected = static_cast<std::size_t>(hand);
    inputs[0][selected].connected = inputs[0][1 - selected].connected = connected;
    if (!connected || !active || !std::isfinite(position.x) || !std::isfinite(position.y)) {
        last_moving.reset();
        motion_remainder = {};
        return inputs;
    }
    inputs[0][selected].on_surface = true;
    inputs[0][1 - selected].on_surface = other_contact || both_hands;
    const auto moving = both_hands      ? Moving::Both
                        : other_contact ? static_cast<Moving>(1 - selected)
                                        : static_cast<Moving>(selected);
    constexpr f64 counts_per_pointer_unit = 4;
    const std::array point{std::clamp<f64>(position.x, 0, 1), std::clamp<f64>(position.y, 0, 1)};
    if (last_moving != moving) {
        motion_remainder = {};
    }
    if (last_moving == moving || (motion && last_moving)) {
        const auto get_delta = [&](std::size_t axis, s32 extent) -> s64 {
            const f64 scale = extent * counts_per_pointer_unit;
            if (motion) {
                const f64 counts = (*motion)[axis] * scale + motion_remainder[axis];
                const s64 whole = std::llround(counts);
                motion_remainder[axis] = counts - static_cast<f64>(whole);
                return whole;
            }
            return std::llround(point[axis] * scale) - std::llround(last_position[axis] * scale);
        };
        const auto saturate = [](s64 counts) {
            return static_cast<s32>(std::clamp<s64>(counts, std::numeric_limits<s32>::min(),
                                                    std::numeric_limits<s32>::max()));
        };
        const s64 dx = get_delta(0, width);
        const s64 dy = get_delta(1, height);
        if (moving == Moving::Both) {
            // Forward and back drive both hands; sideways moves one hand further to turn.
            inputs[0][0].dy = saturate(dy - dx);
            inputs[0][1].dy = saturate(dy + dx);
        } else {
            auto& input = inputs[0][static_cast<std::size_t>(moving)];
            input.dx = saturate(dx);
            input.dy = saturate(dy);
        }
    }
    last_position = point;
    last_moving = moving;
    return inputs;
}

Jcms::Session::Session(Kernel::KernelCore& kernel, Kernel::KTransferMemory* transfer_memory_,
                       JcmsHand hand_)
    : transfer_memory{kernel, transfer_memory_}, hand{hand_} {}

Jcms::Session::~Session() = default;

Jcms::Jcms(Core::HID::HIDCore& hid_core_) : hid_core{hid_core_} {}

Jcms::~Jcms() = default;

Result Jcms::Initialize(u64 aruid, u64 size, Kernel::KTransferMemory* transfer_memory,
                        JcmsHand hand) {
    R_UNLESS(transfer_memory && transfer_memory->GetOwner() &&
                 aruid == transfer_memory->GetOwner()->GetProcessId(),
             Kernel::ResultInvalidHandle);
    R_UNLESS(size == JcmsTransferMemorySize && transfer_memory->GetSize() == size,
             Kernel::ResultInvalidSize);

    std::scoped_lock lock{mutex};
    if (const auto it = sessions.find(aruid); it != sessions.end()) {
        R_UNLESS(it->second.transfer_memory.GetPointerUnsafe() == transfer_memory,
                 Kernel::ResultInvalidState);
        R_SUCCEED();
    }
    R_UNLESS(sessions.size() < AruidIndexMax, ResultAruidNoAvailableEntries);

    const auto it = sessions.try_emplace(aruid, hid_core.kernel, transfer_memory, hand).first;
    static constexpr JcmsTransferMemoryLayout empty{};
    if (!transfer_memory->GetOwner()->GetMemory().WriteBlock(
            transfer_memory->GetSourceAddress(), &empty, sizeof(empty))) {
        sessions.erase(it);
        return Kernel::ResultInvalidCurrentMemory;
    }
    LOG_INFO(Service_HID, "JCMS session opened for aruid={}, hand={}, size={:#x}", aruid,
             hand == JcmsHand::Left ? "left" : "right", size);
    R_SUCCEED();
}

void Jcms::Finalize(u64 aruid) {
    decltype(sessions)::node_type session;
    {
        std::scoped_lock lock{mutex};
        session = sessions.extract(aruid);
        PublishHostState();
    }
    if (session) {
        LOG_INFO(Service_HID, "JCMS session closed for aruid={}", aruid);
    }
}

void Jcms::PublishHostState() {
    u8 placed = 0;
    bool relative = false;
    for (const auto& [aruid, session] : sessions) {
        placed |= session.placed;
        relative |= session.relative;
    }
    hid_core.SetJoycon2SensorsPlaced(placed);
    hid_core.SetJoycon2RelativeMouse(relative);
}

Result Jcms::SetStarted(u64 aruid, u32 handle, bool started) {
    std::scoped_lock lock{mutex};
    const auto it = sessions.find(aruid);
    R_UNLESS(it != sessions.end(), ResultAppletResourceNotInitialized);
    auto& session = it->second;
    const bool was_started = session.publisher.IsStarted(handle);
    R_UNLESS(session.publisher.SetStarted(handle, started), NpadInvalidHandle);
    if (started != was_started) {
        LOG_INFO(Service_HID, "JCMS sensor {} for aruid={}, handle={:#x}",
                 started ? "started" : "stopped", aruid, handle);
    }
    if (!started && (handle & 0xff) == 0) {
        session.placed &= static_cast<u8>(~(1u << (handle >> 8)));
        PublishHostState();
    }
    R_SUCCEED();
}

std::optional<Core::HID::NpadButton> Jcms::Update(u64 aruid, bool pair_active, s32 width, s32 height) {
    using Core::HID::NpadButton;
    std::scoped_lock lock{mutex};
    const auto it = sessions.find(aruid);
    if (it == sessions.end()) {
        return std::nullopt;
    }
    auto& session = it->second;
    const auto now_ns = hid_core.kernel.System().CoreTiming().GetGlobalTimeNs().count();
    const std::array p1_started{session.publisher.IsStarted(0), session.publisher.IsStarted(0x100)};
    const bool owns_pointer = pair_active && (p1_started[0] || p1_started[1]);
    const bool active = owns_pointer && hid_core.IsNmouseHostActive();
    const auto* devices = hid_core.GetEmulatedDevices();
    const auto buttons = devices->GetMouseButtons();
    const auto both_hands_button = GetJcmsBothHandsButton();
    const bool both_hands = active && IsJcmsBothHandsHeld(buttons, both_hands_button);
    const bool other_contact = active && buttons.middle != 0;
    const bool relative = active && (width <= 0 || height <= 0);
    const bool relative_changed = relative != session.relative;
    const auto motion_total = hid_core.GetJoycon2MotionTotal();
    const auto controller_motion = hid_core.GetEmulatedControllerByIndex(0)->GetMotions();
    const bool motion_enabled = Settings::values.motion_enabled.GetValue();
    std::array<bool, JcmsHandCount> lifted{};
    for (std::size_t hand = 0; hand < JcmsHandCount; ++hand) {
        auto& detector = session.lift_detectors[hand];
        if (!motion_enabled) {
            detector = {};
            continue;
        }
        lifted[hand] = detector.Update(controller_motion[hand].gyro.Length(), now_ns) && active;
    }
    const bool lift_changed = lifted != session.lifted;
    if (relative_changed) {
        session.motion_seen = motion_total;
        session.relative = relative;
        PublishHostState();
    }
    if (now_ns - session.last_sample_ns >= 5'000'000 || pair_active != session.pair_active ||
        active != session.active || other_contact != session.other_contact ||
        both_hands != session.both_hands || relative_changed || lift_changed) {
        std::optional<std::array<f64, 2>> motion;
        if (relative) {
            motion = std::array{
                static_cast<f64>(motion_total[0] - session.motion_seen[0]) /
                    Core::HID::HIDCore::Joycon2MotionUnits,
                static_cast<f64>(motion_total[1] - session.motion_seen[1]) /
                    Core::HID::HIDCore::Joycon2MotionUnits,
            };
            session.motion_seen = motion_total;
        }
        auto inputs = session.desktop.Sample(devices->GetMousePosition(), pair_active, active,
                                             other_contact, session.hand, width > 0 ? width : 1920,
                                             height > 0 ? height : 1080, both_hands, motion);
        for (std::size_t hand = 0; hand < JcmsHandCount; ++hand) {
            if (lifted[hand]) {
                inputs[0][hand].on_surface = false;
            }
        }
        if (lift_changed && (lifted[0] || lifted[1]) && !session.logged_lift) {
            LOG_INFO(Service_HID, "JCMS first motion lift for aruid={}, left={}, right={}", aruid,
                     lifted[0], lifted[1]);
            session.logged_lift = true;
        }
        session.lifted = lifted;
        if (!session.publisher.Publish(inputs, now_ns, JcmsMemoryWriter{*session.transfer_memory})) {
            LOG_WARNING(Service_HID, "JCMS session closed after sample write failed for aruid={}",
                        aruid);
            sessions.erase(it);
            PublishHostState();
            return std::nullopt;
        }
        session.placed = 0;
        for (std::size_t hand = 0; hand < JcmsHandCount; ++hand) {
            if (p1_started[hand] && inputs[0][hand].on_surface) {
                session.placed |= static_cast<u8>(1u << hand);
            }
        }
        PublishHostState();
        for (std::size_t hand = 0; hand < JcmsHandCount; ++hand) {
            if (!p1_started[hand]) {
                continue;
            }
            const auto& input = inputs[0][hand];
            if (!session.logged_sample[hand]) {
                LOG_INFO(Service_HID,
                         "JCMS first sample for aruid={}, hand={}, pair_active={}, on_surface={}",
                         aruid, hand, pair_active, input.on_surface);
                session.logged_sample[hand] = true;
            }
            if (input.on_surface && !session.logged_contact[hand]) {
                LOG_INFO(Service_HID, "JCMS first surface contact for aruid={}, hand={}", aruid,
                         hand);
                session.logged_contact[hand] = true;
            }
        }
        if (p1_started[0] && p1_started[1] && inputs[0][0].on_surface && inputs[0][1].on_surface) {
            if (!session.paired_contact_since_ns) {
                session.paired_contact_since_ns = now_ns;
            }
            const auto held_ms = (now_ns - *session.paired_contact_since_ns) / 1'000'000;
            if (held_ms >= 500 && !session.logged_paired_hold) {
                LOG_INFO(Service_HID,
                         "JCMS both hands on surface for {}ms: aruid={}, left_sample={}, right_sample={}",
                         held_ms, aruid, session.publisher.SamplingNumber(JcmsHand::Left),
                         session.publisher.SamplingNumber(JcmsHand::Right));
                session.logged_paired_hold = true;
            }
        } else {
            session.paired_contact_since_ns.reset();
        }
        session.last_sample_ns = now_ns;
        session.pair_active = pair_active;
        session.active = active;
        session.other_contact = other_contact;
        if (both_hands && !session.logged_both_hands) {
            LOG_INFO(Service_HID, "JCMS first both-hands drive for aruid={}, button={}", aruid,
                     static_cast<u8>(both_hands_button));
            session.logged_both_hands = true;
        }
        session.both_hands = both_hands;
    }
    if (!owns_pointer) {
        return std::nullopt;
    }
    if (!active || !p1_started[static_cast<std::size_t>(session.hand)]) {
        return NpadButton::None;
    }
    const bool left = session.hand == JcmsHand::Left;
    return (buttons.left ? (left ? NpadButton::L : NpadButton::R) : NpadButton::None) |
           (buttons.right && both_hands_button != JcmsBothHandsButton::MouseRight
                ? (left ? NpadButton::ZL : NpadButton::ZR)
                : NpadButton::None);
}

} // namespace Service::HID
