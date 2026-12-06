// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <cstddef>
#include <ios>
#include <new>
#include <ostream>
#include <span>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// Reads a driver pipeline cache through `read` (vkGetPipelineCacheData): its size, then its bytes
/// into `bytes`. Returns the first error either call returns, VK_ERROR_OUT_OF_HOST_MEMORY when the
/// buffer cannot be allocated, or the second call's result: VK_INCOMPLETE when pipelines were built
/// into the cache between the two calls, in which case the bytes written are a smaller valid cache
/// by the spec. `size` is then the byte count read; after VK_ERROR_OUT_OF_HOST_MEMORY it is the
/// size the query asked for, and after another error 0.
template <typename Read, typename Allocator>
[[nodiscard]] VkResult TryReadVulkanPipelineCacheData(Read&& read, size_t& size,
                                                      std::vector<char, Allocator>& bytes) {
    size = 0;
    if (const VkResult result = read(&size, nullptr); result != VK_SUCCESS) {
        size = 0;
        return result;
    }
    try {
        bytes.resize(size);
    } catch (const std::bad_alloc&) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    const VkResult result = read(&size, bytes.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        size = 0;
        return result;
    }
    size = (std::min)(size, bytes.size());
    return result;
}

/// Whether what TryReadVulkanPipelineCacheData read is worth saving over the file: all of the
/// cache with at least the version one header (less is no cache, and would replace a good file
/// with one no driver can use), or part of it after a build overtook the read when that part holds
/// more than the header. A header alone after VK_INCOMPLETE is an empty cache standing in for a
/// full one.
[[nodiscard]] constexpr bool UsableVulkanPipelineCacheData(VkResult result, size_t size) noexcept {
    constexpr size_t header = sizeof(VkPipelineCacheHeaderVersionOne);
    return (result == VK_SUCCESS && size >= header) || (result == VK_INCOMPLETE && size > header);
}

/// Writes a driver pipeline cache file's contents to `out`: `magic`, `version`, then `data` in
/// pieces of `chunk` bytes (at least 1), calling `progress` after each piece. A write the stream
/// takes only part of throws std::ios_base::failure. That sets badbit alone (libstdc++, libc++ and
/// MSVC's STL), so badbit is armed along with failbit: with failbit alone, a last piece cut short
/// by a full disk threw nothing, and the cut file was renamed over the cache.
template <typename Progress>
void WriteVulkanPipelineCacheFile(std::ostream& out, std::span<const char> magic, u32 version,
                                  std::span<const char> data, size_t chunk, Progress&& progress) {
    chunk = (std::max)(chunk, size_t{1});
    out.exceptions(std::ios::failbit | std::ios::badbit);
    out.write(magic.data(), static_cast<std::streamsize>(magic.size()))
        .write(reinterpret_cast<const char*>(&version), sizeof(version));
    progress();
    for (size_t offset = 0; offset < data.size(); offset += chunk) {
        out.write(data.data() + offset,
                  static_cast<std::streamsize>((std::min)(chunk, data.size() - offset)));
        progress();
    }
    // Nothing is written after the last piece: a later output call's sentry would set failbit on
    // its own in libstdc++ and hide that badbit alone was set.
}

} // namespace Vulkan
