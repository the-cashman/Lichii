// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <queue>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/settings.h"
#include "common/thread.h"
#include "video_core/delayed_destruction_ring.h"
#include "video_core/fence_forced_wait.h"
#include "video_core/gpu.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/syncpoint_manager.h"
#include "video_core/nx2_async_readback.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_profile.h"
#include "video_core/nx2_query_fast.h"
#include "video_core/nx2_reactive.h"
#include "video_core/rasterizer_interface.h"

namespace VideoCommon {

/// EDEN_NX2_GPU_PROFILE: what the fence manager does with each SignalFence, logged per second
/// every 10 s by the thread that signals.
namespace Nx2FenceStats {
enum Stat : u32 {
    Signals,         ///< SignalFence calls
    Skipped,         ///< Empty fences not made (SkipEmptyFence)
    Real,            ///< Fences with downloads or query results: they wait for the host GPU
    Stubbed,         ///< Fences with only queued work (no host GPU wait)
    ForcedSkip,      ///< Of Stubbed: the 64th empty fence in a row
    QueryWork,       ///< Of Stubbed: query host syncs
    QueuedOperations, ///< Of Stubbed: queued operations
    Accurate,        ///< Of Stubbed: accurate GPU fences (callbacks wait for the fence)
    Folded,          ///< Of Stubbed: work added to the newest queued fence (EDEN_NX2_FENCE_FOLD)
    Inlined,         ///< Of Stubbed: work run at once, nothing queued (EDEN_NX2_FENCE_FOLD)
    Syncpoints,      ///< SignalSyncPoint calls
    SyncpointGuestNs, ///< Time in the guest increment's actions (the present's composite too)
    Count,
};
inline std::array<std::atomic<u64>, Count> g_stats{};
inline std::atomic<u64> g_window_start{};

inline void Add(Stat stat, u64 amount = 1) {
    g_stats[stat].fetch_add(amount, std::memory_order_relaxed);
}

inline void MaybeReport() {
    const u64 now = Nx2Profile::Now();
    u64 start = g_window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        g_window_start.compare_exchange_strong(start, now);
        return;
    }
    if (now - start < 10'000'000'000ULL || !g_window_start.compare_exchange_strong(start, now)) {
        return;
    }
    const double seconds = static_cast<double>(now - start) / 1e9;
    std::array<double, Count> rate{};
    for (u32 i = 0; i < Count; ++i) {
        rate[i] = static_cast<double>(g_stats[i].exchange(0, std::memory_order_relaxed)) / seconds;
    }
    LOG_INFO(HW_GPU,
             "Fences per second: {:.0f} signals, {:.0f} skipped, {:.0f} waiting for the host "
             "GPU, {:.0f} stubbed (64th skip {:.0f}, query syncs {:.0f}, queued operations {:.0f}, "
             "accurate {:.0f}; folded {:.0f}, inline {:.0f}) | syncpoint increments {:.0f}, guest "
             "actions {:.1f} ms",
             rate[Signals], rate[Skipped], rate[Real], rate[Stubbed], rate[ForcedSkip],
             rate[QueryWork], rate[QueuedOperations], rate[Accurate], rate[Folded], rate[Inlined],
             rate[Syncpoints], rate[SyncpointGuestNs] / 1e6);
}
} // namespace Nx2FenceStats

class FenceBase {
public:
    explicit FenceBase(bool is_stubbed_) : is_stubbed{is_stubbed_} {}

    bool IsStubbed() const {
        return is_stubbed;
    }

protected:
    bool is_stubbed;
};

template <typename Traits>
class FenceManager {
    using TFence = typename Traits::FenceType;
    using TTextureCache = typename Traits::TextureCacheType;
    using TBufferCache = typename Traits::BufferCacheType;
    using TQueryCache = typename Traits::QueryCacheType;
    static constexpr bool can_async_check = Traits::HAS_ASYNC_CHECK;

public:
    /// Notify the fence manager about a new frame
    void TickFrame() {
        std::unique_lock lock(ring_guard);
        delayed_destruction_ring.Tick();
        Nx2Reactive::g_frame.fetch_add(1, std::memory_order_relaxed);
    }

    // Unlike other fences, this one doesn't
    void SignalOrdering() {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<false>();
        }
        std::scoped_lock lock{buffer_cache.mutex};
        buffer_cache.AccumulateFlushes();
    }

    void SignalReference() {
        std::function<void()> do_nothing([] {});
        SignalFence(std::move(do_nothing));
    }

    void SyncOperation(std::function<void()>&& func) {
        // Not only the GPU thread queues these (query cache work runs elsewhere too), while
        // SignalFence moves the list into pending_operations: unguarded, the list was corrupted
        // and the fencing thread crashed walking it. Its own lock, held for no callbacks.
        std::scoped_lock lock{uncommitted_guard};
        uncommitted_operations.emplace_back(std::move(func));
    }

    void SignalFence(std::function<void()>&& func) {
        SignalFenceImpl(std::move(func), false);
    }

private:
    /// `forced_wait`: the fence of WaitPendingFences(true) with EDEN_NX2_FENCE_FORCED_WAIT on
    /// (fence_forced_wait.h, Lichii #2818), whose caller blocks until `func` runs. It is always
    /// delayed: with fences that run their operation at once (Immediate, or Default below High
    /// accuracy) `func` ran inside this call, so the forced wait returned without waiting for
    /// anything and the code after it read GPU results the downloads had not brought yet. Delayed,
    /// `func` runs on the fencing thread once this fence and every fence before it have retired.
    void SignalFenceImpl(std::function<void()>&& func, bool forced_wait) {
        Nx2Profile::Scope profile_scope{Nx2Profile::Zone::Fence};
        const bool profiling = Nx2Profile::Enabled();
        if (profiling) [[unlikely]] {
            Nx2FenceStats::Add(Nx2FenceStats::Signals);
            Nx2FenceStats::MaybeReport();
        }
        // A guest read waits for downloads to land (Nx2Reactive::WaitLanding): submit the
        // deferred work now rather than at the end of the batching window.
        if (Nx2Reactive::GetLanding().waiters.load(std::memory_order_relaxed) != 0) {
            SubmitDeferredWork();
        }
        // A fence that writes a fence-flagged query report is never skipped as empty: a skipped
        // fence runs its operation at once, before the host GPU has run the work the report
        // follows, and Ocarina of Time then reads a wrong report (white flashes on leaves and walls
        // at low GPU accuracy).
        const bool delay_by_setting =
            VideoCore::g_signaling_query_report_fence || SettingDelaysFences();
        const bool delay_fence = delay_by_setting || forced_wait;
        if (!delay_fence && VideoCore::ForcedWait::t_compute_release) {
            // A compute release run at once lands before the host GPU ran the dispatch: how far
            // the GPU must get for it to be true (EDEN_NX2_FENCE_FORCED_WAIT=2). Recorded whatever
            // the mode, so an in-run A/B flip never meets a stale tick.
            const u64 tick = GpuTickNow();
            u64 seen = inline_release_tick.load(std::memory_order_relaxed);
            while (tick > seen && !inline_release_tick.compare_exchange_weak(
                                      seen, tick, std::memory_order_release,
                                      std::memory_order_relaxed)) {
            }
        }
        if constexpr (!can_async_check) {
            TryReleasePendingFences<false>();
        }
        auto [should_flush, committed_flushes] = CommitCacheFlushes();
        skip_refusal.store(Nx2FenceStats::Accurate, std::memory_order_relaxed);
        if (Nx2Profile::Enabled()) {
            NoteFenceDecision(delay_fence, committed_flushes);
        }
        if (!delay_fence && committed_flushes == 0 && SkipEmptyFence()) {
            Nx2Profile::Scope skipped_scope{Nx2Profile::Zone::FenceSkipped};
            if (profiling) [[unlikely]] {
                Nx2FenceStats::Add(Nx2FenceStats::Skipped);
            }
            func();
            rasterizer.InvalidateGPUCache();
            return;
        }
        skipped_fences = 0;
        should_flush |= query_cache.HasUncommittedFlushes();
        query_cache.CommitAsyncFlushes();
        const bool stubbed = !should_flush && committed_flushes == 0;
        if (profiling) [[unlikely]] {
            Nx2FenceStats::Add(stubbed ? Nx2FenceStats::Stubbed : Nx2FenceStats::Real);
            if (stubbed) {
                Nx2FenceStats::Add(skip_refusal.load(std::memory_order_relaxed));
            }
        }
        if constexpr (can_async_check) {
            if (stubbed && FenceFold()) {
                // As the made fence below: its callback runs now, before its queued work.
                if (!delay_fence) {
                    func();
                }
                FoldStubbedFence(delay_fence, func);
                // A forced wait's caller submits the deferred work itself right after this.
                if (delay_by_setting) {
                    SubmitDeferredWork();
                }
                rasterizer.InvalidateGPUCache();
                return;
            }
        }
        TFence new_fence = CreateFence(!should_flush);
        if constexpr (can_async_check) {
            guard.lock();
        }
        {
            std::scoped_lock lock{uncommitted_guard};
            if (delay_fence) {
                uncommitted_operations.emplace_back(std::move(func));
            }
            pending_operations.emplace_back(std::move(uncommitted_operations));
            if (!spare_operations.empty()) {
                uncommitted_operations = std::move(spare_operations.back());
                spare_operations.pop_back();
            } else {
                uncommitted_operations = OperationList{}; // moved-from: make it empty explicitly
                uncommitted_operations.reserve(64);
            }
        }
        pending_flushes.push_back(committed_flushes);
        if constexpr (can_async_check) {
            pending_query_pops.push_back(1);
        }
        if (committed_flushes != 0) {
            downloads_in_flight.fetch_add(1, std::memory_order_relaxed);
        }
        QueueFence(new_fence);
        if (!delay_fence) {
            func();
        }
        fences.push(std::move(new_fence));
        if (should_flush) {
            rasterizer.FlushCommands();
        }
        if constexpr (can_async_check) {
            // The fencing thread waits for the host GPU while it has fences: it needs waking (a
            // system call) only when it waits for fences to be made.
            const bool wake = fence_thread_waiting;
            guard.unlock();
            if (wake) {
                cv.notify_all();
            }
        }
        // A forced wait's caller submits the deferred work itself right after this returns.
        if (delay_by_setting) {
            SubmitDeferredWork();
        }
        rasterizer.InvalidateGPUCache();
    }

public:
    void SignalSyncPoint(u32 value) {
        // The id comes from a command list (the 3D engine's sync method, the puller's fence
        // action). Past the syncpoint table, the increment would walk memory after it as an
        // action list; command words read wrong carry any id (Splatoon Raiders on Linux).
        if (value >= Tegra::Host1x::SyncpointManager::NUM_MAX_SYNCPOINTS) {
            LOG_ERROR(HW_GPU, "Signal of syncpoint {} past the table, ignored", value);
            return;
        }
        // The guest sees the guest value (nx2:syncpt, the present's fence wait); its actions run
        // here, the present's composite and frame tick among them. The host value goes with the
        // fence: with accurate fences it joins the newest queued fence (FoldStubbedFence).
        if (Nx2Profile::Enabled()) [[unlikely]] {
            const u64 start = Nx2Profile::Now();
            syncpoint_manager.IncrementGuest(value);
            Nx2FenceStats::Add(Nx2FenceStats::Syncpoints);
            Nx2FenceStats::Add(Nx2FenceStats::SyncpointGuestNs, Nx2Profile::Now() - start);
        } else {
            syncpoint_manager.IncrementGuest(value);
        }
        std::function<void()> func([this, value] { syncpoint_manager.IncrementHost(value); });
        SignalFence(std::move(func));
    }

    /// Tests only: runs on the fencing thread, with guard held, each time it found no fences and
    /// is about to sleep.
    void SetFenceThreadSleepHookForTest(std::function<void()> hook) {
        std::scoped_lock lock{guard};
        fence_thread_sleep_hook = std::move(hook);
    }

    void WaitPendingFences([[maybe_unused]] bool force) {
        if constexpr (!can_async_check) {
            TryReleasePendingFences<true>();
        } else {
            if (!force) {
                return;
            }
            using namespace VideoCore::ForcedWait;
            const Site site = t_site;
            const auto began = std::chrono::steady_clock::now();
            // With fences the setting delays, the wait already waits, whatever the mode.
            const Mode mode = SettingDelaysFences() ? Mode::Off : CurrentMode();
            if (mode == Mode::Narrow && (site == Site::TriggerWait || site == Site::TriggerQueued)) {
                // Only while no download is in flight: one queued at an earlier fence lands when
                // the fencing thread releases that fence, which the narrow wait does not wait for.
                if (downloads_in_flight.load(std::memory_order_acquire) != 0) {
                    NoteNarrow(NarrowDownloads);
                } else {
                    const u64 tick = inline_release_tick.load(std::memory_order_acquire);
                    if (tick == 0 || GpuTickDone(tick)) {
                        NoteNarrow(NarrowPassed);
                        NoteForcedWait(site, mode, began);
                        return;
                    }
                    if (WaitGpuTick(tick)) {
                        NoteNarrow(NarrowWaited);
                        NoteForcedWait(site, mode, began);
                        return;
                    }
                    NoteNarrow(NarrowNotBack);
                }
            }
            std::mutex wait_mutex;
            std::condition_variable wait_cv;
            std::atomic<bool> wait_finished{};
            std::function<void()> func([&] {
                std::scoped_lock lk(wait_mutex);
                wait_finished.store(true, std::memory_order_relaxed);
                wait_cv.notify_all();
            });
            SignalFenceImpl(std::move(func), mode != Mode::Off);
            // The fence's commands can be held back by a deferred flush that only this thread
            // submits. The fencing thread waits for that submission before releasing the fence,
            // so waiting here without submitting deadlocks (Ocarina of Time entering gameplay).
            SubmitDeferredWork();
            std::unique_lock lk(wait_mutex);
            wait_cv.wait(
                lk, [&wait_finished] { return wait_finished.load(std::memory_order_relaxed); });
            NoteForcedWait(site, mode, began);
        }
    }

protected:
    explicit FenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_,
                          TTextureCache& texture_cache_, TBufferCache& buffer_cache_,
                          TQueryCache& query_cache_)
        : rasterizer{rasterizer_}, gpu{gpu_}, syncpoint_manager{gpu.Host1x().GetSyncpointManager()},
          texture_cache{texture_cache_}, buffer_cache{buffer_cache_}, query_cache{query_cache_} {
        if constexpr (can_async_check) {
            fence_thread =
                std::jthread([this](std::stop_token token) { ReleaseThreadFunc(token); });
        }
    }

    virtual ~FenceManager() {
        if constexpr (can_async_check) {
            if (fence_thread.joinable()) {
                // Too late to be safe: the derived destructor has run, and IsFenceSignaled and
                // WaitFence are pure again.
                LOG_ERROR(HW_GPU, "The fencing thread outlived the derived fence manager's "
                                  "destructor, which must call StopFenceThread first");
            }
        }
        StopFenceThread();
    }

    /// Stops and joins the fencing thread; later calls do nothing. A derived class must call it
    /// first in its destructor: the thread calls IsFenceSignaled and WaitFence while it releases
    /// fences, and once the derived destructor has run they are this class's pure functions.
    void StopFenceThread() {
        if constexpr (can_async_check) {
            if (!fence_thread.joinable()) {
                return;
            }
            {
                // Under guard, as the fencing thread reads it before it sleeps: requested between
                // that read and the sleep, the stop and its notify were lost, and the join never
                // returned (closing a game, and once in a while the split_fence_wait test).
                std::scoped_lock lock{guard};
                fence_thread.request_stop();
            }
            cv.notify_all();
            fence_thread.join();
        }
    }

    /// Creates a Fence Interface, does not create a backend fence if 'is_stubbed' is
    /// true
    virtual TFence CreateFence(bool is_stubbed) = 0;
    /// Queues a fence into the backend if the fence isn't stubbed.
    virtual void QueueFence(TFence& fence) = 0;
    /// Notifies that the backend fence has been signaled/reached in host GPU.
    virtual bool IsFenceSignaled(TFence& fence) const = 0;
    /// Waits until a fence has been signalled by the host GPU.
    virtual void WaitFence(TFence& fence) = 0;
    /// Submits work whose submission the backend deferred (called before blocking on a fence).
    virtual void SubmitDeferredWork() {}

    VideoCore::RasterizerInterface& rasterizer;
    Tegra::GPU& gpu;
    Tegra::Host1x::SyncpointManager& syncpoint_manager;
    TTextureCache& texture_cache;
    TBufferCache& buffer_cache;
    TQueryCache& query_cache;

private:
    template <bool force_wait>
    void TryReleasePendingFences() {
        while (!fences.empty()) {
            TFence& current_fence = fences.front();
            if (ShouldWait() && !IsFenceSignaled(current_fence)) {
                if constexpr (force_wait) {
                    WaitFence(current_fence);
                } else {
                    return;
                }
            }
            VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            PopAsyncFlushes(pending_flushes.front());
            if (pending_flushes.front() != 0) {
                downloads_in_flight.fetch_sub(1, std::memory_order_release);
            }
            pending_flushes.pop_front();
            auto operations = std::move(pending_operations.front());
            pending_operations.pop_front();
            for (auto& operation : operations) {
                operation();
            }
            {
                std::unique_lock lock(ring_guard);
                delayed_destruction_ring.Push(std::move(current_fence));
            }
            fences.pop();
        }
    }

    void ReleaseThreadFunc(std::stop_token stop_token) {
        Common::SetCurrentThreadName("GPUFencingThread");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        Common::SetCurrentThreadToPerformanceCores();

        // Every fence the host GPU has already passed is released together: Switch 2 titles
        // signal thousands a second and the host GPU completes them in bursts, so each cache's
        // lock is taken once per burst instead of once per fence (the GPU thread, which holds
        // them for nearly every command, spun, slept and woke this thread for each one).
        // EDEN_NX2_FENCE_BATCH=0: one fence at a time (for comparisons).
        static const size_t MaxBatch = [] {
            const char* value = std::getenv("EDEN_NX2_FENCE_BATCH");
            return value != nullptr && value[0] == '0' ? size_t{1} : size_t{64};
        }();
        struct Released {
            TFence fence;
            OperationList operations;
            u8 flushes;
            u32 query_pops; ///< Query cache entries: one per fence, folded ones included
        };
        std::vector<Released> batch;
        batch.reserve(MaxBatch);
        const auto take_front = [&] {
            batch.push_back({std::move(fences.front()), std::move(pending_operations.front()),
                             pending_flushes.front(), pending_query_pops.front()});
            fences.pop();
            pending_operations.pop_front();
            pending_flushes.pop_front();
            pending_query_pops.pop_front();
        };
        while (!stop_token.stop_requested()) {
            {
                std::unique_lock lock(guard);
                // Work the GPU thread runs inline (FoldStubbedFence) goes before any fence
                // queued meanwhile.
                const auto can_release = [&] {
                    fence_thread_waiting =
                        !stop_token.stop_requested() && (fences.empty() || inline_running);
                    if (fence_thread_waiting && fence_thread_sleep_hook) {
                        fence_thread_sleep_hook();
                    }
                    return !fence_thread_waiting;
                };
                if (fence_thread_sleep_hook) {
                    if (!cv.wait_for(lock, std::chrono::seconds{10}, can_release)) {
                        continue;
                    }
                } else {
                    cv.wait(lock, can_release);
                }
                fence_thread_waiting = false;
                if (stop_token.stop_requested()) [[unlikely]] {
                    return;
                }
                take_front();
                fence_thread_busy = true;
            }
            if (!batch.front().fence->IsStubbed()) {
                WaitFence(batch.front().fence);
            }
            {
                std::unique_lock lock(guard);
                while (batch.size() < MaxBatch && !fences.empty() &&
                       (fences.front()->IsStubbed() || IsFenceSignaled(fences.front()))) {
                    take_front();
                }
            }
            if (!batch.empty()) {
                VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            }
            size_t texture_pops = 0;
            size_t buffer_pops = 0;
            for (const Released& released : batch) {
                texture_pops += (released.flushes & TextureFlushes) != 0 ? 1 : 0;
                buffer_pops += (released.flushes & BufferFlushes) != 0 ? 1 : 0;
            }
            VideoCore::AsyncReadback::t_finished_reads_only = true;
            if (texture_pops != 0) {
                std::scoped_lock lock{texture_cache.mutex};
                for (size_t i = 0; i < texture_pops; ++i) {
                    texture_cache.PopAsyncFlushes();
                }
            }
            if (buffer_pops != 0) {
                std::scoped_lock lock{buffer_cache.mutex};
                for (size_t i = 0; i < buffer_pops; ++i) {
                    buffer_cache.PopAsyncFlushes();
                }
            }
            VideoCore::AsyncReadback::t_finished_reads_only = false;
            if (texture_pops + buffer_pops != 0) {
                size_t with_flushes = 0;
                for (const Released& released : batch) {
                    with_flushes += released.flushes != 0 ? 1 : 0;
                }
                downloads_in_flight.fetch_sub(with_flushes, std::memory_order_release);
            }
            // Queries and operations keep their per-fence order.
            for (Released& released : batch) {
                for (u32 i = 0; i < released.query_pops; ++i) {
                    query_cache.PopAsyncFlushes();
                }
                for (auto& operation : released.operations) {
                    operation();
                }
                released.operations.clear();
            }
            if (!batch.empty()) {
                VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            }
            {
                std::scoped_lock lock{uncommitted_guard};
                for (Released& released : batch) {
                    if (spare_operations.size() < MaxSpareOperationLists &&
                        released.operations.capacity() != 0) {
                        spare_operations.push_back(std::move(released.operations));
                    }
                }
            }
            {
                std::unique_lock lock(ring_guard);
                for (Released& released : batch) {
                    delayed_destruction_ring.Push(std::move(released.fence));
                }
            }
            batch.clear();
            {
                std::scoped_lock lock(guard);
                fence_thread_busy = false;
            }
        }
    }

    static bool SettingDelaysFences() {
        return Settings::IsGPUFenceBehaviorDefault()
                   ? Settings::IsGPULevelHigh()
                   : Settings::IsGPUFenceBehaviorBalanced() ||
                         Settings::IsGPUFenceBehaviorAccurate();
    }

    /// Host GPU position hooks for EDEN_NX2_FENCE_FORCED_WAIT=2; the defaults make it fall back
    /// to the full wait.
    virtual u64 GpuTickNow() {
        return 0;
    }
    virtual bool GpuTickDone([[maybe_unused]] u64 tick) {
        return false;
    }
    /// Waits until the host GPU passed `tick`; false when this thread may not (then the caller
    /// takes the full forced wait).
    virtual bool WaitGpuTick([[maybe_unused]] u64 tick) {
        return false;
    }

    enum NarrowOutcome : size_t {
        NarrowPassed,    ///< the GPU was past the last early compute release: no wait
        NarrowWaited,    ///< waited for the GPU to pass it
        NarrowDownloads, ///< downloads in flight: the full wait instead
        NarrowNotBack,   ///< not on the back (may not submit): the full wait instead
        NarrowCount,
    };

    struct ForcedWaitStats {
        static constexpr size_t Sites = static_cast<size_t>(VideoCore::ForcedWait::Site::Count);
        std::array<std::atomic<u64>, Sites> count{};
        std::array<std::atomic<u64>, Sites> ns{};
        std::array<std::atomic<u64>, Sites> max_ns{};
        std::array<std::atomic<u64>, 3> mode_count{};
        std::array<std::atomic<u64>, 3> mode_ns{};
        std::array<std::atomic<u64>, NarrowCount> narrow{};
        std::atomic<s64> since_ns{};
    };

    static ForcedWaitStats& Stats() {
        static ForcedWaitStats stats;
        return stats;
    }

    void NoteNarrow(NarrowOutcome outcome) {
        Stats().narrow[outcome].fetch_add(1, std::memory_order_relaxed);
    }

    /// Counts each forced wait and its length per site and mode; with EDEN_NX2_FENCE_FORCED_WAIT
    /// set, logs them every 10 s.
    void NoteForcedWait(VideoCore::ForcedWait::Site site, VideoCore::ForcedWait::Mode mode,
                        std::chrono::steady_clock::time_point began) {
        static const bool logging = std::getenv("EDEN_NX2_FENCE_FORCED_WAIT") != nullptr;
        if (!logging) {
            return;
        }
        auto& s = Stats();
        const auto now = std::chrono::steady_clock::now();
        const u64 ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - began).count());
        // The first few one by one: a title whose acquires never force a wait logs none.
        static std::atomic<u32> logged{};
        if (const u32 n = logged.fetch_add(1, std::memory_order_relaxed); n < 5) {
            LOG_INFO(HW_GPU, "Forced fence wait #{}: site {}, mode {}, {:.3f} ms", n + 1,
                     static_cast<int>(site), static_cast<int>(mode), ns / 1e6);
        }
        const size_t i = static_cast<size_t>(site);
        s.count[i].fetch_add(1, std::memory_order_relaxed);
        s.ns[i].fetch_add(ns, std::memory_order_relaxed);
        u64 seen = s.max_ns[i].load(std::memory_order_relaxed);
        while (ns > seen &&
               !s.max_ns[i].compare_exchange_weak(seen, ns, std::memory_order_relaxed)) {
        }
        const size_t m = static_cast<size_t>(mode);
        s.mode_count[m].fetch_add(1, std::memory_order_relaxed);
        s.mode_ns[m].fetch_add(ns, std::memory_order_relaxed);
        const s64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               now.time_since_epoch())
                               .count();
        s64 since = s.since_ns.load(std::memory_order_relaxed);
        if (since == 0) {
            s.since_ns.compare_exchange_strong(since, now_ns, std::memory_order_relaxed);
            return;
        }
        if (now_ns - since < 10'000'000'000LL ||
            !s.since_ns.compare_exchange_strong(since, now_ns, std::memory_order_relaxed)) {
            return;
        }
        std::string sites;
        for (size_t k = 0; k < ForcedWaitStats::Sites; ++k) {
            const u64 n = s.count[k].exchange(0, std::memory_order_relaxed);
            const u64 total = s.ns[k].exchange(0, std::memory_order_relaxed);
            const u64 max = s.max_ns[k].exchange(0, std::memory_order_relaxed);
            if (n != 0) {
                sites += fmt::format(" {}:{}/{:.1f}ms/max{:.2f}ms", k, n, total / 1e6, max / 1e6);
            }
        }
        std::string modes;
        for (size_t k = 0; k < 3; ++k) {
            const u64 n = s.mode_count[k].exchange(0, std::memory_order_relaxed);
            const u64 total = s.mode_ns[k].exchange(0, std::memory_order_relaxed);
            if (n != 0) {
                modes += fmt::format(" m{}:{}/{:.1f}ms", k, n, total / 1e6);
            }
        }
        std::string narrow;
        for (size_t k = 0; k < NarrowCount; ++k) {
            narrow += fmt::format(" {}", s.narrow[k].exchange(0, std::memory_order_relaxed));
        }
        LOG_INFO(HW_GPU,
                 "Forced fence waits in {:.1f} s (site:n/total/max; 1 trigger, 2 trigger queued, "
                 "3 legacy, 4 acquire, 5 resume, 6 syncpoint, 7 execute, 8 query):{} | by mode:{} "
                 "| narrow passed/waited/downloads/not back:{} | downloads in flight {}",
                 (now_ns - since) / 1e9, sites, modes, narrow,
                 downloads_in_flight.load(std::memory_order_relaxed));
    }

    /// The last host GPU tick a compute release run at once depends on (mode 2).
    std::atomic<u64> inline_release_tick{};
    /// Fences whose downloads were committed and have not landed yet (mode 2's guard).
    std::atomic<size_t> downloads_in_flight{};

    /// EDEN_NX2_FENCE_FOLD: a fence with nothing to wait for on the host GPU (no downloads, no
    /// query results) carries only queued work: the query cache's slot cleanup, operations, and
    /// with accurate fences its callback (a syncpoint's host increment). The fencing thread runs
    /// that work as soon as every fence before it is released, so instead of a fence of its own
    /// (an allocation, a queue entry and a wake of the fencing thread, ~2,000 a second):
    /// - with fences queued, the work joins the newest one: the fencing thread releases a fence
    ///   without a host wait together with the one before it, in order;
    /// - with nothing queued or being released, the GPU thread runs it at once (the same order);
    /// - otherwise (the fencing thread is releasing fences it took) it gets a fence as before.
    static bool FenceFold() {
        static const bool enabled = [] {
            const char* value = std::getenv("EDEN_NX2_FENCE_FOLD");
            return value == nullptr || value[0] != '0';
        }();
        return enabled;
    }

    void FoldStubbedFence(bool delay_fence, std::function<void()>& func) {
        std::unique_lock lock{guard};
        if (!fences.empty()) {
            {
                std::scoped_lock ops_lock{uncommitted_guard};
                auto& operations = pending_operations.back();
                for (auto& operation : uncommitted_operations) {
                    operations.emplace_back(std::move(operation));
                }
                uncommitted_operations.clear();
                if (delay_fence) {
                    operations.emplace_back(std::move(func));
                }
            }
            // This fence's query cache entry (no queries: CommitAsyncFlushes found none).
            ++pending_query_pops.back();
            if (Nx2Profile::Enabled()) [[unlikely]] {
                Nx2FenceStats::Add(Nx2FenceStats::Folded);
            }
            return;
        }
        if (!fence_thread_busy && !inline_running && GpuSplit::OnBackThread()) {
            inline_running = true;
            OperationList operations;
            {
                std::scoped_lock ops_lock{uncommitted_guard};
                operations.swap(uncommitted_operations);
            }
            lock.unlock();
            // As the fence thread's release (fast draw, nx2_fast_draw.h): what the operations and
            // the flushes write ends draw reuse.
            VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            query_cache.PopAsyncFlushes();
            for (auto& operation : operations) {
                operation();
            }
            VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
            if (delay_fence) {
                func();
            }
            lock.lock();
            inline_running = false;
            const bool queued = !fences.empty();
            lock.unlock();
            if (queued) {
                cv.notify_all();
            }
            if (Nx2Profile::Enabled()) [[unlikely]] {
                Nx2FenceStats::Add(Nx2FenceStats::Inlined);
            }
            return;
        }
        TFence new_fence = CreateFence(true);
        {
            std::scoped_lock ops_lock{uncommitted_guard};
            if (delay_fence) {
                uncommitted_operations.emplace_back(std::move(func));
            }
            pending_operations.emplace_back(std::move(uncommitted_operations));
            uncommitted_operations.clear();
        }
        pending_flushes.push_back(0);
        pending_query_pops.push_back(1);
        QueueFence(new_fence);
        fences.push(std::move(new_fence));
        lock.unlock();
        cv.notify_all();
    }

    bool ShouldWait() const {
        std::scoped_lock lock{buffer_cache.mutex, texture_cache.mutex};
        return texture_cache.ShouldWaitAsyncFlushes() || buffer_cache.ShouldWaitAsyncFlushes() ||
               query_cache.ShouldWaitAsyncFlushes();
    }

    static constexpr u8 TextureFlushes = 1;
    static constexpr u8 BufferFlushes = 2;
    static constexpr size_t MaxSpareOperationLists = 32;

    /// committed: what CommitAsyncFlushes returned for this fence.
    void PopAsyncFlushes(u8 committed) {
        if (committed & TextureFlushes) {
            std::scoped_lock lock{texture_cache.mutex};
            texture_cache.PopAsyncFlushes();
        }
        if (committed & BufferFlushes) {
            std::scoped_lock lock{buffer_cache.mutex};
            buffer_cache.PopAsyncFlushes();
        }
        query_cache.PopAsyncFlushes();
    }

    struct CacheFlushes {
        bool should_flush;  ///< Downloads to wait for: the fence must reach the host GPU
        u8 committed;       ///< TextureFlushes, BufferFlushes: the caches that committed downloads
    };

    /// Commits the texture and buffer caches' downloads for a new fence (the query cache's are
    /// committed once a fence is made). Switch 2 titles signal a fence per compute dispatch
    /// (thousands a second), mostly with nothing or only buffer data to download: each cache's
    /// lock is taken once, alone, and the fencing thread later takes only the lock of the cache
    /// with work, instead of holding both while it copies (the GPU thread's draws and uploads
    /// waited for it).
    CacheFlushes CommitCacheFlushes() {
        CacheFlushes flushes{};
        {
            std::scoped_lock lock{texture_cache.mutex};
            flushes.should_flush = texture_cache.HasUncommittedFlushes();
            if (texture_cache.HasAsyncFlushWork()) {
                texture_cache.CommitAsyncFlushes();
                flushes.committed |= TextureFlushes;
            }
        }
        {
            std::scoped_lock lock{buffer_cache.mutex};
            if (buffer_cache.HasUncommittedFlushes()) {
                buffer_cache.CommitAsyncFlushes();
                flushes.should_flush = true;
                flushes.committed |= BufferFlushes;
            }
        }
        return flushes;
    }

    /// Whether a fence with no downloads would do nothing, so need not be made: with fast GPU
    /// fences its callback runs at once anyway, and most of the per-dispatch fences of Switch 2
    /// titles have no queries or queued operations either. Making, queueing and retiring them
    /// cost the GPU thread ~5% and woke the fencing thread for each. One in 64 is still made, so
    /// the operations fences carry along (query slot cleanup) keep running.
    // With the GPU profile on: why fences are made rather than skipped, logged every 5 s.
    // Called before SkipEmptyFence, which it mirrors without changing its state.
    void NoteFenceDecision(bool delay_fence, size_t committed_flushes) {
        static std::array<u64, 6> counts{};
        static auto since = std::chrono::steady_clock::now();
        size_t reason = 5; // would be skipped
        if (delay_fence) {
            reason = 0;
        } else if (committed_flushes != 0) {
            reason = 1;
        } else if constexpr (requires { query_cache.HasPendingFenceWork(); }) {
            if (skipped_fences >= 64) {
                reason = 2;
            } else if (query_cache.HasPendingFenceWork()) {
                reason = 3;
            } else {
                std::scoped_lock lock{uncommitted_guard};
                reason = uncommitted_operations.empty() ? 5 : 4;
            }
        } else {
            reason = 2;
        }
        ++counts[reason];
        const auto now = std::chrono::steady_clock::now();
        const double window = std::chrono::duration<double>(now - since).count();
        if (window < 5.0) {
            return;
        }
        LOG_INFO(HW_GPU,
                 "Fence decisions/s: {:.0f} made (delayed fences {:.0f}, committed flushes {:.0f}, "
                 "64-skip cap {:.0f}, query cache fence work {:.0f}, uncommitted operations "
                 "{:.0f}), {:.0f} skipped",
                 (counts[0] + counts[1] + counts[2] + counts[3] + counts[4]) / window,
                 counts[0] / window, counts[1] / window, counts[2] / window, counts[3] / window,
                 counts[4] / window, counts[5] / window);
        counts = {};
        since = now;
    }

    bool SkipEmptyFence() {
        if constexpr (requires { query_cache.HasPendingFenceWork(true); }) {
            // EDEN_NX2_FENCE_TRIM: payload releases (QMD releases, ~4,300 a second in Ocarina)
            // write guest memory at once anyway; their host buffer syncs (a render pass end and
            // two barriers each) go together with the next fence made or host wait.
            if (skipped_fences >= 64) {
                skip_refusal.store(Nx2FenceStats::ForcedSkip, std::memory_order_relaxed);
                return false;
            }
            if (query_cache.HasPendingFenceWork(Nx2QueryFast::FenceTrim())) {
                skip_refusal.store(Nx2FenceStats::QueryWork, std::memory_order_relaxed);
                return false;
            }
            {
                std::scoped_lock lock{uncommitted_guard};
                if (!uncommitted_operations.empty()) {
                    skip_refusal.store(Nx2FenceStats::QueuedOperations,
                                       std::memory_order_relaxed);
                    return false;
                }
            }
            ++skipped_fences;
            return true;
        } else {
            return false;
        }
    }

    std::queue<TFence> fences;
    // Vectors, not deques: MSVC's deque of std::function holds one element per block, so every
    // queued operation (one per query report, about 1000 a frame in busy scenes) allocated a block.
    using OperationList = std::vector<std::function<void()>>;
    OperationList uncommitted_operations;
    std::deque<OperationList> pending_operations;
    /// Lists the fencing thread ran, kept with their capacity for the next fences (a list grew
    /// from 64 operations at most fences: ~30 a fence at Ocarina of Time's water, in bursts).
    std::vector<OperationList> spare_operations; ///< Guarded by uncommitted_guard
    std::deque<u8> pending_flushes; ///< Per fence: the caches that committed downloads
    std::deque<u32> pending_query_pops; ///< Async check, per fence: query cache entries to pop
    u32 skipped_fences{}; ///< Empty fences skipped since the last one made (GPU thread only)
    /// Why the last fence was made (profile counters; any signalling thread, so atomic)
    std::atomic<Nx2FenceStats::Stat> skip_refusal{};
    bool fence_thread_busy{}; ///< Guarded by guard: the fencing thread releases fences it took
    bool inline_running{};    ///< Guarded by guard: FoldStubbedFence runs a fence's work inline

    std::mutex guard;
    std::mutex ring_guard;
    std::mutex uncommitted_guard; ///< Guards uncommitted_operations
    std::condition_variable cv;
    bool fence_thread_waiting{}; ///< The fencing thread waits on cv for fences (guarded by guard)
    std::function<void()> fence_thread_sleep_hook; ///< Tests only (guarded by guard)

    std::jthread fence_thread;

    DelayedDestructionRing<TFence, 8> delayed_destruction_ring;
};

} // namespace VideoCommon
