// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <new>
#include <utility>
#include <vector>

#include "common/scope_exit.h"

namespace Vulkan {

template <typename Readback, typename Allocator, typename Record>
bool RecordFrameDumpReadback(std::vector<Readback, Allocator>& readbacks, Readback readback,
                             Record&& record) {
    try {
        readbacks.push_back(std::move(readback));
    } catch (const std::bad_alloc&) {
        return false;
    }
    auto rollback = detail::MakeScopeGuard([&] { readbacks.pop_back(); });
    std::forward<Record>(record)();
    rollback.Cancel();
    return true;
}

} // namespace Vulkan
