// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>

#include "common/common_types.h"

namespace Vulkan {

constexpr u64 MeshFallbackBufferLimit(u64 max_storage_buffer_range) {
    return (std::min)(u64{1} << 30, max_storage_buffer_range);
}

constexpr u32 MeshFallbackGroupsPerChunk(u64 buffer_limit, u64 bytes_per_group) {
    return static_cast<u32>(buffer_limit / (std::max)(bytes_per_group, u64{sizeof(u32)}));
}

} // namespace Vulkan
