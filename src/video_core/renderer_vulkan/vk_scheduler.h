// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <queue>
#include <source_location>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/common_types.h"
#include "common/dkb_frame_trace.h"
#include "common/logging.h"
#include "common/polyfill_thread.h"
#include "common/settings.h"
#include "video_core/gpu_split.h"
#include "video_core/renderer_vulkan/vk_buffer_arena.h"
#include "video_core/renderer_vulkan/fragment_barrier_state.h"
#include "video_core/renderer_vulkan/frame_pacer.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCommon {
template <typename Trait>
class QueryCacheBase;
}

namespace Vulkan {

class CommandPool;
class Device;
class Framebuffer;
class GraphicsPipeline;
class StateTracker;
class UploadBatch;

struct QueryCacheParams;

/// The scheduler abstracts command buffer and fence management with an interface that's able to do
/// OpenGL-like operations on Vulkan command buffers.
class Scheduler {
public:
    explicit Scheduler(const Device& device, StateTracker& state_tracker);
    ~Scheduler();

    /// Every entry point: waits for the draw packet GPURender records, then plays the buffer
    /// commands this thread queued (BufferArena), so both keep their place before what follows.
    void JoinRecorders(std::source_location site = std::source_location::current()) const {
        if (render_recorders) {
            JoinActiveRecorders(site);
        }
    }

    [[nodiscard]] static bool DeviceSupportsRenderFollower(const Device& device);

    [[nodiscard]] bool RenderRecordersEnabled() const {
        return render_recorders;
    }

    [[nodiscard]] bool BufferArenaEnabled() const {
        return buffer_arena;
    }

    /// Sends the current execution context to the GPU.
    u64 Flush(VkSemaphore signal_semaphore = {}, VkSemaphore wait_semaphore = {},
              std::source_location location = std::source_location::current());

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish(VkSemaphore signal_semaphore = {}, VkSemaphore wait_semaphore = {},
                std::source_location location = std::source_location::current());

    /// On the split GPU thread, a fence or a command list copy submits only if the last
    /// submission is older than a window (EDEN_NX2_FENCE_FLUSH_US, default 500 us, 0 submits at
    /// once); otherwise it goes with the next one. The back submits deferred work before it
    /// sleeps and when another thread asks (WaitSubmitted). True when the flush was deferred.
    bool DeferFlush();
    /// Submits deferred work (the split's back, from its idle hook).
    void FlushDeferred();
    /// Whether the last submit is old enough, the GPU has completed it, and work is waiting
    /// outside a render pass. Called by the recording thread before starting a draw or dispatch.
    bool IdleGpuAwaitsWork();
    /// Threads other than the split's back: waits until tick is submitted, asking the back to
    /// submit deferred work (logged every 2 s while it waits). False only when the back thread
    /// is not running, so nothing will submit it: the caller then submits it itself.
    bool WaitSubmitted(u64 tick);
    /// Whether everything up to tick has been handed to the worker for submission.
    [[nodiscard]] bool IsSubmitted(u64 tick) const noexcept {
        return tick < master_semaphore->CurrentTick();
    }

    /// Waits for the worker thread to finish executing everything. After this function returns it's
    /// safe to touch worker resources.
    void WaitWorker();

    /// Keeps the worker from executing chunks while the lock is held. Take it before submit_mutex.
    [[nodiscard]] std::unique_lock<std::mutex> PauseWorker() {
        JoinRecorders();
        return std::unique_lock{execution_mutex};
    }

    enum class FrameMark : u8 { None, Start, End, Both };
    /// GPU thread, once per present: the frame-end mark this present gets. EDEN_DKB_FRAME_TRACE
    /// marks every present; otherwise only the two presents after RequestGpuBusySample.
    [[nodiscard]] FrameMark NextFrameMark();
    void MarkFrameEnd(u64 frame, FrameMark mark);
    /// Any thread: asks for one host GPU timestamp sample of the frame after the next present.
    void RequestGpuBusySample() {
        gpu_busy_marks.store(2, std::memory_order_relaxed);
    }
    /// Host GPU busy time of the last sampled frame, nullopt when none was taken in 3 s.
    [[nodiscard]] std::optional<double> GpuBusyMs() const;
    void TraceGraphicsPipeline(const std::array<u64, 6>& hashes);
    void TraceComputePipeline(u64 hash);
    /// Worker thread, inside a recorded command: timestamps one draw or dispatch of a sampled
    /// submission. A draw passes its vertex and fragment hashes, a dispatch its compute hash.
    template <typename Func>
    void TraceGpuWork(vk::CommandBuffer cmdbuf, u64 hash, u64 fragment_hash,
                      std::array<u32, 3> size, Func&& work) {
        if (!trace_gpu_recording || !trace_work_pool || trace_work_count == TraceMaxWork) {
            work();
            return;
        }
        const u32 query = trace_work_count * 2;
        trace_work_items[trace_work_count++] = {hash, fragment_hash, size};
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *trace_work_pool, query);
        work();
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *trace_work_pool, query + 1);
    }

    /// Sends currently recorded work to the worker thread.
    void DispatchWork();

    /// Identifies commands the recording thread still owns, not the Vulkan submission tick.
    [[nodiscard]] u64 RecordingChunk() const noexcept {
        return recording_chunk;
    }

    /// Requests to begin a renderpass. dynamic: a dynamic rendering instance (vkCmdBeginRendering)
    /// instead of the framebuffer's render pass, for pipelines made without a render pass (the
    /// graphics pipeline library path draws every 3D pipeline this way).
    void RequestRenderpass(const Framebuffer* framebuffer, bool dynamic = false,
                           std::source_location location = std::source_location::current());

    /// Defers a full-attachment color clear so it becomes the next render pass.
    bool DeferColorClear(const Framebuffer* framebuffer, u32 rt_slot, const VkClearValue& value);

    /// Defers a full depth/stencil clear so it becomes the next render pass.
    bool DeferDepthStencilClear(const Framebuffer* framebuffer, const VkClearValue& value);

    /// Realizes any pending deferred clear before its framebuffer can be moved or freed.
    void FlushDeferredClear();

    /// Requests the current execution context to be able to execute operations only allowed outside
    /// of a renderpass.
    void RequestOutsideRenderPassOperationContext(
        std::source_location location = std::source_location::current());

    void DeferFragmentBarrier() {
        JoinRecorders();
        fragment_barrier.Defer(state.renderpass != VK_NULL_HANDLE);
    }

    bool HasFragmentBarrier() const {
        JoinRecorders();
        return fragment_barrier.Pending();
    }

    void NoteRenderPassStores() {
        JoinRecorders();
        render_pass_has_stores = true;
        // A draw that writes buffers or images: a command hoisted over it could read them too
        // early.
        hoist_slot.reset();
    }

    /// A command Hoist places at an earlier point of the command buffer.
    using HoistedCommand = std::function<void(vk::CommandBuffer)>;

    /// Call outside a render pass, right before requesting one: leaves a slot at this point of the
    /// command buffer. While the pass that begins next stays the active one, Hoist runs commands
    /// at the slot, before that pass, so they need not end it.
    void OpenHoistSlot();

    /// Drops the slot: what is recorded next may write what a hoisted command would read.
    void CloseHoistSlot() {
        JoinRecorders();
        hoist_slot.reset();
    }

    /// Whether a command can run at the slot instead of here: the pass that began after the slot
    /// is still the active one, a draw to `framebuffer` continues it, and nothing that drops the
    /// slot happened (the pass ended, a draw in it writes buffers or images or captures transform
    /// feedback, or the slot's commands went to the worker thread). The caller answers for the
    /// command not reading what that pass renders.
    [[nodiscard]] bool CanHoist(const Framebuffer* framebuffer) const;

    /// Runs `command` at the slot. Only right after CanHoist returned true.
    void Hoist(HoistedCommand&& command);

    /// Whether a slot is open at all (cheap; CanHoist decides for a given draw).
    [[nodiscard]] bool HasHoistSlot() const {
        JoinRecorders();
        return hoist_slot != nullptr;
    }

    bool RenderPassHasStores() const {
        JoinRecorders();
        return render_pass_has_stores;
    }

    /// A dispatch was recorded: the next render pass must see what it wrote.
    void NoteComputeWrites() {
        JoinRecorders();
        compute_writes_pending = true;
    }

    /// Returns true when a render pass is currently active in the scheduler state.
    bool IsRenderPassActive() const {
        JoinRecorders();
        return state.renderpass != VK_NULL_HANDLE;
    }

    /// Lock-free/no-join hint for callers inside BufferArena::SideScope.
    [[nodiscard]] bool HasActiveRenderPassNoJoin() const noexcept {
        return state.renderpass != VK_NULL_HANDLE;
    }

    bool IsBetweenRenderPasses() const {
        JoinRecorders();
        return state.renderpass == VK_NULL_HANDLE && deferred_clear.framebuffer == nullptr;
    }

    /// Changes whenever a render pass begins or ends.
    u64 RenderPassSerial() const {
        JoinRecorders();
        return render_pass_serial;
    }

    /// The graphics pipeline bound in the current command buffer, if the scheduler knows it.
    const GraphicsPipeline* BoundGraphicsPipeline() const {
        JoinRecorders();
        return state.graphics_pipeline;
    }

    /// Update the pipeline to the current execution context.
    bool UpdateGraphicsPipeline(GraphicsPipeline* pipeline);

    /// Worker thread only: whether the bound graphics pipeline failed to build, so the draws
    /// recorded after it must be dropped instead of reaching the driver without a pipeline.
    void SetGraphicsPipelineMissing(bool missing) {
        graphics_pipeline_missing = missing;
    }
    [[nodiscard]] bool GraphicsPipelineMissing() const {
        return graphics_pipeline_missing;
    }

    /// Update the rescaling state. Returns true if the state has to be updated.
    bool UpdateRescaling(bool is_rescaling, bool mesh_layout);

    /// Update the rescaling push-constant words. Returns true if PushConstants must be emitted.
    bool UpdateRescalingWords(VkShaderStageFlags stages, std::span<const u32, 6> words,
                              bool overwrites_offset_zero);

    /// Returns true when the descriptor buffer chunk has to be bound into the command buffer.
    bool UpdateDescriptorBufferChunk(u32 descriptor_chunk);

    /// Marks that the active render pass has enabled transform feedback.
    void NoteTransformFeedback() noexcept {
        render_pass_used_xfb = true;
    }

    /// Invalidates current command buffer state except for render passes
    void InvalidateState();

    /// Assigns the query cache.
    void SetQueryCache(VideoCommon::QueryCacheBase<QueryCacheParams>& query_cache_) {
        query_cache = &query_cache_;
    }

    // Registers a callback to perform on queue submission.
    void RegisterOnSubmit(std::function<void()>&& func) {
        on_submit = std::move(func);
    }

    /// Consecutive in-order staging uploads share barriers until their destinations overlap,
    /// a source depends on a pending copy, or the batch is full. Call outside a render pass.
    void RecordUpload(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies);

    /// Send work that writes into the upload command buffer to the worker thread.
    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer>
    void RecordUploadBuffer(T&& c,
                            std::source_location location = std::source_location::current()) {
        Record(
            [this, command = std::move(c)](vk::CommandBuffer) {
                command(EnsureUploadCommandBuffer(true));
            },
            location);
    }

    /// Send work to a separate thread with both the main and upload command buffers.
    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer, vk::CommandBuffer>
    void RecordWithUploadBuffer(T&& command,
                                std::source_location location = std::source_location::current()) {
        Record(
            [this, c = std::move(command)](vk::CommandBuffer cmdbuf) {
                c(cmdbuf, EnsureUploadCommandBuffer(true));
            },
            location);
    }

    /// Record a command alongside a trivially-copyable array allocated inline inside the chunk.
    template <typename T, typename BuildCmd>
    void RecordWithArray(std::span<const T> items, BuildCmd&& build_cmd,
                         std::source_location location = std::source_location::current()) {
        static_assert(std::is_trivially_copyable_v<T>);
        JoinRecorders();
        if (VideoCommon::GpuSplit::check_owner) {
            VideoCommon::GpuSplit::CheckOwner("Scheduler::RecordWithArray");
            BufferArena::CheckRecord("Scheduler::RecordWithArray", location);
        }
        if (uploads_pending) {
            FlushUploads(location);
        }
        ++record_serial;
        if (Common::DkbFrameTrace::GpuSitesEnabled()) {
            RecordSiteMarker(location);
        }
        const auto wrap = [&](std::span<const T> span) {
            return [fn = build_cmd(span)](vk::CommandBuffer cmdbuf) { fn(cmdbuf); };
        };
        if (items.size_bytes() <= 0x4000) {
            if (chunk->RecordWithSpan(items, wrap)) {
                return;
            }
            DispatchWork();
            if (chunk->RecordWithSpan(items, wrap)) {
                return;
            }
        }
        std::vector<T> fallback(items.begin(), items.end());
        auto cmd = [data = std::move(fallback),
                    build = std::forward<BuildCmd>(build_cmd)](vk::CommandBuffer cmdbuf) {
            build(std::span<const T>{data})(cmdbuf);
        };
        if (!chunk->Record(cmd)) {
            DispatchWork();
            (void)chunk->Record(cmd);
        }
    }

    /// Record a command alongside two trivially-copyable arrays allocated inline inside the chunk.
    template <typename T1, typename T2, typename BuildCmd>
    void RecordWithTwoArrays(std::span<const T1> items1, std::span<const T2> items2,
                             BuildCmd&& build_cmd,
                             std::source_location location = std::source_location::current()) {
        static_assert(std::is_trivially_copyable_v<T1> && std::is_trivially_copyable_v<T2>);
        JoinRecorders();
        if (VideoCommon::GpuSplit::check_owner) {
            VideoCommon::GpuSplit::CheckOwner("Scheduler::RecordWithTwoArrays");
            BufferArena::CheckRecord("Scheduler::RecordWithTwoArrays", location);
        }
        if (uploads_pending) {
            FlushUploads(location);
        }
        ++record_serial;
        if (Common::DkbFrameTrace::GpuSitesEnabled()) {
            RecordSiteMarker(location);
        }
        const auto wrap = [&](std::span<const T1> s1, std::span<const T2> s2) {
            return [fn = build_cmd(s1, s2)](vk::CommandBuffer cmdbuf) { fn(cmdbuf); };
        };
        if (items1.size_bytes() + items2.size_bytes() <= 0x4000) {
            if (chunk->RecordWithTwoSpans(items1, items2, wrap)) {
                return;
            }
            DispatchWork();
            if (chunk->RecordWithTwoSpans(items1, items2, wrap)) {
                return;
            }
        }
        std::vector<T1> fb1(items1.begin(), items1.end());
        std::vector<T2> fb2(items2.begin(), items2.end());
        auto cmd = [d1 = std::move(fb1), d2 = std::move(fb2),
                    build = std::forward<BuildCmd>(build_cmd)](vk::CommandBuffer cmdbuf) {
            build(std::span<const T1>{d1}, std::span<const T2>{d2})(cmdbuf);
        };
        if (!chunk->Record(cmd)) {
            DispatchWork();
            (void)chunk->Record(cmd);
        }
    }

    /// Send work to a separate thread; `location` labels it in EDEN_DKB_GPU_SITES's gpu_site log.
    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer>
    void Record(T&& c, std::source_location location = std::source_location::current()) {
        JoinRecorders();
        if (VideoCommon::GpuSplit::check_owner) {
            VideoCommon::GpuSplit::CheckOwner("Scheduler::Record");
            BufferArena::CheckRecord("Scheduler::Record", location);
        }
        if (uploads_pending) {
            // Pending uploads precede every other recorded command, including upload-buffer work.
            FlushUploads(location);
        }
        ++record_serial;
        if (Common::DkbFrameTrace::GpuSitesEnabled()) {
            RecordSiteMarker(location);
        }
        if (chunk->Record(c)) {
            return;
        }
        DispatchWork();
        (void)chunk->Record(c);
    }

    /// Whether anything was recorded since the last Flush or Finish, or waits to be: batched
    /// uploads and a deferred clear reach the command buffer only at the next record or submit.
    [[nodiscard]] bool RecordedSinceSubmit() const noexcept {
        JoinRecorders();
        return record_serial != submitted_serial || uploads_pending ||
               deferred_clear.framebuffer != nullptr;
    }
    /// Counts a flush skipped because nothing was recorded (GPU profile).
    static void CountSkippedFlush();
    /// Counts buffer copies recorded into the frame's command buffer, by site (GPU profile).
    static void CountCopy(u64 copies = 1,
                          std::source_location location = std::source_location::current());
    /// Counts an upload that waits in the batch until the next recorded command (GPU profile).
    static void CountBatchedUpload(std::source_location location);

    /// Whether the recording thread submitted `tick` within 20 ms.
    [[nodiscard]] bool WaitForSubmission(u64 tick) const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{20};
        while (tick >= master_semaphore->CurrentTick()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds{100});
        }
        return true;
    }

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return master_semaphore->CurrentTick();
    }

    /// Returns the last tick the GPU is known to have reached.
    [[nodiscard]] u64 KnownGpuTick() const noexcept {
        return master_semaphore->KnownGpuTick();
    }

    /// Changes whenever recorded command buffer state may have been reset (InvalidateState, the
    /// end of a render pass), so a binding recorded at the same epoch is still bound.
    [[nodiscard]] u64 RecordingEpoch() const noexcept {
        JoinRecorders();
        return recording_epoch;
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return master_semaphore->IsFree(tick);
    }

    void Wait(u64 tick) {
        if (tick == 0) {
            return;
        }
        if (tick >= master_semaphore->CurrentTick()) {
            Flush();
        }
        master_semaphore->Wait(tick);
    }

    /// Waits for the swapchain image's previous GPU use, optionally pacing frames. The async
    /// present thread passes may_flush = false: flushing from there records
    /// into the current chunk while that thread does (corrupt command buffers, crashes). They
    /// wait for the recording thread to submit the tick instead, and give up after 20 ms (it may
    /// be waiting for them).
    /// target_fps paces presents in game frames; game_frame_presents is how many presents show the
    /// current one (see FramePacer).
    void Wait(u64 tick, double target_fps, bool may_flush, u32 game_frame_presents = 1) {
        const bool trace = Common::DkbFrameTrace::Enabled() && target_fps > 0.0;
        const auto trace_start = trace ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
        if (tick > 0) {
            const auto sample = master_semaphore->BeginWaitSample(tick);
            const bool can_wait = may_flush || WaitForSubmission(tick);
            if (can_wait) {
                Wait(tick);
            }
            master_semaphore->EndWaitSample(sample, tick, MasterSemaphore::WaitSource::Swapchain,
                                            !can_wait);
        }
        const auto trace_waited = trace ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
        double trace_requested_ms{};
        double trace_sleep_ms{};
        double trace_slept_ms{};
        if (Settings::SpeedLimitEnabled() && target_fps > 0.0) {
            auto now = std::chrono::steady_clock::now();
            if (const auto paced = frame_pacer.Next(now, target_fps, game_frame_presents)) {
                const auto target_time = *paced;
                constexpr auto spin_tail = std::chrono::milliseconds(1);
                auto sleep_time = target_time - now;
                if (trace) {
                    trace_requested_ms =
                        std::chrono::duration<double, std::milli>(sleep_time).count();
                }
                if (sleep_time > spin_tail * 2) {
                    if (trace) {
                        trace_sleep_ms =
                            std::chrono::duration<double, std::milli>(sleep_time - spin_tail).count();
                    }
                    const auto sleep_start = trace ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
                    std::this_thread::sleep_for(sleep_time - spin_tail);
                    if (trace) {
                        trace_slept_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - sleep_start).count();
                    }
                }
                while (std::chrono::steady_clock::now() < target_time) {
                    std::this_thread::yield();
                }
            }
        }
        if (trace) {
            static thread_local Common::DkbFrameTrace::RateLimit rate;
            const auto end = std::chrono::steady_clock::now();
            if (rate.Ready(end)) {
                LOG_INFO(Render_Vulkan,
                         "DKB host_pace target_fps={} enabled={} may_flush={} "
                         "cpu_wait_wall_ms={:.3f} pace_requested_ms={:.3f} "
                         "sleep_requested_ms={:.3f} sleep_actual_wall_ms={:.3f} "
                         "pace_actual_wall_ms={:.3f}",
                         target_fps, Settings::SpeedLimitEnabled(), may_flush,
                         std::chrono::duration<double, std::milli>(trace_waited - trace_start).count(),
                         trace_requested_ms, trace_sleep_ms, trace_slept_ms,
                         std::chrono::duration<double, std::milli>(end - trace_waited).count());
            }
        }
    }

    /// Returns the master timeline semaphore.
    [[nodiscard]] MasterSemaphore& GetMasterSemaphore() const noexcept {
        return *master_semaphore;
    }

    std::mutex submit_mutex;

private:
    std::chrono::steady_clock::time_point last_flush{};
    std::chrono::steady_clock::time_point next_idle_gpu_check{};
    bool flush_pending{};
    /// OpenHoistSlot's slot, while Hoist may still add to it (only the recording thread
    /// touches it: it is dropped before its chunk goes to the worker).
    std::shared_ptr<std::vector<HoistedCommand>> hoist_slot;
    u64 hoist_pass_serial{};   ///< render_pass_serial of the pass the slot precedes
    u64 hoist_record_serial{}; ///< record_serial right after the slot was recorded
    bool hoist_awaits_pass{};  ///< The pass after the slot has not begun yet
    u64 record_serial{};    ///< Commands recorded
    u64 submitted_serial{}; ///< record_serial at the last Flush or Finish
    u64 recording_chunk{};

    class Command {
    public:
        virtual ~Command() = default;

        virtual void Execute(vk::CommandBuffer cmdbuf) const = 0;

        Command* GetNext() const {
            return next;
        }

        void SetNext(Command* next_) {
            next = next_;
        }

    private:
        Command* next = nullptr;
    };

    template <typename T>
    class TypedCommand final : public Command {
    public:
        explicit TypedCommand(T&& command_) : command{std::move(command_)} {}
        ~TypedCommand() override = default;

        TypedCommand(TypedCommand&&) = delete;
        TypedCommand& operator=(TypedCommand&&) = delete;

        void Execute(vk::CommandBuffer cmdbuf) const override {
            command(cmdbuf);
        }

    private:
        T command;
    };

    class CommandChunk final {
    public:
        void ExecuteAll(vk::CommandBuffer cmdbuf);

        template <typename T>
        bool Record(T& command) {
            using FuncType = TypedCommand<T>;
            static_assert(sizeof(FuncType) < sizeof(data), "Lambda is too large");

            command_offset = Common::AlignUp(command_offset, alignof(FuncType));
            if (command_offset > sizeof(data) - sizeof(FuncType)) {
                return false;
            }
            Command* const current_last = last;
            last = new (data.data() + command_offset) FuncType(std::move(command));

            if (current_last) {
                current_last->SetNext(last);
            } else {
                first = last;
            }
            command_offset += sizeof(FuncType);
            return true;
        }

        template <typename T, typename BuildCmd>
        bool RecordWithSpan(std::span<const T> items, BuildCmd&& build_cmd) {
            using CmdT = decltype(build_cmd(std::span<const T>{}));
            using FuncType = TypedCommand<CmdT>;
            const size_t cmd_off = Common::AlignUp(command_offset, alignof(FuncType));
            const size_t arr_off = Common::AlignUp(cmd_off + sizeof(FuncType), alignof(T));
            const size_t arr_bytes = items.size_bytes();
            if (arr_off > sizeof(data) || arr_bytes > sizeof(data) - arr_off) {
                return false;
            }
            T* const dst = reinterpret_cast<T*>(data.data() + arr_off);
            if (arr_bytes != 0) {
                std::memcpy(dst, items.data(), arr_bytes);
            }
            auto cmd = build_cmd(std::span<const T>{dst, items.size()});
            Command* const current_last = last;
            last = new (data.data() + cmd_off) FuncType(std::move(cmd));
            if (current_last) {
                current_last->SetNext(last);
            } else {
                first = last;
            }
            command_offset = arr_off + arr_bytes;
            return true;
        }

        template <typename T1, typename T2, typename BuildCmd>
        bool RecordWithTwoSpans(std::span<const T1> items1, std::span<const T2> items2,
                                BuildCmd&& build_cmd) {
            using CmdT = decltype(build_cmd(std::span<const T1>{}, std::span<const T2>{}));
            using FuncType = TypedCommand<CmdT>;
            const size_t cmd_off = Common::AlignUp(command_offset, alignof(FuncType));
            const size_t arr1_off = Common::AlignUp(cmd_off + sizeof(FuncType), alignof(T1));
            const size_t arr1_bytes = items1.size_bytes();
            if (arr1_off > sizeof(data) || arr1_bytes > sizeof(data) - arr1_off) {
                return false;
            }
            const size_t arr2_off = Common::AlignUp(arr1_off + arr1_bytes, alignof(T2));
            const size_t arr2_bytes = items2.size_bytes();
            if (arr2_off > sizeof(data) || arr2_bytes > sizeof(data) - arr2_off) {
                return false;
            }
            T1* const dst1 = reinterpret_cast<T1*>(data.data() + arr1_off);
            if (arr1_bytes != 0) {
                std::memcpy(dst1, items1.data(), arr1_bytes);
            }
            T2* const dst2 = reinterpret_cast<T2*>(data.data() + arr2_off);
            if (arr2_bytes != 0) {
                std::memcpy(dst2, items2.data(), arr2_bytes);
            }
            auto cmd =
                build_cmd(std::span<const T1>{dst1, items1.size()}, std::span<const T2>{dst2, items2.size()});
            Command* const current_last = last;
            last = new (data.data() + cmd_off) FuncType(std::move(cmd));
            if (current_last) {
                current_last->SetNext(last);
            } else {
                first = last;
            }
            command_offset = arr2_off + arr2_bytes;
            return true;
        }

        void MarkSubmit() {
            submit = true;
        }

        bool Empty() const {
            return command_offset == 0;
        }

        bool HasSubmit() const {
            return submit;
        }

    private:
        Command* first = nullptr;
        Command* last = nullptr;

        size_t command_offset = 0;
        bool submit = false;
        alignas(std::max_align_t) std::array<u8, 0x8000> data{};
    };

    struct State {
        VkRenderPass renderpass{};
        VkFramebuffer framebuffer{};
        VkExtent2D render_area = {0, 0};
        GraphicsPipeline* graphics_pipeline = nullptr;
        bool is_rescaling = false;
        bool rescaling_defined = false;
        bool mesh_layout = false;
        bool needs_state_enable_refresh = false;
        u32 descriptor_buffer_chunk = 0;
        bool descriptor_buffer_bound = false;
        bool rescaling_words_valid = false;
        VkShaderStageFlags rescaling_words_stages = 0;
        std::array<u32, 6> rescaling_words{};
        bool dynamic_rendering = false;
    };

    struct DeferredClear {
        const Framebuffer* framebuffer = nullptr;
        u32 color_clear_mask = 0;
        std::array<VkClearValue, 8> color_values{};
        bool depth_stencil = false;
        VkClearValue depth_stencil_value{};
    };

    /// Begins a render pass for the given framebuffer, optionally with clear values.
    /// Whether a draw to `framebuffer` continues the active render pass instead of beginning one.
    [[nodiscard]] bool ContinuesActivePass(const Framebuffer* framebuffer) const;

    void BeginRenderPassImpl(const Framebuffer* framebuffer, VkRenderPass renderpass,
                             const VkClearValue* clear_values, u32 clear_value_count);

    /// Begins dynamic rendering into the framebuffer's attachments; the clear masks pick
    /// VK_ATTACHMENT_LOAD_OP_CLEAR with the given values (by render target slot).
    void BeginRenderingImpl(const Framebuffer* framebuffer, u32 color_clear_mask,
                            const std::array<VkClearValue, 8>* color_values, bool depth_stencil_clear,
                            VkClearValue depth_stencil_value);

    /// If a deferred clear is pending.
    void RealizeDeferredClear(bool dynamic = false);

    void WorkerThread(std::stop_token stop_token);

    void AllocateWorkerCommandBuffer();
    vk::CommandBuffer EnsureUploadCommandBuffer(bool has_writes);

    void TraceGpuSubmission();
    void ReportWorkTimes();
    /// EDEN_DKB_GPU_SITES: before each recorded command, a marker that timestamps it in
    /// sampled submissions, so the frame's GPU time can be split by the code that recorded it.
    void RecordSiteMarker(std::source_location location);
    /// Worker thread, run by a marker: writes its timestamp while a sampled submission records.
    void TraceSite(vk::CommandBuffer cmdbuf, const char* file, u32 line);
    /// Logs the sampled frame's GPU time by recording site (the 25 most expensive), given each
    /// submission's begin and end timestamps.
    void ReportSiteTimes(const std::vector<u64>& submission_begin,
                         const std::vector<u64>& submission_end);
    void TraceShader(u64 hash, u32 stage);
    void TracePassShaders(u64 hash, u32 stage, u64 fragment_hash);
    /// Worker thread, just before a render pass of a sampled submission ends: timestamps it and
    /// keeps what was recorded since the previous pass ended.
    void TracePassEnd(vk::CommandBuffer cmdbuf, VkExtent2D extent);
    /// Logs the sampled frame's GPU time by render pass (the 16 most expensive). Each pass is
    /// timed from the end of the one before it, so compute and copies between them count with it.
    /// MoltenVK samples timestamps only at Metal encoder boundaries, so this is the finest split
    /// it gives.
    void ReportPassTimes(const std::vector<u64>& submission_begin,
                         const std::vector<u64>& submission_end);

    u64 SubmitExecution(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore);

    void AllocateNewContext();

    void EndPendingOperations();

    void EndRenderPass();

    void AcquireNewChunk();

    static void JoinActiveRecorders(std::source_location site);

    const Device& device;
    StateTracker& state_tracker;
    const bool render_recorders;
    const bool buffer_arena;

    std::unique_ptr<MasterSemaphore> master_semaphore;
    FragmentBarrierState fragment_barrier;
    bool render_pass_has_stores{};
    bool render_pass_used_xfb{};
    bool compute_writes_pending{};
    bool graphics_pipeline_missing{};
    u64 render_pass_serial{};
    std::unique_ptr<CommandPool> command_pool;

    std::unique_ptr<UploadBatch> upload_batch;
    bool uploads_pending{};
    /// Records pending uploads before another command, worker handoff, or submission tick.
    /// Records the batched uploads. `location` is the command that needs them first.
    void FlushUploads(std::source_location location = std::source_location::current());

    vk::QueryPool trace_query_pool;
    static constexpr u32 TraceMaxSubmissions = 512;
    struct SubmissionTrace {
        struct ShaderUse {
            u64 hash{};
            u32 stage{};
        };
        u64 tick{};
        u32 draw_attempts{};
        u32 dispatch_attempts{};
        u32 num_shaders{};
        u32 untracked_uses{};
        std::array<ShaderUse, 32> shaders{};
    };
    SubmissionTrace trace_work;
    std::vector<SubmissionTrace> trace_submissions;
    static constexpr u32 TraceMaxWork = 4096;
    struct WorkTrace {
        u64 hash{};
        u64 fragment_hash{};
        /// Dispatch grid, or vertex and instance counts of a draw; zero when indirect.
        std::array<u32, 3> size{};
    };
    vk::QueryPool trace_work_pool;
    std::vector<WorkTrace> trace_work_items;
    u32 trace_work_count{};
    static constexpr u32 TraceMaxSites = 32768;
    struct SiteTrace {
        const char* file{};
        u32 line{};
        u32 submission{};
    };
    vk::QueryPool trace_site_pool;
    std::vector<SiteTrace> trace_site_items;
    u32 trace_site_count{};
    /// A Metal counter sample buffer holds at most 4096 timestamps; MoltenVK emulates larger
    /// pools with timestamps that do not measure the GPU.
    static constexpr u32 TraceMaxPasses = 4096;
    struct PassTrace {
        struct Shaders {
            u64 hash{};
            u64 fragment_hash{};
            u32 stage{};
        };
        u32 submission{};
        u32 draws{};
        u32 dispatches{};
        VkExtent2D extent{};
        u32 num_shaders{};
        u32 untracked_uses{};
        std::array<Shaders, 4> shaders{};
    };
    vk::QueryPool trace_pass_pool;
    std::vector<PassTrace> trace_pass_items;
    /// What each sampled submission recorded after its last render pass ended.
    std::vector<PassTrace> trace_pass_tails;
    PassTrace trace_pass;
    u32 trace_pass_count{};
    Common::DkbFrameTrace::RateLimit trace_gpu_rate;
    u64 trace_gpu_tick{};
    u64 trace_frame_end{};
    u64 trace_sample_frame{};
    u32 trace_gpu_count{};
    u64 trace_gpu_skipped{};
    u32 trace_timestamp_bits{};
    float trace_timestamp_period{};
    bool trace_gpu_recording{};
    bool trace_gpu_sampling{};
    bool trace_gpu_pending{};
    bool trace_gpu_failed{};
    FrameMark trace_frame_mark{};
    /// The pending sample covers exactly one frame, so its busy time can be shown.
    bool trace_gpu_publish{};

    std::atomic<u32> gpu_busy_marks{};
    struct GpuBusySample {
        double ms;
        std::chrono::steady_clock::time_point taken;
    };
    mutable std::mutex gpu_busy_mutex;
    std::optional<GpuBusySample> gpu_busy;

    VideoCommon::QueryCacheBase<QueryCacheParams>* query_cache = nullptr;

    vk::CommandBuffer current_cmdbuf;
    vk::CommandBuffer current_upload_cmdbuf;
    bool upload_cmdbuf_active{};
    bool upload_cmdbuf_has_writes{};

    DeferredClear deferred_clear;

    std::unique_ptr<CommandChunk> chunk;
    std::function<void()> on_submit;

    State state;
    u64 recording_epoch = 0;

    u32 num_renderpass_images = 0;
    std::array<VkImage, 9> renderpass_images{};
    std::array<VkImageSubresourceRange, 9> renderpass_image_ranges{};

    std::queue<std::unique_ptr<CommandChunk>> work_queue;
    std::vector<std::unique_ptr<CommandChunk>> chunk_reserve;
    std::mutex execution_mutex;
    std::mutex reserve_mutex;
    std::mutex queue_mutex;
    std::condition_variable_any work_cv;
    std::condition_variable empty_cv;
    bool worker_waiting{}; ///< The worker is waiting for work (guarded by queue_mutex)
    u32 empty_waiters{};   ///< Threads waiting for work_queue.empty() (guarded by queue_mutex)
    std::jthread worker_thread;

    FramePacer frame_pacer;
};

} // namespace Vulkan
