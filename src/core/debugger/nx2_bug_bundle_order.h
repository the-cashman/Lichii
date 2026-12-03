// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <functional>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace Core::Nx2Debug {

/// No pass number: a sampled texture a compute dispatch read on its own.
inline constexpr u32 BUNDLE_NO_PASS = ~u32{0};

/// Orders a frame dump's sampled textures for a bundle that its size limit may cut short.
///
/// The images are grouped by the pass that sampled them and the groups are visited from the
/// latest pass back, taking one image from every pass before any pass gets a second. A bundle that
/// fits only part of the set then still carries a sample of each pass, and what it makes deeper
/// first is the passes nearest the present, which are the ones a report is about. Images with no
/// pass number (compute dispatches) come first, since a dispatch's storage output usually feeds the
/// frame that recorded it. The order inside a pass is kept.
///
/// `pass_of` holds one pass number per image, in capture order; the returned list is a permutation
/// of `0..pass_of.size()` into capture order.
[[nodiscard]] inline std::vector<u32> PresentFirstOrder(std::span<const u32> pass_of) {
    std::vector<u32> slots(pass_of.size());
    for (u32 i = 0; i < slots.size(); ++i) {
        slots[i] = i;
    }
    std::ranges::stable_sort(slots, std::greater{}, [&](u32 slot) { return pass_of[slot]; });
    std::vector<std::span<const u32>> groups;
    for (u32 begin = 0; begin < slots.size();) {
        u32 end = begin;
        while (end < slots.size() && pass_of[slots[end]] == pass_of[slots[begin]]) {
            ++end;
        }
        groups.emplace_back(slots.data() + begin, end - begin);
        begin = end;
    }
    std::vector<u32> order;
    order.reserve(slots.size());
    for (size_t round = 0; round < pass_of.size(); ++round) {
        bool any = false;
        for (const auto group : groups) {
            if (round < group.size()) {
                order.push_back(group[round]);
                any = true;
            }
        }
        if (!any) {
            break;
        }
    }
    return order;
}

} // namespace Core::Nx2Debug
