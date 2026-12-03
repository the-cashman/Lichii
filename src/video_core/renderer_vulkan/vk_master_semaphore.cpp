// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <string_view>
#include <thread>

#include <ranges>
#include "common/settings.h"
#include "video_core/nx2.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2_split_wait.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_wait_stall.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

constexpr u64 FENCE_RESERVE_SIZE = 8;

// Timeline waits wake this often to read the counter again and check the watchdog.
constexpr u64 WAIT_SLICE_NS = 250'000'000;

namespace {

struct WaitTotals {
    u64 waits{};
    s64 submit_ns{};
    s64 completion_ns{};
    u64 unattributed{};
    s64 unattributed_ns{};
    u64 timeouts{};
    s64 timeout_ns{};
};

std::mutex wait_totals_mutex;
std::array<WaitTotals, static_cast<size_t>(MasterSemaphore::WaitSource::Count)> wait_totals{};

s64 SteadyNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// EDEN_NX2_GPU_WATCHDOG=<seconds>, at least 30; any other value means 45.
std::chrono::seconds WatchdogFromEnvironment() {
    const char* const value = std::getenv("EDEN_NX2_GPU_WATCHDOG");
    if (value == nullptr) {
        return {};
    }
    const std::string_view text{value};
    u32 seconds = 45;
    if (const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), seconds);
        error != std::errc{} || end != text.data() + text.size()) {
        seconds = 45;
    }
    return std::chrono::seconds{(std::max)(seconds, 30u)};
}

} // Anonymous namespace

MasterSemaphore::MasterSemaphore(const Device& device_)
    : device(device_), watchdog{WatchdogFromEnvironment()} {
    if (!device.HasTimelineSemaphore()) {
        static constexpr VkFenceCreateInfo fence_ci{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = nullptr, .flags = 0};
        free_queue.resize(FENCE_RESERVE_SIZE);
        std::ranges::generate(free_queue,
                              [&] { return device.GetLogical().CreateFence(fence_ci); });
        wait_thread = std::jthread([this](std::stop_token token) { WaitThread(token); });
        return;
    }

    static constexpr VkSemaphoreTypeCreateInfo semaphore_type_ci{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .pNext = nullptr,
        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
        .initialValue = 0,
    };
    static constexpr VkSemaphoreCreateInfo semaphore_ci{
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &semaphore_type_ci,
        .flags = 0,
    };
    semaphore = device.GetLogical().CreateSemaphore(semaphore_ci);
    if (watchdog.count() != 0) {
        LOG_INFO(Render_Vulkan, "EDEN_NX2_GPU_WATCHDOG: closing after {} s without GPU progress",
                 watchdog.count());
    }

    if (!Settings::values.renderer_debug) {
        return;
    }
    // Validation layers have a bug where they fail to track resource usage when using timeline
    // semaphores and synchronizing with GetSemaphoreCounterValue. To workaround this issue, have
    // a separate thread waiting for each timeline semaphore value.
    debug_thread = std::jthread([this](std::stop_token stop_token) {
        u64 counter = 0;
        while (!stop_token.stop_requested()) {
            if (semaphore.Wait(counter, 10'000'000)) {
                ++counter;
            }
        }
    });
}

MasterSemaphore::~MasterSemaphore() = default;

void MasterSemaphore::Refresh() {
    if (!semaphore) {
        // If we don't support timeline semaphores, there's nothing to refresh
        return;
    }

    u64 this_tick{};
    u64 counter{};
    do {
        this_tick = gpu_tick.load(std::memory_order_acquire);
        try {
            counter = semaphore.GetCounter();
        } catch (const vk::Exception& exception) {
            if (exception.GetResult() == VK_ERROR_DEVICE_LOST) {
                device.ReportLoss();
            }
            throw;
        }
        // Unchanged: no store, which would take the cache line from the threads reading it.
        if (counter <= this_tick) {
            return;
        }
    } while (!gpu_tick.compare_exchange_weak(this_tick, counter, std::memory_order_release,
                                             std::memory_order_relaxed));
    if (counter > this_tick) {
        Tegra::Nx2PendingWake::Get().OnGpuTick(counter);
    }
}

void MasterSemaphore::Wait(u64 tick) {
    if (!semaphore) {
        // Fast check: already reached the requested tick?
        if (gpu_tick.load(std::memory_order_acquire) >= tick) {
            return;
        }

        const VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::GpuWait};
        u64 last_tick = gpu_tick.load(std::memory_order_relaxed);
        while (gpu_tick.load(std::memory_order_acquire) < tick) {
            gpu_tick.wait(last_tick, std::memory_order_acquire);
            last_tick = gpu_tick.load(std::memory_order_relaxed);
        }
        return;
    }

    // No need to wait if the GPU is ahead of the tick
    if (IsFree(tick)) {
        return;
    }

    // Update the GPU tick and try again
    Refresh();

    if (IsFree(tick)) {
        return;
    }

    // Wait in slices: a driver that kills the channel may neither signal the timeline nor
    // return VK_ERROR_DEVICE_LOST from the wait (NVIDIA 580 after Xid 69 on Pascal, #2396).
    const VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::GpuWait};
    // EDEN_NX2_SPLIT_HWWAIT: the back polls the timeline from a hardware wait first, so its core
    // stays out of deep idle and needs no interrupt and wake to resume.
    namespace SplitWait = VideoCommon::Nx2SplitWait;
    const s64 os_begin = SplitWait::StatsOn() ? SplitWait::NowNs() : 0;
    if (SplitWait::t_on_back && SplitWait::On()) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::microseconds{SplitWait::BudgetUs()};
        const std::chrono::nanoseconds poll{std::chrono::microseconds{SplitWait::PollUs()}};
        bool reached = false;
        do {
            SplitWait::Pause(poll);
            Refresh();
            reached = IsFree(tick);
        } while (!reached && std::chrono::steady_clock::now() < deadline);
        SplitWait::NoteWait(SplitWait::GpuHost, SplitWait::Hw, os_begin, !reached);
        if (reached) {
            return;
        }
    }
    try {
        u64 last_known = KnownGpuTick();
        auto last_progress = std::chrono::steady_clock::now();
        WaitStall stall{last_progress};
        const u64 known_at_start = last_known;
        while (!semaphore.Wait(tick, WAIT_SLICE_NS)) {
            Refresh();
            if (IsFree(tick)) {
                break;
            }
            const auto now = std::chrono::steady_clock::now();
            if (stall.Poll(now)) {
                LogStall(tick, known_at_start, stall.Elapsed(now));
            }
            const u64 known = KnownGpuTick();
            // Only accepted work counts: a tick still waiting to be submitted is not a GPU stall.
            if (known != last_known || tick > accepted_tick.load(std::memory_order_acquire)) {
                last_known = known;
                last_progress = now;
                continue;
            }
            if (watchdog.count() != 0 && now - last_progress >= watchdog) {
                ReportUnresponsive(tick, now - last_progress);
            }
        }
        if (const auto total = stall.End(std::chrono::steady_clock::now())) {
            Refresh();
            LOG_WARNING(Render_Vulkan,
                        "GPU wait for tick {} ended after {} ms; GPU now at tick {}", tick,
                        total->count(), KnownGpuTick());
        }
    } catch (const vk::Exception& exception) {
        if (exception.GetResult() == VK_ERROR_DEVICE_LOST) {
            device.ReportLoss();
        }
        // The throw ends the process; say why first.
        LOG_CRITICAL(Render_Vulkan, "Waiting for GPU tick {} failed: {}", tick, exception.what());
        throw;
    }

    Refresh();
    if (SplitWait::t_on_back) {
        SplitWait::NoteWait(SplitWait::GpuHost, SplitWait::Os, os_begin, false);
    }
}

MasterSemaphore::WaitSample MasterSemaphore::BeginWaitSample(u64 tick) const {
    if (!VideoCommon::Nx2Profile::Enabled() || IsFree(tick)) {
        return {};
    }
    const bool accepted = accepted_tick.load(std::memory_order_acquire) >= tick;
    return {SteadyNs(), accepted};
}

void MasterSemaphore::EndWaitSample(WaitSample sample, u64 tick, WaitSource source,
                                    bool timed_out) const {
    if (sample.begin_ns == 0) {
        return;
    }
    const s64 end_ns = SteadyNs();
    const s64 elapsed_ns = end_ns - sample.begin_ns;
    s64 accepted_at = sample.begin_ns;
    if (!timed_out && !sample.already_accepted) {
        const auto& stamp = recent_acceptances[tick % recent_acceptances.size()];
        if (stamp.tick.load() == tick) {
            accepted_at = stamp.ns.load();
            if (stamp.tick.load() != tick) {
                accepted_at = 0;
            }
        } else {
            accepted_at = 0;
        }
    }

    std::scoped_lock lock{wait_totals_mutex};
    auto& totals = wait_totals[static_cast<size_t>(source)];
    ++totals.waits;
    if (timed_out) {
        ++totals.timeouts;
        totals.timeout_ns += elapsed_ns;
    } else if (accepted_at == 0 || accepted_at > end_ns) {
        ++totals.unattributed;
        totals.unattributed_ns += elapsed_ns;
    } else {
        const s64 submit_ns = (std::max)(accepted_at, sample.begin_ns) - sample.begin_ns;
        totals.submit_ns += submit_ns;
        totals.completion_ns += elapsed_ns - submit_ns;
    }
}

void MasterSemaphore::ReportWaitSamples(double seconds) {
    decltype(wait_totals) window;
    {
        std::scoped_lock lock{wait_totals_mutex};
        window = wait_totals;
        wait_totals = {};
    }
    static constexpr std::array names{"guest readback", "GPU-side readback", "swapchain reuse"};
    const auto ms_per_second = [seconds](s64 ns) { return static_cast<double>(ns) / 1e6 / seconds; };
    for (size_t i = 0; i < window.size(); ++i) {
        const auto& totals = window[i];
        if (totals.waits == 0) {
            continue;
        }
        LOG_INFO(Render_Vulkan,
                 "Vulkan tick waits ({}): {:.1f}/s, pre-accept {:.2f} ms/s, post-accept "
                 "{:.2f} ms/s, unattributed {:.1f}/s ({:.2f} ms/s), submission timeouts "
                 "{:.1f}/s ({:.2f} ms/s)",
                 names[i], static_cast<double>(totals.waits) / seconds,
                 ms_per_second(totals.submit_ns), ms_per_second(totals.completion_ns),
                 static_cast<double>(totals.unattributed) / seconds,
                 ms_per_second(totals.unattributed_ns), static_cast<double>(totals.timeouts) / seconds,
                 ms_per_second(totals.timeout_ns));
    }
}

VkResult MasterSemaphore::SubmitQueue(vk::CommandBuffer& cmdbuf, vk::CommandBuffer& upload_cmdbuf,
                                      VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                                      u64 host_tick) {
    const VideoCommon::Nx2Profile::Scope scope{VideoCommon::Nx2Profile::Zone::QueueSubmit};
    const VkResult result =
        semaphore ? SubmitQueueTimeline(cmdbuf, upload_cmdbuf, signal_semaphore, wait_semaphore,
                                        host_tick)
                  : SubmitQueueFence(cmdbuf, upload_cmdbuf, signal_semaphore, wait_semaphore,
                                     host_tick);
    if (result == VK_SUCCESS) {
        const s64 now = SteadyNs();
        if (VideoCommon::Nx2Profile::Enabled()) {
            auto& stamp = recent_acceptances[host_tick % recent_acceptances.size()];
            stamp.tick.store(0);
            stamp.ns.store(now);
            stamp.tick.store(host_tick);
        }
        accepted_ns.store(now, std::memory_order_relaxed);
        accepted_tick.store(host_tick, std::memory_order_release);
        if (signal_semaphore) {
            present_ns.store(now, std::memory_order_relaxed);
            present_tick.store(host_tick, std::memory_order_relaxed);
            present_submits.fetch_add(1, std::memory_order_relaxed);
        }
    }
    return result;
}

static constexpr VkPipelineStageFlags wait_stage_mask = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

VkResult MasterSemaphore::SubmitQueueTimeline(vk::CommandBuffer& cmdbuf,
                                              vk::CommandBuffer& upload_cmdbuf,
                                              VkSemaphore signal_semaphore,
                                              VkSemaphore wait_semaphore, u64 host_tick) {
    const VkSemaphore timeline_semaphore = *semaphore;

    if (device.HasSynchronization2()) {
        const std::array<VkCommandBufferSubmitInfo, 2> cmdbuffer_infos{{
            {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .pNext = nullptr,
                .commandBuffer = *upload_cmdbuf,
                .deviceMask = 0,
            },
            {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .pNext = nullptr,
                .commandBuffer = *cmdbuf,
                .deviceMask = 0,
            },
        }};

        std::array<VkSemaphoreSubmitInfo, 2> signal_infos{{
            {
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                .pNext = nullptr,
                .semaphore = timeline_semaphore,
                .value = host_tick,
                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .deviceIndex = 0,
            },
            {},
        }};
        u32 num_signal_semaphores = 1;
        if (signal_semaphore) {
            signal_infos[1] = VkSemaphoreSubmitInfo{
                .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
                .pNext = nullptr,
                .semaphore = signal_semaphore,
                .value = 0,
                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .deviceIndex = 0,
            };
            num_signal_semaphores = 2;
        }

        const u32 num_wait_semaphores = wait_semaphore ? 1 : 0;
        const VkSemaphoreSubmitInfo wait_info{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .pNext = nullptr,
            .semaphore = wait_semaphore,
            .value = 0,
            .stageMask = static_cast<VkPipelineStageFlags2>(wait_stage_mask),
            .deviceIndex = 0,
        };

        const VkSubmitInfo2 submit_info2{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .pNext = nullptr,
            .flags = 0,
            .waitSemaphoreInfoCount = num_wait_semaphores,
            .pWaitSemaphoreInfos = num_wait_semaphores ? &wait_info : nullptr,
            .commandBufferInfoCount = static_cast<u32>(cmdbuffer_infos.size()),
            .pCommandBufferInfos = cmdbuffer_infos.data(),
            .signalSemaphoreInfoCount = num_signal_semaphores,
            .pSignalSemaphoreInfos = signal_infos.data(),
        };
        return device.GetGraphicsQueue().Submit2(submit_info2);
    }

    const u32 num_signal_semaphores = signal_semaphore ? 2 : 1;
    const std::array signal_values{host_tick, u64(0)};
    const std::array signal_semaphores{timeline_semaphore, signal_semaphore};

    const std::array cmdbuffers{*upload_cmdbuf, *cmdbuf};

    const u32 num_wait_semaphores = wait_semaphore ? 1 : 0;
    // Pointers must be null when the count is zero (best-practices)
    const VkSemaphore* p_wait_sems =
        (num_wait_semaphores > 0) ? &wait_semaphore : nullptr;
    const VkPipelineStageFlags* p_wait_masks =
        (num_wait_semaphores > 0) ? &wait_stage_mask : nullptr;
    const VkSemaphore* p_signal_sems =
        (num_signal_semaphores > 0) ? signal_semaphores.data() : nullptr;
    const u64 wait_zero = 0; // dummy for binary wait
    const VkTimelineSemaphoreSubmitInfo timeline_si{
        .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreValueCount = num_wait_semaphores,
        .pWaitSemaphoreValues    = num_wait_semaphores ? &wait_zero : nullptr,
        .signalSemaphoreValueCount = num_signal_semaphores,
        .pSignalSemaphoreValues = signal_values.data(),
    };
    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = &timeline_si,
        .waitSemaphoreCount = num_wait_semaphores,
        .pWaitSemaphores = p_wait_sems,
        .pWaitDstStageMask = p_wait_masks,
        .commandBufferCount = static_cast<u32>(cmdbuffers.size()),
        .pCommandBuffers = cmdbuffers.data(),
        .signalSemaphoreCount = num_signal_semaphores,
        .pSignalSemaphores = p_signal_sems,
    };

    return device.GetGraphicsQueue().Submit(submit_info);
}

VkResult MasterSemaphore::SubmitQueueFence(vk::CommandBuffer& cmdbuf,
                                           vk::CommandBuffer& upload_cmdbuf,
                                           VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                                           u64 host_tick) {
    if (device.HasSynchronization2()) {
        const std::array<VkCommandBufferSubmitInfo, 2> cmdbuffer_infos{{
            {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .pNext = nullptr,
                .commandBuffer = *upload_cmdbuf,
                .deviceMask = 0,
            },
            {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
                .pNext = nullptr,
                .commandBuffer = *cmdbuf,
                .deviceMask = 0,
            },
        }};

        const u32 num_signal_semaphores = signal_semaphore ? 1 : 0;
        const VkSemaphoreSubmitInfo signal_info{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .pNext = nullptr,
            .semaphore = signal_semaphore,
            .value = 0,
            .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .deviceIndex = 0,
        };

        const u32 num_wait_semaphores = wait_semaphore ? 1 : 0;
        const VkSemaphoreSubmitInfo wait_info{
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
            .pNext = nullptr,
            .semaphore = wait_semaphore,
            .value = 0,
            .stageMask = static_cast<VkPipelineStageFlags2>(wait_stage_mask),
            .deviceIndex = 0,
        };

        const VkSubmitInfo2 submit_info2{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
            .pNext = nullptr,
            .flags = 0,
            .waitSemaphoreInfoCount = num_wait_semaphores,
            .pWaitSemaphoreInfos = num_wait_semaphores ? &wait_info : nullptr,
            .commandBufferInfoCount = static_cast<u32>(cmdbuffer_infos.size()),
            .pCommandBufferInfos = cmdbuffer_infos.data(),
            .signalSemaphoreInfoCount = num_signal_semaphores,
            .pSignalSemaphoreInfos = num_signal_semaphores ? &signal_info : nullptr,
        };

        auto fence = GetFreeFence();
        auto result = device.GetGraphicsQueue().Submit2(submit_info2, *fence);

        if (result == VK_SUCCESS) {
            std::scoped_lock lock{wait_mutex};
            wait_queue.emplace(host_tick, std::move(fence));
            wait_cv.notify_one();
        }

        return result;
    }

    const u32 num_signal_semaphores = signal_semaphore ? 1 : 0;
    const u32 num_wait_semaphores = wait_semaphore ? 1 : 0;

    const VkSemaphore* p_wait_sems =
            (num_wait_semaphores > 0) ? &wait_semaphore : nullptr;
    const VkPipelineStageFlags* p_wait_masks =
        (num_wait_semaphores > 0) ? &wait_stage_mask : nullptr;
    const VkSemaphore* p_signal_sems =
        (num_signal_semaphores > 0) ? &signal_semaphore : nullptr;
    const std::array cmdbuffers{*upload_cmdbuf, *cmdbuf};

    const VkSubmitInfo submit_info{
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .pNext = nullptr,
        .waitSemaphoreCount = num_wait_semaphores,
        .pWaitSemaphores = p_wait_sems,
        .pWaitDstStageMask = p_wait_masks,
        .commandBufferCount = static_cast<u32>(cmdbuffers.size()),
        .pCommandBuffers = cmdbuffers.data(),
        .signalSemaphoreCount = num_signal_semaphores,
        .pSignalSemaphores = p_signal_sems,
    };

    auto fence = GetFreeFence();
    auto result = device.GetGraphicsQueue().Submit(submit_info, *fence);

    if (result == VK_SUCCESS) {
        std::scoped_lock lock{wait_mutex};
        wait_queue.emplace(host_tick, std::move(fence));
        wait_cv.notify_one();
    }

    return result;
}

void MasterSemaphore::WaitThread(std::stop_token token) {
    while (!token.stop_requested()) {
        u64 host_tick;
        vk::Fence fence;
        {
            std::unique_lock lock{wait_mutex};
            wait_cv.wait(lock, token, [this] { return !wait_queue.empty(); });
            if (token.stop_requested()) {
                return;
            }
            std::tie(host_tick, fence) = std::move(wait_queue.front());
            wait_queue.pop();
        }

        fence.Wait();
        fence.Reset();

        {
            std::scoped_lock lock{free_mutex};
            free_queue.push_front(std::move(fence));
            gpu_tick.store(host_tick, std::memory_order_release);
        }
        gpu_tick.notify_one();
        Tegra::Nx2PendingWake::Get().OnGpuTick(host_tick);
    }
}

void MasterSemaphore::LogStall(u64 tick, u64 known_at_start,
                              std::chrono::milliseconds elapsed) const {
    const s64 now = SteadyNs();
    const auto ago_ms = [now](const std::atomic<s64>& ns) {
        const s64 value = ns.load(std::memory_order_acquire);
        return value == 0 ? s64{-1} : (now - value) / 1'000'000;
    };
    LOG_WARNING(Render_Vulkan,
                "GPU wait for tick {} has run {} ms; GPU at tick {} (was {} when the wait began), "
                "current tick {}, last accepted submit tick {} ({} ms ago), last submit that "
                "signals a present tick {} ({} ms ago, {} so far)",
                tick, elapsed.count(), KnownGpuTick(), known_at_start, CurrentTick(),
                accepted_tick.load(std::memory_order_acquire), ago_ms(accepted_ns),
                present_tick.load(std::memory_order_acquire), ago_ms(present_ns),
                present_submits.load(std::memory_order_acquire));
}

void MasterSemaphore::ReportUnresponsive(u64 tick,
                                         std::chrono::steady_clock::duration stalled) const {
    const s64 now = SteadyNs();
    const auto ago_ms = [now](const std::atomic<s64>& ns) {
        const s64 value = ns.load(std::memory_order_acquire);
        return value == 0 ? s64{-1} : (now - value) / 1'000'000;
    };
    LOG_CRITICAL(Render_Vulkan,
                 "GPU unresponsive: tick {} not reached after {} s without progress; GPU at tick "
                 "{}, last accepted submit tick {} ({} ms ago), last present submit tick {} ({} "
                 "ms ago, {} present submits)",
                 tick, std::chrono::duration_cast<std::chrono::seconds>(stalled).count(),
                 KnownGpuTick(), accepted_tick.load(std::memory_order_acquire), ago_ms(accepted_ns),
                 present_tick.load(std::memory_order_acquire), ago_ms(present_ns),
                 present_submits.load(std::memory_order_acquire));
    device.ReportUnresponsive();
}

vk::Fence MasterSemaphore::GetFreeFence() {
    std::scoped_lock lock{free_mutex};
    if (free_queue.empty()) {
        static constexpr VkFenceCreateInfo fence_ci{
            .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .pNext = nullptr, .flags = 0};
        return device.GetLogical().CreateFence(fence_ci);
    }

    auto fence = std::move(free_queue.back());
    free_queue.pop_back();
    return fence;
}

} // namespace Vulkan
