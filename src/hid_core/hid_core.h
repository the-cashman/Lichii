// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <memory>

#include "common/common_funcs.h"
#include "hid_core/hid_types.h"

namespace Kernel {
class KernelCore;
}

namespace Core::HID {
class EmulatedConsole;
class EmulatedController;
class EmulatedDevices;
} // namespace Core::HID

namespace Core::HID {

class HIDCore {
public:
    explicit HIDCore(Kernel::KernelCore& kernel);
    ~HIDCore();

    LICHII_NON_COPYABLE(HIDCore);
    LICHII_NON_MOVEABLE(HIDCore);

    EmulatedController* GetEmulatedController(NpadIdType npad_id_type);
    const EmulatedController* GetEmulatedController(NpadIdType npad_id_type) const;

    EmulatedController* GetEmulatedControllerByIndex(std::size_t index);
    const EmulatedController* GetEmulatedControllerByIndex(std::size_t index) const;

    EmulatedConsole* GetEmulatedConsole();
    const EmulatedConsole* GetEmulatedConsole() const;

    EmulatedDevices* GetEmulatedDevices();
    const EmulatedDevices* GetEmulatedDevices() const;

    void SetSupportedStyleTag(NpadStyleTag style_tag);
    NpadStyleTag GetSupportedStyleTag() const;
    void SetNmouseHostActive(bool active) {
        nmouse_host_active.store(active, std::memory_order_release);
    }
    bool IsNmouseHostActive() const {
        return nmouse_host_active.load(std::memory_order_acquire);
    }
    void SetJoycon2GuestMouseActive(bool active) {
        joycon2_guest_mouse_active.store(active, std::memory_order_relaxed);
    }
    bool IsJoycon2GuestMouseActive() const {
        return joycon2_guest_mouse_active.load(std::memory_order_relaxed);
    }
    /// Player 1's Joy-Con 2 mouse sensors on their surface: bit 0 left, bit 1 right.
    void SetJoycon2SensorsPlaced(u8 hands) {
        joycon2_sensors_placed.store(hands, std::memory_order_relaxed);
    }
    u8 GetJoycon2SensorsPlaced() const {
        return joycon2_sensors_placed.load(std::memory_order_relaxed);
    }
    /// While set, the frontend recenters the cursor and reports mouse motion through
    /// AddJoycon2Motion instead of leaving the Joy-Con 2 sensors to the absolute pointer.
    void SetJoycon2RelativeMouse(bool relative) {
        joycon2_relative_mouse.store(relative, std::memory_order_relaxed);
    }
    bool IsJoycon2RelativeMouse() const {
        return joycon2_relative_mouse.load(std::memory_order_relaxed);
    }
    /// Motion in touch screen units (1 = the whole width or height).
    void AddJoycon2Motion(f64 dx, f64 dy) {
        joycon2_motion_x.fetch_add(std::llround(dx * Joycon2MotionUnits),
                                   std::memory_order_relaxed);
        joycon2_motion_y.fetch_add(std::llround(dy * Joycon2MotionUnits),
                                   std::memory_order_relaxed);
    }
    /// All motion added so far, in 1 / Joycon2MotionUnits touch screen units. Each reader keeps
    /// its own last total, so readers never take motion from each other.
    std::array<s64, 2> GetJoycon2MotionTotal() const {
        return {joycon2_motion_x.load(std::memory_order_relaxed),
                joycon2_motion_y.load(std::memory_order_relaxed)};
    }
    static constexpr f64 Joycon2MotionUnits = 1'000'000.0;

    /// Counts the connected players from P1-P8
    s8 GetPlayerCount() const;

    /// Returns the first connected npad id
    NpadIdType GetFirstNpadId() const;

    /// Returns the first disconnected npad id
    NpadIdType GetFirstDisconnectedNpadId() const;

    /// Sets the npad id of the last active controller
    void SetLastActiveController(NpadIdType npad_id);

    /// Returns the npad id of the last controller that pushed a button
    NpadIdType GetLastActiveController() const;

    /// Sets all emulated controllers into configuring mode.
    void EnableAllControllerConfiguration();

    /// Sets all emulated controllers into normal mode.
    void DisableAllControllerConfiguration();

    /// Reloads all input devices from settings
    void ReloadInputDevices();

    /// Removes all callbacks from input common
    void UnloadInputDevices();

    /// Number of emulated controllers
    static constexpr std::size_t available_controllers{10};

    std::unique_ptr<EmulatedController> player_1;
    std::unique_ptr<EmulatedController> player_2;
    std::unique_ptr<EmulatedController> player_3;
    std::unique_ptr<EmulatedController> player_4;
    std::unique_ptr<EmulatedController> player_5;
    std::unique_ptr<EmulatedController> player_6;
    std::unique_ptr<EmulatedController> player_7;
    std::unique_ptr<EmulatedController> player_8;
    std::unique_ptr<EmulatedController> other;
    std::unique_ptr<EmulatedController> handheld;
    std::unique_ptr<EmulatedConsole> console;
    std::unique_ptr<EmulatedDevices> devices;
    Kernel::KernelCore& kernel;
    NpadStyleTag supported_style_tag{NpadStyleSet::All};
    std::atomic<bool> nmouse_host_active{};
    std::atomic<bool> joycon2_guest_mouse_active{};
    std::atomic<u8> joycon2_sensors_placed{};
    std::atomic<bool> joycon2_relative_mouse{};
    std::atomic<s64> joycon2_motion_x{};
    std::atomic<s64> joycon2_motion_y{};
    NpadIdType last_active_controller{NpadIdType::Handheld};
};

} // namespace Core::HID
