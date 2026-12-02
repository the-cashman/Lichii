// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <new>
#include <vector>

#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

template <typename Read, typename Allocator>
[[nodiscard]] VkResult TryReadVulkanPipelineCacheData(Read&& read, size_t& size,
                                                      std::vector<char, Allocator>& bytes) {
    read(&size, nullptr);
    try {
        bytes.resize(size);
    } catch (const std::bad_alloc&) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    read(&size, bytes.data());
    return VK_SUCCESS;
}

} // namespace Vulkan
