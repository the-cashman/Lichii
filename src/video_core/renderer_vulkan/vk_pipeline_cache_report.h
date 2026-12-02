// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <new>
#include <utility>

#include "common/scope_exit.h"

namespace Vulkan {

template <typename Report>
[[nodiscard]] auto MakeRuntimePipelineReportGuard(Report report) {
    return detail::MakeScopeGuard([report = std::move(report)] {
        try {
            report();
        } catch (const std::bad_alloc&) {
        }
    });
}

} // namespace Vulkan
