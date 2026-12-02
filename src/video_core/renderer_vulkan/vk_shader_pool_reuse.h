// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <new>
#include <utility>
#include <vector>

namespace Vulkan {

template <typename Pools, typename Allocator>
void ReturnShaderPools(std::shared_ptr<Pools> pools, std::mutex& mutex,
                       std::vector<std::shared_ptr<Pools>, Allocator>& spares) try {
    pools->ReleaseContents();
    std::scoped_lock lock{mutex};
    if (spares.size() < 4) {
        spares.push_back(std::move(pools));
    }
} catch (const std::bad_alloc&) {
}

} // namespace Vulkan
