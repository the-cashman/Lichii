// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/common_types.h"

namespace Vulkan {

template <typename Entry, typename Allocator = std::allocator<Entry>>
struct StagingBufferEntries {
    bool RetireDeferred(u64 index, u64 tick) noexcept {
        static_assert(std::is_nothrow_move_constructible_v<Entry>);
        const auto entry = deferred.find(index);
        if (entry == deferred.end() || entry->second.retired) {
            return false;
        }
        entry->second.tick = tick;
        try {
            entries.push_back(std::move(entry->second));
            deferred.erase(entry);
            return true;
        } catch (const std::bad_alloc&) {
        } catch (const std::length_error&) {
        }
        entry->second.retired = true;
        ++retired_count;
        return true;
    }

    void ReapRetired(const auto& is_free) {
        for (auto it = deferred.begin(); retired_count != 0 && it != deferred.end();) {
            if (it->second.retired && is_free(it->second.tick)) {
                it = deferred.erase(it);
                --retired_count;
            } else {
                ++it;
            }
        }
    }

    std::vector<Entry, Allocator> entries;
    /// Handed out deferred, by index, until FreeDeferred: lookups don't scan them. Tens of
    /// thousands of copies of GPU-written command list pages stay held in Hyrule Warriors:
    /// Age of Imprisonment fights, which made each dispatch's copies scan them all.
    std::unordered_map<u64, Entry> deferred{};
    size_t retired_count{};
    size_t delete_index{};
    size_t iterate_index{};
};

} // namespace Vulkan
