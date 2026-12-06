// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"
#include "hid_core/hid_types.h"
#include "hid_core/resources/ring_lifo.h"

union Result;

namespace Kernel {
class KernelCore;
class KTransferMemory;
}

namespace Core::HID {
class HIDCore;
}

namespace Service::HID {

namespace NmouseWire {

constexpr std::size_t HandleCount = 17;
constexpr std::size_t LifoOffset = 0x220;
constexpr std::size_t InfoOffset = 0x8c40;
constexpr std::size_t ShowCursorOffset = 0x8e68;
constexpr std::size_t MinimumSize = ShowCursorOffset + 1;
constexpr u64 HandHandle = 0x4e4d0000;
constexpr u64 MergedHandle = HandHandle + 1;

struct HandleEntry {
    u64 handle{};
    u8 valid{};
    std::array<u8, 7> pad{};
};
static_assert(sizeof(HandleEntry) == 0x10);

struct Info {
    u32 type_set{};
    u8 type_valid{};
    std::array<u8, 3> pad_05{};
    u32 npad_id{};
    u8 npad_id_valid{};
    std::array<u8, 3> pad_0d{};
    u8 pointer_enabled{};
    std::array<u8, 11> pad_11{};
};
static_assert(sizeof(Info) == 0x1c);

struct DeviceState {
    u64 unknown_00{};
    s64 sampling_number{};
    s32 x{};
    s32 y{};
    s32 width{};
    s32 height{};
    s32 wheel_x{};
    u32 unknown_24{};
    u32 buttons{};
    u32 attributes{};
    s32 wheel_y{};
    std::array<u8, 0x3c> pad_34{};
};
static_assert(sizeof(DeviceState) == 0x70);
static_assert(offsetof(DeviceState, buttons) == 0x28);
static_assert(offsetof(DeviceState, wheel_y) == 0x30);

using DeviceLifo = Lifo<DeviceState, HandleCount>;
static_assert(sizeof(DeviceLifo) == 0x818);
static_assert(LifoOffset + HandleCount * sizeof(DeviceLifo) <= InfoOffset);

std::vector<u8> MakeLayout(bool use_left);
Core::HID::NpadButton GetNpadButtons(bool primary, bool secondary, bool use_left);

struct Pointer {
    DeviceState Sample(f32 x, f32 y, bool primary, bool secondary, bool enabled);
    void SetRange(s32 width, s32 height);
    void SetPosition(s32 x, s32 y);

    s32 width{1920};
    s32 height{1080};
    DeviceState last{};

private:
    std::optional<std::array<s32, 2>> host_position;
    std::optional<std::array<s32, 2>> guest_position;
};

} // namespace NmouseWire

class Nmouse {
public:
    explicit Nmouse(Core::HID::HIDCore& hid_core);
    ~Nmouse();

    Result Initialize(u64 aruid, Kernel::KTransferMemory& memory, u64 size, s32 width, s32 height,
                      bool use_left);
    void Finalize(u64 aruid);
    void SetRange(u64 aruid, s32 width, s32 height);
    std::pair<s32, s32> GetRange(u64 aruid);
    Result SetPosition(u64 aruid, u64 handle, s32 x, s32 y);
    std::optional<Core::HID::NpadButton> Update(u64 aruid, bool pair_active);

private:
    struct Session;
    Core::HID::HIDCore& hid_core;
    std::mutex mutex;
    std::unordered_map<u64, std::unique_ptr<Session>> sessions;
};

} // namespace Service::HID
