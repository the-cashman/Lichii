// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstring>
#include <memory>
#include <span>
#include <variant>
#include <vector>
#include "video_core/buffer_cache/texel_view_cache.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

struct DescriptorAddress {
    VkDeviceAddress address;
    VkDeviceSize range;
    VkFormat format;
};

union DescriptorUpdateEntry {
    DescriptorUpdateEntry() = default;
    DescriptorUpdateEntry(VkDescriptorImageInfo image_) : image{image_} {}
    DescriptorUpdateEntry(VkDescriptorBufferInfo buffer_) : buffer{buffer_} {}
    DescriptorUpdateEntry(VkBufferView texel_buffer_) : texel_buffer{texel_buffer_} {}
    DescriptorUpdateEntry(DescriptorAddress address_) : address{address_} {}
    std::monostate empty{};
    VkDescriptorImageInfo image;
    VkDescriptorBufferInfo buffer;
    VkBufferView texel_buffer;
    DescriptorAddress address;
};

class UpdateDescriptorQueue final {
    // This should be plenty for the vast majority of cases. Most desktop platforms only
    // provide up to 3 swapchain images.
    static constexpr size_t FRAMES_IN_FLIGHT = 8;

public:
    static constexpr size_t GUEST_FRAME_PAYLOAD_SIZE = 0x80000;
    static constexpr size_t COMPUTE_FRAME_PAYLOAD_SIZE = 0x20000;

    explicit UpdateDescriptorQueue(const Device& device_, size_t frame_payload_size_,
                                   bool supports_descriptor_buffer_ = false);
    ~UpdateDescriptorQueue();

    [[nodiscard]] bool UsesDescriptorBuffer() const noexcept {
        return use_descriptor_buffer;
    }

    void TickFrame();
    void Acquire(Scheduler& scheduler, size_t required_entries = 0,
                 bool use_descriptor_buffer_ = false);

    const DescriptorUpdateEntry* UpdateData() const noexcept {
        return upload_start;
    }

    size_t UpdateCount() const noexcept {
        return upload_start ? static_cast<size_t>(payload_cursor - upload_start) : 0;
    }

    [[nodiscard]] bool HasRejectedTexelBuffer() const noexcept {
        return rejected_texel_buffer;
    }

    void RejectTexelBuffer() {
        rejected_texel_buffer = true;
        AddTexelBuffer(VK_NULL_HANDLE);
    }

    void ReplaceSampledImage(size_t entry, VkImageView image_view) {
        upload_start[entry].image.imageView = image_view;
    }

    void AddSampledImage(VkImageView image_view, VkSampler sampler) {
        *(payload_cursor++) = VkDescriptorImageInfo{
            .sampler = sampler,
            .imageView = image_view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
    }

    void AddImage(VkImageView image_view) {
        *(payload_cursor++) = VkDescriptorImageInfo{
            .sampler = VK_NULL_HANDLE,
            .imageView = image_view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
    }

    void AddBuffer(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size) {
        *(payload_cursor++) = VkDescriptorBufferInfo{
            .buffer = buffer,
            .offset = offset,
            .range = size,
        };
    }

    void AddBuffer(VkBuffer buffer, VkDeviceAddress base_address, VkDeviceSize offset,
                   VkDeviceSize size) {
        if (!use_descriptor_buffer) {
            AddBuffer(buffer, offset, size);
            return;
        }
        *(payload_cursor++) = DescriptorAddress{
            .address = base_address == 0 ? 0 : base_address + offset,
            .range = base_address == 0 ? VK_WHOLE_SIZE : size,
            .format = VK_FORMAT_UNDEFINED,
        };
    }

    void AddTexelBuffer(VkBufferView texel_buffer) {
        *(payload_cursor++) = texel_buffer;
    }

    /// Adds a texel buffer view with its stamp, so the draw refreshes it where its binding is
    /// recorded: a tick can complete between the bind and the record, and the stamp taken at the
    /// bind would then read as finished while the draw still reads the view. The stamp is held, so
    /// a sweep that drops its cache entry in between leaves nothing dangling.
    void AddTexelBuffer(VkBufferView texel_buffer,
                        std::shared_ptr<VideoCommon::TexelViewStamp> stamp) {
        *(payload_cursor++) = texel_buffer;
        texel_stamps.Add(std::move(stamp));
    }

    /// Stamps the texel buffer views this draw binds with the tick it records in, and forgets them.
    void RestampTexelViews(u64 stamp) {
        texel_stamps.Restamp(stamp);
    }

    /// Adds entries recorded from an earlier payload (a pipeline's cached image bindings).
    void AddEntries(const DescriptorUpdateEntry* entries, size_t count) {
        payload_cursor = std::copy_n(entries, count, payload_cursor);
    }

    /// Drops the entries added after the first `count` of this draw (EDEN_NX2_CHAIN_KEEP verify).
    void Rewind(size_t count) {
        payload_cursor = upload_start + count;
    }

    /// Adds an entry kept as raw bytes (TextureCache::BindingMemo::payload).
    void AddPayload(const void* entry) {
        std::memcpy(static_cast<void*>(payload_cursor++), entry, sizeof(DescriptorUpdateEntry));
    }

    /// The entry added last.
    [[nodiscard]] const DescriptorUpdateEntry& Last() const noexcept {
        return payload_cursor[-1];
    }

    void AddTexelBuffer(VkBufferView texel_buffer, VkDeviceAddress base_address,
                        VkDeviceSize offset, VkDeviceSize size, VkFormat format) {
        if (!use_descriptor_buffer) {
            AddTexelBuffer(texel_buffer);
            return;
        }
        *(payload_cursor++) = DescriptorAddress{
            .address = base_address == 0 ? 0 : base_address + offset,
            .range = base_address == 0 ? VK_WHOLE_SIZE : size,
            .format = format,
        };
    }

private:
    const Device& device;
    size_t frame_payload_size;
    const size_t maximum_frame_payload_size;
    const bool supports_descriptor_buffer;
    bool use_descriptor_buffer{false};
    bool rejected_texel_buffer{};
    size_t frame_index{0};
    DescriptorUpdateEntry* payload_cursor = nullptr;
    DescriptorUpdateEntry* payload_start = nullptr;
    DescriptorUpdateEntry* upload_start = nullptr;
    VideoCommon::TexelViewStamps texel_stamps;
    std::unique_ptr<DescriptorUpdateEntry[]> payload;
    bool growth_disabled{};
    bool fallback_reported{};
};

// TODO: should these be separate classes instead?
using GuestDescriptorQueue = UpdateDescriptorQueue;
using ComputePassDescriptorQueue = UpdateDescriptorQueue;

} // namespace Vulkan
