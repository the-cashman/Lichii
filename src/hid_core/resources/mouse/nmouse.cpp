// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <vector>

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
#include "hid_core/resources/mouse/jcms.h"
#include "hid_core/resources/mouse/nmouse.h"

namespace Service::HID {

namespace {

s32 AdvanceAxis(s32 guest, s32 previous_host, s32 host, s32 extent) {
    if (host == previous_host) {
        return guest;
    }
    const bool forward = host > previous_host;
    const s64 host_step = forward ? host - previous_host : previous_host - host;
    const s64 host_remaining = forward ? extent - previous_host : previous_host;
    const s64 guest_remaining = forward ? extent - guest : guest;
    const s64 step = std::min(guest_remaining,
                              std::max(host_step, (host_step * guest_remaining) / host_remaining));
    return static_cast<s32>(forward ? guest + step : guest - step);
}

} // namespace

std::vector<u8> NmouseWire::MakeLayout(bool use_left) {
    std::vector<u8> image(MinimumSize);
    const DeviceLifo lifo{};
    for (std::size_t index = 0; index < 2; ++index) {
        const HandleEntry handle{.handle = index == 0 ? HandHandle : MergedHandle, .valid = 1};
        const Info info{.type_set = index == 0 ? (use_left ? 2u : 4u) : 1u,
                        .type_valid = 1,
                        .npad_id_valid = index == 0 ? u8{1} : u8{0},
                        .pointer_enabled = 1};
        std::memcpy(image.data() + index * sizeof(handle), &handle, sizeof(handle));
        std::memcpy(image.data() + InfoOffset + index * sizeof(info), &info, sizeof(info));
        std::memcpy(image.data() + LifoOffset + index * sizeof(lifo), &lifo, sizeof(lifo));
    }
    image[ShowCursorOffset] = 1;
    return image;
}

Core::HID::NpadButton NmouseWire::GetNpadButtons(bool primary, bool secondary, bool use_left) {
    using Core::HID::NpadButton;
    return (primary ? (use_left ? NpadButton::L : NpadButton::R) : NpadButton::None) |
           (secondary ? (use_left ? NpadButton::ZL : NpadButton::ZR) : NpadButton::None);
}

void NmouseWire::Pointer::SetRange(s32 new_width, s32 new_height) {
    width = new_width > 0 ? new_width : 1920;
    height = new_height > 0 ? new_height : 1080;
    last.attributes = 0;
    host_position.reset();
    if (guest_position) {
        SetPosition((*guest_position)[0], (*guest_position)[1]);
    }
}

void NmouseWire::Pointer::SetPosition(s32 x, s32 y) {
    guest_position = std::array{std::clamp(x, 0, width), std::clamp(y, 0, height)};
    host_position.reset();
}

NmouseWire::DeviceState NmouseWire::Pointer::Sample(f32 x, f32 y, bool primary, bool secondary,
                                                   bool enabled) {
    DeviceState state{};
    state.sampling_number = last.sampling_number + 1;
    state.width = width;
    state.height = height;
    if (enabled && std::isfinite(x) && std::isfinite(y)) {
        const std::array position{
            static_cast<s32>(std::lround(std::clamp<f64>(x, 0, 1) * width)),
            static_cast<s32>(std::lround(std::clamp<f64>(y, 0, 1) * height)),
        };
        if (guest_position && host_position) {
            (*guest_position)[0] =
                AdvanceAxis((*guest_position)[0], (*host_position)[0], position[0], width);
            (*guest_position)[1] =
                AdvanceAxis((*guest_position)[1], (*host_position)[1], position[1], height);
        }
        host_position = position;
        state.x = guest_position ? (*guest_position)[0] : position[0];
        state.y = guest_position ? (*guest_position)[1] : position[1];
        state.buttons = (primary ? 1u : 0u) | (secondary ? 2u : 0u);
        state.attributes = 3;
    } else {
        host_position.reset();
    }
    last = state;
    return state;
}

struct Nmouse::Session {
    Kernel::KScopedAutoObject<Kernel::KTransferMemory> transfer;
    NmouseWire::Pointer pointer;
    std::array<NmouseWire::DeviceLifo, 2> lifos{};
    bool use_left;
    s64 last_update_ns{};
    bool logged_position_request{};
    bool logged_active{};
    bool logged_movement{};
    bool logged_buttons{};

    Session(Kernel::KernelCore& kernel, Kernel::KTransferMemory& memory, bool left)
        : transfer{kernel, &memory}, use_left{left} {}

    bool Write(std::size_t offset, const void* data, std::size_t size) {
        return transfer->GetOwner()->GetMemory().WriteBlock(transfer->GetSourceAddress() + offset,
                                                           data, size);
    }

    bool Publish(std::size_t index, NmouseWire::DeviceLifo& lifo) {
        using NmouseWire::DeviceLifo;
        using NmouseWire::DeviceState;
        const auto offset = NmouseWire::LifoOffset + index * sizeof(DeviceLifo);
        const auto& entry = lifo.ReadCurrentEntry();
        const auto entry_offset =
            offset + offsetof(DeviceLifo, entries) + lifo.buffer_tail * sizeof(entry);
        const auto busy = entry.sampling_number | 1;
        if (!Write(entry_offset, &busy, sizeof(busy))) {
            return false;
        }
        std::atomic_thread_fence(std::memory_order_release);
        if (!Write(entry_offset + offsetof(AtomicStorage<DeviceState>, state),
                   &entry.state, sizeof(entry.state))) {
            return false;
        }
        std::atomic_thread_fence(std::memory_order_release);
        if (!Write(entry_offset, &entry.sampling_number, sizeof(entry.sampling_number))) {
            return false;
        }
        std::atomic_thread_fence(std::memory_order_release);
        return Write(offset, &lifo, offsetof(DeviceLifo, entries));
    }
};

Nmouse::Nmouse(Core::HID::HIDCore& hid_core_) : hid_core{hid_core_} {}
Nmouse::~Nmouse() {
    for (const auto& entry : sessions) {
        LOG_INFO(Service_HID, "Nmouse session closed at service teardown for aruid={}", entry.first);
    }
}

Result Nmouse::Initialize(u64 aruid, Kernel::KTransferMemory& memory, u64 size, s32 width, s32 height,
                          bool use_left) {
    using namespace NmouseWire;
    R_UNLESS(size >= MinimumSize && size <= memory.GetSize(), Kernel::ResultInvalidSize);
    R_UNLESS(memory.GetOwner() && memory.GetOwner()->GetProcessId() == aruid,
             Kernel::ResultInvalidHandle);

    auto session = std::make_unique<Session>(hid_core.kernel, memory, use_left);
    session->pointer.SetRange(width, height);
    std::scoped_lock lock{mutex};
    const auto image = MakeLayout(use_left);
    R_UNLESS(session->Write(0, image.data(), image.size()), Kernel::ResultInvalidAddress);
    LOG_INFO(Service_HID,
             "Nmouse session opened for aruid={}, hand={}, range={}x{}, size={:#x}, legacy_mouse={}",
             aruid, use_left ? "left" : "right", session->pointer.width, session->pointer.height,
             size, Settings::values.mouse_enabled.GetValue());
    sessions.insert_or_assign(aruid, std::move(session));
    R_SUCCEED();
}

void Nmouse::Finalize(u64 aruid) {
    std::scoped_lock lock{mutex};
    if (sessions.erase(aruid) != 0) {
        LOG_INFO(Service_HID, "Nmouse session closed for aruid={}", aruid);
    }
}

void Nmouse::SetRange(u64 aruid, s32 width, s32 height) {
    std::scoped_lock lock{mutex};
    if (const auto it = sessions.find(aruid); it != sessions.end()) {
        it->second->pointer.SetRange(width, height);
    }
}

std::pair<s32, s32> Nmouse::GetRange(u64 aruid) {
    std::scoped_lock lock{mutex};
    if (const auto it = sessions.find(aruid); it != sessions.end()) {
        return {it->second->pointer.width, it->second->pointer.height};
    }
    return {};
}

Result Nmouse::SetPosition(u64 aruid, u64 handle, s32 x, s32 y) {
    std::scoped_lock lock{mutex};
    const auto it = sessions.find(aruid);
    R_UNLESS(it != sessions.end(), ResultAppletResourceNotInitialized);
    R_UNLESS(handle == NmouseWire::HandHandle || handle == NmouseWire::MergedHandle,
             Kernel::ResultInvalidHandle);
    auto& session = *it->second;
    session.pointer.SetPosition(x, y);
    if (!session.logged_position_request) {
        LOG_INFO(Service_HID, "Nmouse first pointer position request for aruid={}, handle={:#x}, position=({}, {})",
                 aruid, handle, x, y);
        session.logged_position_request = true;
    }
    R_SUCCEED();
}

std::optional<Core::HID::NpadButton> Nmouse::Update(u64 aruid, bool pair_active) {
    using Core::HID::NpadButton;
    std::scoped_lock lock{mutex};
    const auto it = sessions.find(aruid);
    if (it == sessions.end()) {
        return std::nullopt;
    }
    auto& session = *it->second;
    const auto now_ns = hid_core.kernel.System().CoreTiming().GetGlobalTimeNs().count();
    const bool host_active = hid_core.IsNmouseHostActive();
    const bool enabled = pair_active && host_active;
    const auto* devices = hid_core.GetEmulatedDevices();
    const auto buttons = devices->GetMouseButtons();
    const bool right_click =
        buttons.right != 0 && GetJcmsBothHandsButton() != JcmsBothHandsButton::MouseRight;
    const auto mouse_pad_buttons =
        NmouseWire::GetNpadButtons(buttons.left != 0, right_click, session.use_left);
    const auto physical_buttons =
        enabled ? hid_core.GetEmulatedControllerByIndex(0)->GetNpadButtons().raw : NpadButton::None;
    const auto pad_buttons = mouse_pad_buttons | physical_buttons;
    const bool primary = True(pad_buttons & NmouseWire::GetNpadButtons(true, false, session.use_left));
    const bool secondary =
        True(pad_buttons & NmouseWire::GetNpadButtons(false, true, session.use_left));
    const auto pointer_buttons = (primary ? 1u : 0u) | (secondary ? 2u : 0u);
    if (now_ns - session.last_update_ns >= 8'000'000 ||
        enabled != (session.pointer.last.attributes != 0) ||
        (enabled && pointer_buttons != session.pointer.last.buttons)) {
        const auto position = devices->GetMousePosition();
        const auto previous = session.pointer.last;
        const auto sample =
            session.pointer.Sample(position.x, position.y, primary, secondary, enabled);
        session.last_update_ns = now_ns;
        for (std::size_t index = 0; index < session.lifos.size(); ++index) {
            auto& lifo = session.lifos[index];
            lifo.timestamp = now_ns;
            lifo.WriteNextEntry(sample);
            if (!session.Publish(index, lifo)) {
                LOG_WARNING(Service_HID, "Nmouse session closed after sample write failed for aruid={}",
                            aruid);
                sessions.erase(it);
                return std::nullopt;
            }
        }
        if (sample.sampling_number == 1) {
            LOG_INFO(Service_HID, "Nmouse first sample for aruid={}, pair_active={}, host_active={}, attributes={:#x}",
                     aruid, pair_active, host_active, sample.attributes);
        }
        if (sample.attributes != 0 && !session.logged_active) {
            LOG_INFO(Service_HID, "Nmouse first active sample for aruid={}, position=({}, {})",
                     aruid, sample.x, sample.y);
            session.logged_active = true;
        }
        if (sample.attributes != 0 && previous.attributes != 0 && !session.logged_movement &&
            (sample.x != previous.x || sample.y != previous.y)) {
            LOG_INFO(Service_HID, "Nmouse first position change for aruid={}, position=({}, {})",
                     aruid, sample.x, sample.y);
            session.logged_movement = true;
        }
        if (sample.buttons != 0 && !session.logged_buttons) {
            LOG_INFO(Service_HID,
                     "Nmouse first button sample for aruid={}, buttons={:#x}, npad_mask={:#x}, mouse_npad_mask={:#x}",
                     aruid, sample.buttons, static_cast<u64>(pad_buttons),
                     static_cast<u64>(mouse_pad_buttons));
            session.logged_buttons = true;
        }
    }
    if (!pair_active) {
        return std::nullopt;
    }
    if (!enabled) {
        return NpadButton::None;
    }
    return mouse_pad_buttons;
}

} // namespace Service::HID
