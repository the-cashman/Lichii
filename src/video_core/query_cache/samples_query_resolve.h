// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <span>

namespace VideoCommon {

template <typename Query, typename GetReport, typename Resolve>
void ResolveSamplesQueryRanges(std::span<const size_t> reports, std::span<const size_t> resets,
                               const Query* live_query, bool has_carry, GetReport&& get_report,
                               Resolve&& resolve) {
    size_t packed_offset = 0;
    const auto resolve_range = [&](std::span<const size_t> range, const Query* live) {
        if (range.empty() && !live) {
            return;
        }
        const auto& longest_prefix = live ? *live : get_report(range.back());
        const bool scan = live || has_carry || longest_prefix.size_slots > 1;
        resolve(range, longest_prefix, packed_offset, has_carry, scan);
        packed_offset += longest_prefix.size_slots;
    };

    size_t first_report = 0;
    for (const size_t reset : resets) {
        resolve_range(reports.subspan(first_report, reset - first_report), nullptr);
        first_report = reset;
        has_carry = false;
    }
    resolve_range(reports.subspan(first_report), live_query);
}

} // namespace VideoCommon
