// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif

#include "common/assert.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/memory.h"
#include "video_core/nx2_profile.h"
#include "video_core/dma_pusher.h"
#include "video_core/command_fetch_order.h"
#include "video_core/control/channel_state.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/guest_memory.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_cmdpage_diag.h"
#include "video_core/nx2_list_dispatch.h"
#include "video_core/nx2_list_draw.h"
#include "video_core/nx2_list_indexed_draw.h"
#include "video_core/nx2_list_macro_trace.h"
#include "video_core/rasterizer_interface.h"

namespace Tegra {

constexpr u32 MacroRegistersStart = 0xE00;
constexpr u32 ComputeInline = 0x6D;

namespace CommandWordsPool {
namespace {

constexpr std::size_t SmallestBlock = std::size_t{4} << 10;
constexpr std::size_t ClassCount = 11; ///< Blocks of 4 KiB to 4 MiB, each twice the one before
constexpr std::size_t MaxBlocksPerClass = 32;
constexpr std::size_t MaxBytesPerClass = std::size_t{8} << 20;

struct Pool {
    Pool() {
        for (auto& blocks : free) {
            blocks.reserve(MaxBlocksPerClass);
        }
    }
    std::mutex mutex;
    std::array<std::vector<void*>, ClassCount> free;
};

Pool& GetPool() {
    static Pool pool;
    return pool;
}

/// The class of a block of `bytes`, ClassCount and over for blocks the pool does not keep.
std::size_t ClassOf(std::size_t bytes) {
    const std::size_t blocks = (std::max<std::size_t>(bytes, 1) + SmallestBlock - 1) / SmallestBlock;
    return static_cast<std::size_t>(std::bit_width(blocks - 1));
}

std::size_t MaxBlocks(std::size_t index) {
    return std::min(MaxBlocksPerClass, std::max<std::size_t>(1, MaxBytesPerClass / SmallestBlock >> index));
}

} // Anonymous namespace

void* Allocate(std::size_t bytes) {
    const std::size_t index = ClassOf(bytes);
    if (index >= ClassCount) {
        return ::operator new(bytes);
    }
    Pool& pool = GetPool();
    {
        std::scoped_lock lock{pool.mutex};
        if (auto& blocks = pool.free[index]; !blocks.empty()) {
            void* const block = blocks.back();
            blocks.pop_back();
            return block;
        }
    }
    return ::operator new(SmallestBlock << index);
}

void Deallocate(void* pointer, std::size_t bytes) noexcept {
    const std::size_t index = ClassOf(bytes);
    if (index < ClassCount) {
        Pool& pool = GetPool();
        std::scoped_lock lock{pool.mutex};
        if (auto& blocks = pool.free[index]; blocks.size() < MaxBlocks(index)) {
            blocks.push_back(pointer);
            return;
        }
    }
    ::operator delete(pointer);
}

void Trim() noexcept {
    Pool& pool = GetPool();
    std::scoped_lock lock{pool.mutex};
    for (auto& blocks : pool.free) {
        for (void* const block : blocks) {
            ::operator delete(block);
        }
        blocks.clear();
    }
}

std::size_t PooledBytes() noexcept {
    Pool& pool = GetPool();
    std::scoped_lock lock{pool.mutex};
    std::size_t bytes = 0;
    for (std::size_t index = 0; index < ClassCount; ++index) {
        bytes += pool.free[index].size() * (SmallestBlock << index);
    }
    return bytes;
}

} // namespace CommandWordsPool

namespace {

void CopierPause() {
#if defined(_M_X64) || defined(__x86_64__)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

/// Copies command lists queued behind a resumed acquire again (DmaPusher::Step) on a thread of
/// its own, in the order they were queued, while the GPU thread goes on with the list it resumed
/// in and waits for a list's copy only once it reaches it. At Ocarina of Time's water the copies
/// took ~13% of the GPU thread's work, at the resumes the back waited for.
class SnapshotCopier {
public:
    struct Job {
        const MemoryManager* memory;
        CommandList* list;
    };

    static SnapshotCopier& Get() {
        static SnapshotCopier copier;
        started.store(true, std::memory_order_release);
        return copier;
    }
    [[nodiscard]] static bool Started() {
        return started.load(std::memory_order_acquire);
    }

    /// Queues `job`; its number, or 0 when the queue is full.
    u64 Queue(const Job& job) {
        std::scoped_lock lock{queue_mutex};
        const u64 queued = published.load(std::memory_order_relaxed);
        if (queued - completed.load(std::memory_order_acquire) >= Capacity) {
            return 0;
        }
        jobs[queued % Capacity] = job;
        published.store(queued + 1, std::memory_order_seq_cst);
        if (sleeping.load(std::memory_order_seq_cst)) {
            wake.fetch_add(1, std::memory_order_seq_cst);
            wake.notify_one();
        }
        return queued + 1;
    }

    /// Waits until job `number` and the ones before it ran.
    void WaitFor(u64 number) const {
        for (u32 spins = 0;; ++spins) {
            const u64 done = completed.load(std::memory_order_acquire);
            if (done >= number) {
                return;
            }
            if (spins < 4096) {
                CopierPause();
            } else {
                completed.wait(done, std::memory_order_acquire);
            }
        }
    }
    void WaitIdle() const {
        WaitFor(published.load(std::memory_order_acquire));
    }

private:
    SnapshotCopier() : thread{[this](std::stop_token token) { Loop(token); }} {}
    ~SnapshotCopier() {
        thread.request_stop();
        wake.fetch_add(1, std::memory_order_seq_cst);
        wake.notify_one();
    }

    void Loop(std::stop_token token) {
        Common::SetCurrentThreadName("GPUSnapshot");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::High);
        u64 done = 0;
        while (!token.stop_requested()) {
            u64 available = published.load(std::memory_order_acquire);
            for (u32 spins = 0; available == done && spins < 2048; ++spins) {
                CopierPause();
                available = published.load(std::memory_order_acquire);
            }
            if (available == done) {
                // Queue reads `sleeping` after it publishes: one of the two sees the other.
                sleeping.store(true, std::memory_order_seq_cst);
                const u32 seen = wake.load(std::memory_order_seq_cst);
                if (published.load(std::memory_order_seq_cst) == done && !token.stop_requested()) {
                    wake.wait(seen, std::memory_order_seq_cst);
                }
                sleeping.store(false, std::memory_order_relaxed);
                continue;
            }
            for (; done != available; ++done) {
                Copy(jobs[done % Capacity]);
                completed.store(done + 1, std::memory_order_release);
                completed.notify_all();
            }
        }
    }

    static void Copy(const Job& job) {
        CommandList& list = *job.list;
        for (size_t i = 0; i < list.command_lists.size() && i < list.submitted_offsets.size();
             ++i) {
            const CommandListHeader& entry = list.command_lists[i];
            const u32 offset = list.submitted_offsets[i];
            if (offset + entry.size > list.submitted_words.size()) {
                continue;
            }
            job.memory->ReadBlockUnsafe(entry.addr, list.submitted_words.data() + offset,
                                        entry.size * sizeof(u32));
        }
    }

    static constexpr u64 Capacity = 256;
    static inline std::atomic<bool> started{};
    std::mutex queue_mutex; ///< Queue's: jobs and the number it publishes
    std::array<Job, Capacity> jobs{};
    alignas(64) std::atomic<u64> published{};
    alignas(64) std::atomic<u64> completed{};
    std::atomic<bool> sleeping{};
    std::atomic<u32> wake{};
    std::jthread thread; ///< Last: it starts once the rest is constructed
};

/// Waits for the snapshot copier's job on `list`, if any: the list's words are needed now, or
/// about to be copied on this thread.
void WaitForCopyJob(CommandList& list) {
    if (list.copy_job != 0) {
        SnapshotCopier::Get().WaitFor(list.copy_job);
        list.copy_job = 0;
    }
}

} // Anonymous namespace

void DmaPusher::WaitForSnapshotCopies() {
    if (SnapshotCopier::Started()) {
        SnapshotCopier::Get().WaitIdle();
    }
}

bool DmaPusher::QueueSnapshotCopy(CommandList& list, u64 now) {
    const u64 number = SnapshotCopier::Get().Queue({&memory_manager, &list});
    if (number == 0) {
        return false;
    }
    list.copy_job = number;
    list.snapshot_suspensions = now;
    // The copy covers them.
    list.deferred_entries.clear();
    return true;
}

bool DmaPusher::IsMemoryWriter(const Engines::EngineInterface& engine, Engines::EngineTypes type,
                              u32 method) {
    if (type == Engines::EngineTypes::KeplerCompute) {
        return static_cast<const Engines::KeplerCompute&>(engine).MayWriteMemory(method);
    }
    if (type == Engines::EngineTypes::MaxwellDMA) {
        return method >= MacroRegistersStart || engine.execution_mask[method];
    }
    return false;
}

DmaPusher::DmaPusher(Core::System& system_, MemoryManager& memory_manager_, Control::ChannelState& channel_state_)
    : system{system_}
    , memory_manager{memory_manager_}
    , channel_state{channel_state_}
    , signal_sync{false}
    , synced{false}
{}

DmaPusher::~DmaPusher() {
    // Jobs of the snapshot copier point into dma_pushbuffer.
    WaitForSnapshotCopies();
    dma_pushbuffer.clear();
    CommandWordsPool::Trim();
}

bool DmaPusher::CanResumeAcquire() {
    if (pending_list_tick) {
        VideoCommon::Count(VideoCommon::g_acquire_stats.list_polls);
        // Before the check: a tick the host GPU passes after it wakes the GPU thread.
        Nx2PendingWake::Get().WaitForGpuTick(*pending_list_tick);
        return rasterizer->IsGpuTickDone(*pending_list_tick);
    }
    VideoCommon::Count(VideoCommon::g_acquire_stats.acquire_polls);
    return puller.CanResumeAcquire(*this);
}

void DmaPusher::DispatchCalls() {
    // The sub-index is kept: a channel suspended on a semaphore resumes inside its command list.
    dma_state.is_last_call = true;
    while (system.IsPoweredOn()) {
        if (!Step()) {
            break;
        }
    }
    if (auto& split = VideoCommon::GpuSplit::Get(); split.Active()) {
        split.Defer([gpu = &system.GPU()] {
            gpu->FlushCommands();
            gpu->OnCommandListEnd();
        });
        split.Publish();
        return;
    }
    VideoCommon::Nx2FastDraw::BreakUnsplit(VideoCommon::Nx2FastDraw::Reason::Call);
    system.GPU().FlushCommands();
    system.GPU().OnCommandListEnd();
}

namespace {

enum class LiveReadReason : u32 {
    Resumed,
    SuspendedCopy,
    SuspensionsChanged,
    GpuWritten,
    SafeDirty,
    Count,
};

/// EDEN_NX2_LIVE_READ_CHECK: compares the words an entry was parsed from with its submit-time copy.
void CheckLiveRead(LiveReadReason reason, const CommandListHeader& header,
                   std::span<const CommandHeader> parsed, const CommandHeader* copy) {
    constexpr size_t count = static_cast<size_t>(LiveReadReason::Count);
    static std::array<std::atomic<u64>, count> checked{};
    static std::array<std::atomic<u64>, count> differing{};
    static std::atomic<u64> total_checked{};
    static constexpr std::array<const char*, count> names{
        "resumed entry", "copied during a suspension", "suspension count changed",
        "GPU-written page", "safe read of dirty memory"};
    const size_t r = static_cast<size_t>(reason);
    u32 first = ~0U, words = 0;
    for (u32 i = 0; i < parsed.size(); ++i) {
        if (copy[i].argument != parsed[i].argument) {
            first = std::min(first, i);
            ++words;
        }
    }
    ++checked[r];
    const u64 n = total_checked.fetch_add(1) + 1;
    if (words != 0 && differing[r].fetch_add(1) < 4) {
        LOG_WARNING(HW_GPU,
                    "Entry {:#x}+{:#x} parsed from memory ({}) differs from its submit-time copy "
                    "in {} words, first at word {}",
                    u64{header.addr}, u64{header.size}, names[r], words, first);
    }
    if ((n % 10000) == 0) {
        for (size_t i = 0; i < count; ++i) {
            LOG_INFO(HW_GPU,
                     "Entries parsed from memory ({}): {} checked, {} differ from the "
                     "submit-time copy",
                     names[i], checked[i].load(), differing[i].load());
        }
    }
}

} // Anonymous namespace

bool DmaPusher::Step() {
    if (!ib_enable || dma_pushbuffer.empty()) {
        return false;
    }
    WaitForCopyJob(dma_pushbuffer.front());
    // Waiting for the GPU's copy of a command list this channel reads next (ReadGpuWrittenCommands).
    if (pending_list_tick) {
        if (!rasterizer->IsGpuTickDone(*pending_list_tick)) {
            return false;
        }
        pending_list_tick.reset();
        resumed_list_read = true;
    }
    // Only for the entry that suspended: an acquire still waiting, the safe-read path or a stopped
    // split must not leave it set for a later list (which would then skip its writer wait).
    SCOPE_EXIT {
        resumed_list_read = false;
    };
    const u64 suspensions_before = suspensions.load(std::memory_order_relaxed);
    if (!puller.ResumeAcquire(*this)) {
        return false;
    }
    // Lists queued while the channel waited were read from memory, not as submitted: the game
    // writes the commands a list runs before it releases the acquire, so the words at submit time
    // could be older. Reading them as late as the parse is too late in Hyrule Warriors: Age of
    // Imprisonment fights: a command ring the game had already refilled for a later frame, read
    // as this frame's commands (methods on unbound subchannels, garbage QMDs, then a channel
    // waiting forever on a release it never got). The acquire is released now, so the commands
    // are written and the memory not yet reused: copy them here. EDEN_NX2_RESNAPSHOT=0: off.
    // The current list's entries before this one ran already, and an entry the acquire suspended
    // inside reads its remaining words from memory anyway (CanUseSubmittedCommands). The list it
    // resumes in is copied here; the snapshot copier copies the later ones meanwhile.
    if (ResnapshotEnabled() && suspensions.load(std::memory_order_relaxed) != suspensions_before) {
        const u64 now = suspensions.load(std::memory_order_acquire);
        // The copy takes the front a while: what it sent before goes to the back first.
        if (auto& split = VideoCommon::GpuSplit::Get(); split.Active()) {
            split.Publish();
        }
        size_t first_entry = dma_pushbuffer_subindex + (command_resume_offset != 0 ? 1 : 0);
        bool current = true;
        for (CommandList& list : dma_pushbuffer) {
            if (!list.submitted_offsets.empty() &&
                (current || !QueueSnapshotCopy(list, now))) {
                RefreshSnapshot(list, now, first_entry);
            }
            first_entry = 0;
            current = false;
        }
    }

    CommandList& command_list = dma_pushbuffer.front();

    const size_t prefetch_size = command_list.prefetch_command_list.size();
    const size_t command_list_size = command_list.command_lists.size();

    if (prefetch_size == 0 && command_list_size == 0) {
        dma_pushbuffer.pop_front();
        dma_pushbuffer_subindex = 0;
        return true;
    }

    if (prefetch_size > 0) {
        const std::span<const CommandHeader> commands{command_list.prefetch_command_list};
        command_resume_offset +=
            ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
        if (puller.HasPendingAcquire()) {
            return false;
        }
        command_resume_offset = 0;
        dma_pushbuffer.pop_front();
        return true;
    }

    auto& current_command = command_list.command_lists[dma_pushbuffer_subindex];
    const CommandListHeader& header = current_command;
    dma_state.dma_get = header.addr;

    if (signal_sync && !synced) {
        std::unique_lock lk(sync_mutex);
        sync_cv.wait(lk, [this]() { return synced.load(); });
        signal_sync = false;
        synced = false;
    }

    if (header.size > 0) {
        if (header.sync && g_nx2_ampere.load(std::memory_order_relaxed)) {
            VideoCommon::GpuSplit::Get().NoteSync(VideoCommon::UnboundedCause::GpSync);
            VideoCommon::GpuSplit::Get().NoteUnboundedWrite(false,
                                                            VideoCommon::UnboundedCause::GpSync);
        }
        // EDEN_NX2_FETCH_DRAIN=1: wait for the back before every entry, as before the split
        // overlapped the two halves again.
        static const bool fetch_drain = std::getenv("EDEN_NX2_FETCH_DRAIN") != nullptr;
        if (fetch_drain && g_nx2_ampere.load(std::memory_order_relaxed)) {
            VideoCommon::GpuSplit::Get().Drain(VideoCommon::DrainSite::FetchDrain);
        }
        bool gpu_written = IsGpuWrittenCommands(dma_state.dma_get,
                                                 size_t{header.size} * sizeof(u32));
        if (subchannels[dma_state.subchannel] && dma_state.method_count) {
            const auto engine = subchannel_type[dma_state.subchannel];
            const bool kepler_payload = engine == Engines::EngineTypes::KeplerCompute && dma_state.method == ComputeInline && dma_state.non_incrementing;
            const bool macro_payload = engine == Engines::EngineTypes::Maxwell3D && dma_state.method >= MacroRegistersStart;
            if (kepler_payload || macro_payload) {
                const size_t words = std::min<size_t>(dma_state.method_count, header.size);
                auto* const engine_state = subchannels[dma_state.subchannel];
                if (auto& split = VideoCommon::GpuSplit::Get(); split.Active()) {
                    // The caches behind IsMemoryDirty belong to the split's back thread.
                    split.Defer([engine_state, memory = &memory_manager, address = GPUVAddr{dma_state.dma_get},
                                 bytes = words * sizeof(u32)] {
                        engine_state->current_dirty = memory->IsMemoryDirty(address, bytes);
                    }, VideoCommon::GpuSplit::FastDrawNeutral);
                } else {
                    engine_state->current_dirty = memory_manager.IsMemoryDirty(dma_state.dma_get, words * sizeof(u32));
                }
            }
        }
        if (command_resume_offset == 0) {
            static const bool park_split_methods = std::getenv("EDEN_NX2_PARK_SPLIT_METHODS") != nullptr;
            if (g_nx2_ampere) {
                if (static u32 split_logs{}; dma_state.method_count != 0 && split_logs < 64) {
                    ++split_logs;
                    LOG_DEBUG(HW_GPU, "Split method {:#x} ({} left) on ch {}: next entry {:#x} size {} raw {:#x} (level bit {}, priv bit {}), expected {:#x}, parked {}",
                             dma_state.method, dma_state.method_count, channel_state.bind_id,
                             u64{header.addr}, u64{header.size}, header.raw, u64{header.is_push_buffer},
                             u64{header.allow_flush}, split_method_end, parked_methods.size());
                    std::array<u32, 8> next_words{};
                    std::array<u32, 4> prev_words{};
                    memory_manager.ReadBlockUnsafe(header.addr, next_words.data(),
                                             std::min<size_t>(header.size, 8) * sizeof(u32));
                    memory_manager.ReadBlockUnsafe(split_method_end - sizeof(prev_words), prev_words.data(),
                                             sizeof(prev_words));
                    LOG_DEBUG(HW_GPU, "  previous entry ends {:08x}; next entry starts {:08x}",
                              fmt::join(prev_words, " "), fmt::join(next_words, " "));
                }
                // Macro payloads can span noncontiguous entries of any size. For a register
                // write, treat a mismatched entry as a call only if the split resumes later at
                // the end of the previous entry.
                const bool park_call =
                    !park_split_methods && dma_state.method_count != 0 &&
                    dma_state.method < MacroRegistersStart && header.addr != split_method_end &&
                    header.size != dma_state.method_count &&
                    SplitResumesLater(command_list, dma_pushbuffer_subindex + 1);
                if (park_call) {
                    static std::atomic<u32> reported{};
                    if (reported.fetch_add(1) < 8) {
                        LOG_INFO(HW_GPU,
                                 "Split method {:#x} ({} left) on ch {}: entry {:#x}+{} is a "
                                 "call, the method resumes at {:#x}",
                                 dma_state.method, dma_state.method_count, channel_state.bind_id,
                                 u64{header.addr}, u64{header.size}, split_method_end);
                    }
                }
                if (park_split_methods || park_call || !parked_methods.empty()) {
                    ResolveSplitMethod(header.addr, park_split_methods || park_call);
                }
            }
            if (dma_pushbuffer_subindex < command_list.submit_hashes.size()) {
                CheckSubmitHash(header, command_list.submit_hashes[dma_pushbuffer_subindex]);
            }
        }
        // A resumed entry is read again: the words after the acquire may be new by now.
        // A safe read flushes the caches, which belong to the split's back thread while it runs:
        // there the GPU-written list tracking below and FlushCachedCommands take its place (#1808;
        // on the #717 front the split still only starts with unsafe reads, MaybeStart).
        const bool safe_reads =
            Settings::IsDMALevelDefault() ? Settings::IsGPULevelHigh() : Settings::IsDMALevelSafe();
        const bool use_safe = !VideoCommon::GpuSplit::Get().Active() && safe_reads;
        if (VideoCommon::GpuSplit::Get().Active() && safe_reads) {
            // Safe reads wait for all of the work before the last host-level wait, draws
            // included: a queued draw may write the list's page for the first time.
            VideoCommon::GpuSplit::Get().WaitForSync();
        }
        if (VideoCommon::GpuSplit::Get().Active() &&
            (safe_reads || (!gpu_written && WaitForListFetch(dma_state.dma_get,
                                                             size_t{header.size} * sizeof(u32))))) {
            gpu_written =
                IsGpuWrittenCommands(dma_state.dma_get, size_t{header.size} * sizeof(u32));
        }
        // Resume and GPU-written entries need live words, even after a flush cleared dirty state.
        bool submitted = (command_list.snapshot_suspensions & 1) == 0 &&
                         command_list.snapshot_suspensions ==
                             suspensions.load(std::memory_order_acquire) &&
                         VideoCommon::CanUseSubmittedCommands(
            command_resume_offset != 0,
            dma_pushbuffer_subindex < command_list.submitted_offsets.size() &&
                !std::ranges::binary_search(command_list.deferred_entries,
                                            static_cast<u32>(dma_pushbuffer_subindex)),
            gpu_written,
            use_safe && memory_manager.IsMemoryDirty(dma_state.dma_get,
                                                     header.size * sizeof(u32)));
        const bool caches_flushed =
            safe_reads && VideoCommon::GpuSplit::Get().Active() &&
            FlushCachedCommands(dma_state.dma_get, size_t{header.size} * sizeof(u32), !submitted);
        if (caches_flushed) {
            submitted = false;
        }
        // An entry parsed from memory instead of its submit-time copy is the way a command
        // ring the game already refilled gets read as this frame's commands (garbage methods,
        // unbound subchannels, render targets of absurd size). EDEN_NX2_LIVE_READ_CHECK counts
        // how often the words parsed differ from the copy, by the reason the copy was skipped.
        static const bool live_read_check = std::getenv("EDEN_NX2_LIVE_READ_CHECK") != nullptr;
        const CommandHeader* const submitted_copy =
            live_read_check && !submitted &&
                    dma_pushbuffer_subindex < command_list.submitted_offsets.size() &&
                    !std::ranges::binary_search(command_list.deferred_entries,
                                                static_cast<u32>(dma_pushbuffer_subindex))
                ? command_list.submitted_words.data() +
                      command_list.submitted_offsets[dma_pushbuffer_subindex]
                : nullptr;
        const LiveReadReason live_read_reason =
            submitted_copy == nullptr                       ? LiveReadReason::Count
            : command_resume_offset != 0                    ? LiveReadReason::Resumed
            : (command_list.snapshot_suspensions & 1) != 0  ? LiveReadReason::SuspendedCopy
            : command_list.snapshot_suspensions != suspensions.load(std::memory_order_acquire)
                ? LiveReadReason::SuspensionsChanged
            : gpu_written ? LiveReadReason::GpuWritten
                          : LiveReadReason::SafeDirty;
        // EDEN_NX2_LIST_MACRO_TRACE: what a GPU-written entry held and the macro calls it fed.
        namespace ListTrace = VideoCommon::ListMacroTrace;
        const auto begin_list_trace = [&](ListTrace::Path path) {
            if (!ListTrace::g_enabled) {
                return false;
            }
            const auto type = subchannel_type[dma_state.subchannel];
            const auto engine = type == Engines::EngineTypes::Maxwell3D ? ListTrace::Engine::Maxwell3D
                                : type == Engines::EngineTypes::KeplerCompute
                                    ? ListTrace::Engine::Compute
                                    : ListTrace::Engine::Other;
            const u64 wait_start = std::exchange(list_trace_wait_start, 0);
            ListTrace::BeginEntry(wait_start != 0 ? ListTrace::Path::Waited : path,
                                  wait_start != 0 ? ListTrace::Now() - wait_start : 0, engine,
                                  subchannels[dma_state.subchannel], dma_state.method,
                                  dma_state.method_count,
                                  static_cast<u32>(header.size - command_resume_offset));
            return true;
        };
        const auto end_list_trace = [&] {
            // Only a call the front runs reaches ListTrace::BeginCall (see CallMethod).
            auto* const engine = subchannels[dma_state.subchannel];
            const auto type = subchannel_type[dma_state.subchannel];
            const auto& split = VideoCommon::GpuSplit::Get();
            const bool front_macro =
                dma_state.method_count != 0 && dma_state.method >= MacroRegistersStart &&
                split.Active() && split.FrontMacros() &&
                (type == Engines::EngineTypes::Maxwell3D
                     ? static_cast<Engines::Maxwell3D*>(engine)
                           ->GetNativeMacroEngine()
                           .native_turing
                     : type == Engines::EngineTypes::KeplerCompute &&
                           static_cast<Engines::KeplerCompute*>(engine)->FrontRunsMacros() &&
                           static_cast<Engines::KeplerCompute*>(engine)->FrontRunsMacroWord(
                               dma_state.method));
            ListTrace::EndEntry(front_macro ? engine : nullptr, dma_state.method_count);
        };
        if (submitted) {
            const std::span<const CommandHeader> commands{
                command_list.submitted_words.data() +
                    command_list.submitted_offsets[dma_pushbuffer_subindex],
                header.size};
            RecordParsedEntry(header, commands);
            Nx2CmdPageDiag::CountEntry(Nx2CmdPageDiag::Path::Submitted);
            command_resume_offset += ProcessCommands(commands, 0);
        } else if (use_safe) {
            Tegra::Memory::GpuGuestMemory<Tegra::CommandHeader, Tegra::Memory::GuestMemoryFlags::SafeRead>headers(memory_manager, dma_state.dma_get, header.size, &command_headers);
            const std::span<const CommandHeader> commands{headers.data(), headers.size()};
            RecordParsedEntry(header, commands);
            if (submitted_copy != nullptr) {
                CheckLiveRead(live_read_reason, header, commands, submitted_copy);
            }
            Nx2CmdPageDiag::CountEntry(Nx2CmdPageDiag::Path::Safe);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
        } else if (gpu_written &&
                   (TakeListDraw(dma_state.dma_get, static_cast<u32>(header.size)) ||
                    TakeListDispatch(dma_state.dma_get, static_cast<u32>(header.size)) ||
                    TakeListIndexedDraw(dma_state.dma_get, static_cast<u32>(header.size)))) {
            // Nothing to parse: the words stay on the host GPU, the call is complete.
        } else if (bool pending = false;
                   !caches_flushed &&
                   (ReadGpuWrittenCommands(dma_state.dma_get, static_cast<u32>(header.size),
                                           &pending) ||
                    pending)) {
            if (pending) {
                // Parsed again once the GPU copied the list; other channels run meanwhile.
                if (ListTrace::g_enabled && list_trace_wait_start == 0) {
                    list_trace_wait_start = ListTrace::Now();
                }
                return false;
            }
            const std::span<const CommandHeader> commands{command_headers.data(), header.size};
            RecordParsedEntry(header, commands);
            if (submitted_copy != nullptr) {
                CheckLiveRead(live_read_reason, header, commands, submitted_copy);
            }
            Nx2CmdPageDiag::CountEntry(Nx2CmdPageDiag::Path::Copy);
            const bool traced = begin_list_trace(ListTrace::Path::Copied);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
            if (traced) {
                end_list_trace();
            }
        } else {
            // After an image write FlushCachedCommands wrote every cache out: a buffer cache list
            // copy would be older than the image's words.
            const bool flushed =
                !caches_flushed &&
                FlushGpuWrittenCommands(dma_state.dma_get, size_t{header.size} * sizeof(u32));
            Tegra::Memory::GpuGuestMemory<Tegra::CommandHeader, Tegra::Memory::GuestMemoryFlags::UnsafeRead>headers(memory_manager, dma_state.dma_get, header.size, &command_headers);
            const std::span<const CommandHeader> commands{headers.data(), headers.size()};
            RecordParsedEntry(header, commands);
            if (submitted_copy != nullptr) {
                CheckLiveRead(live_read_reason, header, commands, submitted_copy);
            }
            Nx2CmdPageDiag::CountEntry(Nx2CmdPageDiag::Path::Slow);
            const bool traced = flushed && begin_list_trace(ListTrace::Path::Flushed);
            command_resume_offset +=
                ProcessCommands(commands.subspan(command_resume_offset), command_resume_offset);
            if (traced) {
                end_list_trace();
            }
        }
        if (puller.HasPendingAcquire()) {
            return false;
        }
        command_resume_offset = 0;
        if (dma_state.method_count != 0) {
            split_method_end = header.addr + header.size * sizeof(u32);
        }
    }

    if (++dma_pushbuffer_subindex >= command_list_size) {
        // A split method resumes within the submission that split it; ring addresses repeat
        // every frame, so a stale one could otherwise swallow the headers of a later entry.
        for (const auto& parked : parked_methods) {
            static std::atomic<u32> reported{};
            if (reported.fetch_add(1) < 16) {
                LOG_WARNING(HW_GPU,
                            "Submission ended with parked method {:#x} (sub {}, {} words left, "
                            "resume {:#x})",
                            parked.method, parked.subchannel, parked.method_count,
                            parked.resume_address);
            }
        }
        parked_methods.clear();
        dma_pushbuffer.pop_front();
        dma_pushbuffer_subindex = 0;
    } else {
        signal_sync = command_list.command_lists[dma_pushbuffer_subindex].sync && Settings::values.sync_memory_operations.GetValue();
    }

    if (signal_sync) {
        VideoCommon::GpuSplit::Get().Run([this] {
            rasterizer->SignalFence([this]() {
                std::scoped_lock lk(sync_mutex);
                synced = true;
                sync_cv.notify_all();
            });
        }, VideoCommon::DrainSite::GpSyncFence);
    }

    return true;
}

LICHII_NO_INLINE bool DmaPusher::RunIncreasing3D(std::span<const CommandHeader> words,
                                                 size_t word_offset) {
    const u32 method = dma_state.method;
    const u32 count = dma_state.method_count;
    if (count > words.size() || method < non_puller_methods ||
        method + count > MacroRegistersStart || semaphore_watch != 0 ||
        puller.HasPendingAcquire()) {
        return false;
    }
    auto* const engine = subchannels[dma_state.subchannel];
    if (engine == nullptr ||
        subchannel_type[dma_state.subchannel] != Engines::EngineTypes::Maxwell3D) {
        return false;
    }
    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(engine);
    if (!maxwell3d->GetNativeMacroEngine().native_turing) {
        return false;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    for (u32 i = 0; i < count; ++i) {
        maxwell3d->FrontCallMethod(system, split, method + i, words[i].argument, i + 1 == count);
    }
    dma_state.dma_word_offset = u64((word_offset + count - 1) * sizeof(u32));
    dma_state.is_last_call = true;
    dma_state.method = method + count;
    dma_state.method_count = 0;
    return true;
}

size_t DmaPusher::ProcessCommands(std::span<const CommandHeader> commands, size_t word_offset) {
    for (size_t index = 0; index < commands.size();) {
        // Data word of methods command
        if (dma_state.method_count && dma_state.non_incrementing) {
            auto const& command_header = commands[index]; //must ref (MUltiMethod re)
            dma_state.dma_word_offset = u64((word_offset + index) * sizeof(u32));
            u32 max_write = u32(std::min<std::size_t>(index + dma_state.method_count, commands.size()) - index);
            if (g_nx2_ampere && dma_state.method < non_puller_methods) {
                max_write = 1; // a semaphore acquire may suspend the channel after any word
            }
            CallMultiMethod(&command_header.argument, max_write);
            dma_state.method_count -= max_write;
            dma_state.is_last_call = true;
            index += max_write;
        } else if (dma_state.method_count) {
            // Fast-path batching for consecutive non-execution methods in increasing mode
            if (!dma_state.non_incrementing && !dma_increment_once &&
                dma_state.method >= non_puller_methods &&
                !VideoCommon::GpuSplit::Get().Active() &&
                semaphore_watch == 0) {
                auto subchannel = subchannels[dma_state.subchannel];
                if (subchannel != nullptr) {
                    const size_t available = std::min<size_t>(dma_state.method_count, commands.size() - index);
                    u32 batch_count = 0;
                    while (batch_count < available &&
                           (dma_state.method + batch_count) < subchannel->execution_mask.size() &&
                           !subchannel->execution_mask[dma_state.method + batch_count]) {
                        ++batch_count;
                    }
                    if (batch_count > 1) {
                        if (!subchannel->reports_fast_draw_breaks) {
                            VideoCommon::Nx2FastDraw::BreakUnsplit(
                                VideoCommon::Nx2FastDraw::Reason::OtherEngine);
                        }
                        for (u32 i = 0; i < batch_count; ++i) {
                            subchannel->method_sink.emplace_back(dma_state.method + i, commands[index + i].argument);
                        }
                        dma_state.method += batch_count;
                        dma_state.method_count -= batch_count;
                        index += batch_count;
                        continue;
                    }
                }
            }

            auto const command_header = commands[index]; //can copy
            dma_state.dma_word_offset = u64((word_offset + index) * sizeof(u32));
            dma_state.is_last_call = dma_state.method_count <= 1;
            CallMethod(command_header.argument);
            dma_state.method += !dma_state.non_incrementing ? 1 : 0;
            dma_state.non_incrementing |= dma_increment_once;
            dma_state.method_count--;
            index++;
        } else {
            auto const command_header = commands[index]; //can copy
            // No command active - this is the first word of a new one
            switch (command_header.mode) {
            case SubmissionMode::Increasing: {
                SetState(command_header);
                dma_state.non_incrementing = false;
                dma_increment_once = false;
                auto& split = VideoCommon::GpuSplit::Get();
                const u32 count = dma_state.method_count;
                if (split.Active() && split.FrontMacros() && count > 1 &&
                    RunIncreasing3D(commands.subspan(index + 1), word_offset + index + 1)) {
                    index += count;
                }
                break;
            }
            case SubmissionMode::NonIncreasing:
                SetState(command_header);
                dma_state.non_incrementing = true;
                dma_increment_once = false;
                break;
            case SubmissionMode::Inline:
                dma_state.method = command_header.method;
                dma_state.subchannel = command_header.subchannel;
                dma_state.dma_word_offset = u64(-s64(dma_state.dma_get)); // negate to set address as 0
                CallMethod(command_header.arg_count);
                dma_state.non_incrementing = true;
                dma_increment_once = false;
                break;
            case SubmissionMode::IncreaseOnce:
                SetState(command_header);
                dma_state.non_incrementing = false;
                dma_increment_once = true;
                break;
            default:
                break;
            }
            index++;
        }
        if (puller.HasPendingAcquire()) {
            return index;
        }
    }
    return commands.size();
}

// NVN on Switch 2 ends GPFIFO entries in the middle of a method's data and calls another command
// buffer before the entry that carries the rest. Run the call with a clean method state and
// resume the unfinished method when the stream continues at its split address.
void DmaPusher::ResolveSplitMethod(GPUVAddr entry_address, bool park) {
    const auto continued = std::ranges::find(parked_methods, entry_address,
                                             &ParkedMethod::resume_address);
    const bool can_park =
        park || (continued != parked_methods.end() && dma_state.method < MacroRegistersStart);
    std::optional<ParkedMethod> resume;
    if (continued != parked_methods.end()) {
        resume = *continued;
        parked_methods.erase(continued);
    }
    if (can_park && dma_state.method_count != 0 && entry_address != split_method_end) {
        if (parked_methods.size() == MaxParkedMethods) {
            static std::atomic<u32> reported{};
            if (reported.fetch_add(1) < 8) {
                const auto& oldest = parked_methods.front();
                LOG_WARNING(HW_GPU,
                            "Dropping parked method {:#x} (sub {}, {} words left, resume {:#x})",
                            oldest.method, oldest.subchannel, oldest.method_count,
                            oldest.resume_address);
            }
            parked_methods.erase(parked_methods.begin());
        }
        parked_methods.push_back(ParkedMethod{
            .method = dma_state.method,
            .subchannel = dma_state.subchannel,
            .method_count = dma_state.method_count,
            .non_incrementing = dma_state.non_incrementing,
            .increment_once = dma_increment_once,
            .resume_address = split_method_end,
        });
        dma_state.method_count = 0;
        dma_increment_once = false;
    }
    if (resume && dma_state.method_count == 0) {
        dma_state.method = resume->method;
        dma_state.subchannel = resume->subchannel;
        dma_state.method_count = resume->method_count;
        dma_state.non_incrementing = resume->non_incrementing;
        dma_increment_once = resume->increment_once;
        split_method_end = entry_address;
    }
}

bool DmaPusher::SplitResumesLater(const CommandList& list, size_t from) const {
    for (size_t i = from; i < list.command_lists.size(); ++i) {
        if (list.command_lists[i].size > 0 && list.command_lists[i].addr == split_method_end) {
            return true;
        }
    }
    return false;
}

void DmaPusher::SetState(const CommandHeader& command_header) {
    dma_state.method = command_header.method;
    dma_state.subchannel = command_header.subchannel;
    dma_state.method_count = command_header.method_count;
}


void DmaPusher::WatchArgument(u32 method, u32 argument) const {
    const u32 watch = semaphore_watch;
    if ((argument & ~0xfU) == watch) {
        LOG_INFO(HW_GPU, "Semaphore watch: channel {} subchannel {} method {:#x} argument {:#x}",
                 channel_state.bind_id, dma_state.subchannel, method, argument);
    }
}

bool DmaPusher::WantsSegment() const {
    // Only macro parameters and compute uploads read the engine's current_dma_segment.
    const auto engine = subchannel_type[dma_state.subchannel];
    return engine == Engines::EngineTypes::KeplerCompute ||
           (engine == Engines::EngineTypes::Maxwell3D && dma_state.method >= MacroRegistersStart);
}

void DmaPusher::CallMethod(u32 argument) {
    if (semaphore_watch != 0) [[unlikely]] {
        WatchArgument(dma_state.method, argument);
    }
    auto& split = VideoCommon::GpuSplit::Get();
    if (dma_state.method < non_puller_methods) {
        puller.CallPullerMethod(*this, Engines::Puller::MethodCall{
            dma_state.method,
            argument,
            dma_state.subchannel,
            dma_state.method_count,
        });
    } else {
        auto subchannel = subchannels[dma_state.subchannel];
        if (subchannel == nullptr) {
            ReportUnboundSubchannel();
            return;
        }
        const auto engine_type = subchannel_type[dma_state.subchannel];
        if (engine_type == Engines::EngineTypes::Maxwell3D && split.FrontMacros()) {
            // The common case first: with its macros on the front the 3D engine is no writer
            // and notes its own writes (as below, without the checks).
            auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannel);
            if (maxwell3d->GetNativeMacroEngine().native_turing) {
                maxwell3d->FrontCallMethod(system, split, dma_state.method, argument,
                                           dma_state.is_last_call);
                return;
            }
        }
        const bool writer = split.Active() &&
                            IsMemoryWriter(*subchannel, engine_type, dma_state.method);
        // 2D blits and I2M uploads write guest memory at addresses the front doesn't track: macro
        // DMA reads wait for them (Maxwell3D::FrontDmaRead).
        const bool other_writer = split.Active() &&
                                  (engine_type == Engines::EngineTypes::KeplerMemory ||
                                   engine_type == Engines::EngineTypes::Fermi2D) &&
                                  subchannel->execution_mask[dma_state.method];
        const BackWrites back_writes =
            split.NarrowDrains()
                ? FrontBackWrites(*subchannel, engine_type, dma_state.method, &argument, 1)
                : BackWrites{};
        SCOPE_EXIT {
            if (writer) {
                split.NoteWriter();
            } else if (other_writer) {
                split.NoteMemoryWrite(0, ~u64{0}, "2D or I2M");
            }
            NoteBackWrites(back_writes);
        };
        if (split.Active()) {
            const GPUVAddr segment = dma_state.dma_get + dma_state.dma_word_offset;
            if (split.FrontMacros()) {
                const auto type = subchannel_type[dma_state.subchannel];
                if (type == Engines::EngineTypes::Maxwell3D) {
                    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannel);
                    if (maxwell3d->GetNativeMacroEngine().native_turing) {
                        maxwell3d->FrontCallMethod(system, split, dma_state.method, argument,
                                                   dma_state.is_last_call);
                        return;
                    }
                } else if (type == Engines::EngineTypes::KeplerCompute) {
                    auto* const compute = static_cast<Engines::KeplerCompute*>(subchannel);
                    if (compute->FrontRunsMacros()) {
                        compute->FrontCallMethod(system, split, dma_state.method, argument,
                                                 dma_state.is_last_call, &segment);
                        return;
                    }
                }
            }
            split.Method(subchannel, dma_state.method, argument, dma_state.is_last_call,
                         WantsSegment() ? &segment : nullptr);
            return;
        }
        if (!subchannel->reports_fast_draw_breaks) {
            VideoCommon::Nx2FastDraw::BreakUnsplit(VideoCommon::Nx2FastDraw::Reason::OtherEngine);
        }
        if (!subchannel->execution_mask[dma_state.method]) {
            subchannel->method_sink.emplace_back(dma_state.method, argument);
        } else {
            VideoCommon::Nx2Profile::Scope method_scope{VideoCommon::Nx2Profile::Zone::Method};
            subchannel->ConsumeSink(system);
            subchannel->current_dma_segment = dma_state.dma_get + dma_state.dma_word_offset;
            subchannel->CallMethod(system, dma_state.method, argument, dma_state.is_last_call);
        }
    }
}

void DmaPusher::CallMultiMethod(const u32* base_start, u32 num_methods) {
    if (semaphore_watch != 0) [[unlikely]] {
        for (u32 i = 0; i < num_methods; ++i) {
            WatchArgument(dma_state.method + (dma_state.non_incrementing ? 0 : i), base_start[i]);
        }
    }
    auto& split = VideoCommon::GpuSplit::Get();
    if (dma_state.method < non_puller_methods) {
        puller.CallMultiMethod(*this, dma_state.method, dma_state.subchannel, base_start, num_methods, dma_state.method_count);
    } else {
        auto subchannel = subchannels[dma_state.subchannel];
        if (subchannel == nullptr) {
            ReportUnboundSubchannel();
            return;
        }
        const auto engine_type = subchannel_type[dma_state.subchannel];
        if (engine_type == Engines::EngineTypes::Maxwell3D && split.FrontMacros()) {
            auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannel);
            if (maxwell3d->GetNativeMacroEngine().native_turing) {
                maxwell3d->FrontCallMultiMethod(system, split, dma_state.method, base_start,
                                                num_methods, dma_state.method_count);
                return;
            }
        }
        const bool writer = split.Active() &&
                            IsMemoryWriter(*subchannel, engine_type, dma_state.method);
        // 2D blits and I2M uploads write guest memory at addresses the front doesn't track: macro
        // DMA reads wait for them (Maxwell3D::FrontDmaRead).
        const bool other_writer = split.Active() &&
                                  (engine_type == Engines::EngineTypes::KeplerMemory ||
                                   engine_type == Engines::EngineTypes::Fermi2D) &&
                                  subchannel->execution_mask[dma_state.method];
        const BackWrites back_writes =
            split.NarrowDrains()
                ? FrontBackWrites(*subchannel, engine_type, dma_state.method, base_start,
                                  num_methods)
                : BackWrites{};
        SCOPE_EXIT {
            if (writer) {
                split.NoteWriter();
            } else if (other_writer) {
                split.NoteMemoryWrite(0, ~u64{0}, "2D or I2M");
            }
            NoteBackWrites(back_writes);
        };
        if (split.Active()) {
            const GPUVAddr segment = dma_state.dma_get + dma_state.dma_word_offset;
            if (split.FrontMacros()) {
                const auto type = subchannel_type[dma_state.subchannel];
                if (type == Engines::EngineTypes::Maxwell3D) {
                    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannel);
                    if (maxwell3d->GetNativeMacroEngine().native_turing) {
                        maxwell3d->FrontCallMultiMethod(system, split, dma_state.method, base_start,
                                                        num_methods, dma_state.method_count);
                        return;
                    }
                } else if (type == Engines::EngineTypes::KeplerCompute) {
                    auto* const compute = static_cast<Engines::KeplerCompute*>(subchannel);
                    if (compute->FrontRunsMacros()) {
                        compute->FrontCallMultiMethod(system, split, dma_state.method, base_start,
                                                      num_methods, dma_state.method_count, &segment);
                        return;
                    }
                }
            }
            split.MultiMethod(subchannel, dma_state.method, base_start, num_methods,
                              dma_state.method_count, WantsSegment() ? &segment : nullptr);
            return;
        }
        if (!subchannel->reports_fast_draw_breaks) {
            VideoCommon::Nx2FastDraw::BreakUnsplit(VideoCommon::Nx2FastDraw::Reason::OtherEngine);
        }
        VideoCommon::Nx2Profile::Scope method_scope{VideoCommon::Nx2Profile::Zone::Method};
        subchannel->ConsumeSink(system);
        subchannel->current_dma_segment = dma_state.dma_get + dma_state.dma_word_offset;
        subchannel->CallMultiMethod(system, dma_state.method, base_start, num_methods, dma_state.method_count);
    }
}

DmaPusher::BackWrites DmaPusher::FrontBackWrites(Engines::EngineInterface& engine,
                                                 Engines::EngineTypes type, u32 method,
                                                 const u32* arguments, u32 count) {
    BackWrites writes;
    switch (type) {
    case Engines::EngineTypes::Nv01Timer:
        break;
    case Engines::EngineTypes::Maxwell3D:
        // With its macros on the front it notes its own (Maxwell3D::FrontNoteWrites).
        writes.unbounded =
            !static_cast<Engines::Maxwell3D&>(engine).GetNativeMacroEngine().native_turing;
        writes.cause = VideoCommon::UnboundedCause::Maxwell3DBack;
        break;
    case Engines::EngineTypes::KeplerCompute: {
        auto& compute = static_cast<Engines::KeplerCompute&>(engine);
        if (VideoCommon::GpuSplit::Get().NarrowCompute() && compute.FrontRunsMacros()) {
            // It notes its own, per launch and write (KeplerCompute::FrontNoteWrites).
            break;
        }
        // Dispatches write wherever their shaders store.
        writes.unbounded = compute.MayWriteMemory(method);
        writes.writer = writes.unbounded;
        writes.cause = method >= MacroRegistersStart ? VideoCommon::UnboundedCause::ComputeMacro
                                                     : VideoCommon::UnboundedCause::ComputeOther;
        break;
    }
    case Engines::EngineTypes::MaxwellDMA: {
        auto& dma = static_cast<Engines::MaxwellDMA&>(engine);
        const u64 session = VideoCommon::GpuSplit::Get().Session();
        for (u32 i = 0; i < count; ++i) {
            Engines::MaxwellDMA::FrontLaunchWrites launch;
            if (!dma.FrontMethod(method, arguments[i], session, launch)) {
                continue;
            }
            writes.writer = true;
            writes.unbounded |= !launch.bounded;
            writes.cause = VideoCommon::UnboundedCause::BlockLinearDma;
            for (u32 range = 0; range < launch.count; ++range) {
                if (writes.count == writes.ranges.size()) {
                    writes.unbounded = true;
                    break;
                }
                writes.ranges[writes.count++] = launch.ranges[range];
            }
        }
        break;
    }
    default:
        // Fermi2D blits, KeplerMemory inline uploads.
        writes.unbounded = method >= engine.execution_mask.size() || engine.execution_mask[method];
        writes.cause = VideoCommon::UnboundedCause::OtherEngine;
        break;
    }
    return writes;
}

void DmaPusher::NoteBackWrites(const BackWrites& writes) {
    auto& split = VideoCommon::GpuSplit::Get();
    for (u32 i = 0; i < writes.count; ++i) {
        const auto& [begin, end] = writes.ranges[i];
        split.NoteWrite(&memory_manager, begin, end - begin);
    }
    if (writes.unbounded) {
        split.NoteUnboundedWrite(writes.writer, writes.cause);
    }
}

bool DmaPusher::WaitForListWriters(GPUVAddr address, size_t size) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (!split.NarrowDrains()) {
        return split.WaitForWriters();
    }
    // By page: the pages are what IsGpuWrittenCommands and the buffer cache's list copies go by.
    const GPUVAddr first = address & ~GPUVAddr{0xfff};
    const GPUVAddr last = (address + size + 0xfff) & ~GPUVAddr{0xfff};
    // EDEN_NX2_NARROW_LIST_SYNC: the pushbuffer fetch sees what a dispatch or copy wrote only
    // after a host-level wait (GP entry sync bit, syncpoint or semaphore acquire), so the work
    // before the last one and the recorded writes over the list are enough.
    const bool waited =
        split.WaitForWritersTo(&memory_manager, first, last - first, split.NarrowListSync());
    if (VideoCommon::GpuSplit::NarrowVerify()) {
        // EDEN_NX2_NARROW_VERIFY: the pages GPU-written now and after all the writers.
        const bool written = IsGpuWrittenCommands(address, size);
        const bool waited_all = split.WaitForWriters();
        VideoCommon::GpuSplit::ReportNarrowCheck(
            VideoCommon::DrainSite::NarrowListWriters,
            written != IsGpuWrittenCommands(address, size) ? 1U : 0U, 0, address);
        return waited || waited_all;
    }
    return waited;
}

namespace {

// Device pages the front has read command lists from (one bit per 4 KiB of the 36-bit device
// address space) in the split's session g_seen_list_session. GPU thread only.
std::vector<u64> g_seen_list_pages;
u64 g_seen_list_session = ~u64{0};

} // Anonymous namespace

bool DmaPusher::MarkListPagesSeen(GPUVAddr address, size_t size) {
    const u64 session = VideoCommon::GpuSplit::Get().Session();
    if (g_seen_list_session != session) {
        g_seen_list_session = session;
        g_seen_list_pages.assign((u64{1} << (36 - 12)) / 64, 0);
    }
    bool seen = true;
    for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < address + size; page += 0x1000) {
        const auto device = memory_manager.GpuToCpuAddress(page);
        if (!device) {
            seen = false;
            continue;
        }
        const u64 index = *device >> 12;
        if (index / 64 >= g_seen_list_pages.size()) {
            seen = false;
            continue;
        }
        u64& word = g_seen_list_pages[index / 64];
        const u64 bit = u64{1} << (index % 64);
        if ((word & bit) == 0) {
            word |= bit;
            seen = false;
        }
    }
    return seen;
}

bool DmaPusher::WaitForListFetch(GPUVAddr address, size_t size) {
    auto& split = VideoCommon::GpuSplit::Get();
    // EDEN_NX2_LIST_EXACT: a list on pages the GPU never wrote (IsGpuWrittenCommands) only waits
    // for the recorded writes over its pages: the dispatches and copies that wrote command lists
    // so far wrote GPU-written pages, which take ReadGpuWrittenCommands. A page read for the
    // first time waits for all of them, so that one writing it for the first time runs (and
    // marks it) before the list is read.
    if (!split.NarrowDrains() || !split.ListExact() || VideoCommon::GpuSplit::NarrowVerify()) {
        return WaitForListWriters(address, size);
    }
    const GPUVAddr first = address & ~GPUVAddr{0xfff};
    const GPUVAddr last = (address + size + 0xfff) & ~GPUVAddr{0xfff};
    if (!MarkListPagesSeen(address, size)) {
        return split.WaitForWritersTo(&memory_manager, first, last - first, false);
    }
    return split.WaitForWritesTo(&memory_manager, first, last - first,
                                 VideoCommon::DrainSite::NarrowListWriters,
                                 VideoCommon::NarrowBase::Recorded);
}

void DmaPusher::RefreshSnapshot(CommandList& list, u64 now, size_t first_entry) {
    // An older job of the copier (queued at an earlier resume) still writes these words.
    WaitForCopyJob(list);
    list.snapshot_suspensions = now;
    for (size_t i = first_entry; i < list.command_lists.size() && i < list.submitted_offsets.size();
         ++i) {
        const CommandListHeader& entry = list.command_lists[i];
        const u32 offset = list.submitted_offsets[i];
        if (offset + entry.size > list.submitted_words.size()) {
            continue;
        }
        memory_manager.ReadBlockUnsafe(entry.addr, list.submitted_words.data() + offset,
                                       entry.size * sizeof(u32));
    }
    list.deferred_entries.clear();
}

void DmaPusher::RefreshDeferredEntries(CommandList& list) {
    for (const u32 i : list.deferred_entries) {
        if (i >= list.command_lists.size() || i >= list.submitted_offsets.size()) {
            continue;
        }
        const CommandListHeader& entry = list.command_lists[i];
        const u32 offset = list.submitted_offsets[i];
        if (offset + entry.size > list.submitted_words.size()) {
            continue;
        }
        memory_manager.ReadBlockUnsafe(entry.addr, list.submitted_words.data() + offset,
                                       entry.size * sizeof(u32));
    }
    list.deferred_entries.clear();
}

bool DmaPusher::IsGpuWrittenCommands(GPUVAddr address, size_t size) {
    if (!Tegra::g_nx2_ampere.load(std::memory_order_relaxed) || size == 0) {
        return false;
    }
    for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < address + size; page += 0x1000) {
        if (const auto device = memory_manager.GpuToCpuAddress(page);
            device && Tegra::Nx2IsGpuWritten(*device)) {
            return true;
        }
    }
    return false;
}

bool DmaPusher::ReadGpuWrittenCommands(GPUVAddr address, u32 count, bool* pending) {
    // The pages are marked as command list pages: from the next write on, the buffer cache copies
    // them to host memory right after the dispatch or copy that writes them and submits. The
    // front then waits only for the back to run that work and for the GPU to finish the copy, not
    // for everything queued and a cache flush (FlushGpuWrittenCommands: ~400 GPU round trips a
    // second in a Mario Kart World race, during which the back had nothing to do). Pages
    // FlushGpuWrittenCommands flushed whole and no GPU work wrote since are read from guest
    // memory.
    if (!Tegra::g_nx2_ampere.load(std::memory_order_relaxed) || count == 0 ||
        rasterizer == nullptr) {
        return false;
    }
    const GPUVAddr end = address + u64{count} * sizeof(u32);
    bool written = false;
    for (GPUVAddr page = address & ~GPUVAddr{0xfff}; page < end; page += 0x1000) {
        if (const auto device = memory_manager.GpuToCpuAddress(page);
            device && Tegra::Nx2IsGpuWritten(*device)) {
            Tegra::Nx2MarkCommandListPage(*device);
            written = true;
        }
    }
    if (!written) {
        return false;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    // Resuming after the copy's tick: the back ran the list's writer before the suspension
    // (this wait ran then), and waiting again would wait for the other channels' work queued
    // meanwhile too.
    const bool resumed = std::exchange(resumed_list_read, false);
    if (split.Active() && !resumed) {
        WaitForListWriters(address, size_t{count} * sizeof(u32));
    }
    bool past_sync = !split.Active();
    using GpuWrittenList = VideoCore::RasterizerInterface::GpuWrittenList;
    command_headers.resize_destructive(count);
    u8* const out = reinterpret_cast<u8*>(command_headers.data());
    for (GPUVAddr chunk = address; chunk < end;) {
        const GPUVAddr chunk_end = (std::min)(end, (chunk & ~GPUVAddr{0xfff}) + 0x1000);
        const std::span<u8> part{out + (chunk - address), static_cast<size_t>(chunk_end - chunk)};
        const auto device = memory_manager.GpuToCpuAddress(chunk);
        if (!device) {
            return false;
        }
        GpuWrittenList where = GpuWrittenList::Synced;
        if (Tegra::Nx2IsGpuWritten(*device)) {
            u64 tick = 0;
            u64* const pending_tick = pending != nullptr ? &tick : nullptr;
            where = rasterizer->ReadGpuWrittenCommandList(*device, part, past_sync, pending_tick);
            if (where == GpuWrittenList::NeedsSync) {
                const auto wait_start = Nx2CmdPageDiag::g_enabled
                                            ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
                const bool waited = split.WaitForSync();
                if (Nx2CmdPageDiag::g_enabled && waited) {
                    Nx2CmdPageDiag::NoteSyncWait(std::chrono::steady_clock::now() - wait_start);
                }
                past_sync = true;
                where = rasterizer->ReadGpuWrittenCommandList(*device, part, true, pending_tick);
            }
            if (where == GpuWrittenList::Pending) {
                // The copy is still on the GPU: the channel waits for it without blocking the
                // others (Step parses this entry again once IsGpuTickDone).
                pending_list_tick = tick;
                *pending = true;
                return false;
            }
            if (Nx2CmdPageDiag::g_enabled) {
                auto& diag = Nx2CmdPageDiag::Get();
                const u64 page = *device & ~u64{0xfff};
                if (where == GpuWrittenList::Copied) {
                    diag.reads_copied.fetch_add(1, std::memory_order_relaxed);
                } else if (where == GpuWrittenList::Synced) {
                    diag.reads_synced.fetch_add(1, std::memory_order_relaxed);
                    if (split.Active() && Nx2CmdPageDiag::IsDrawPage(page)) {
                        // The back, at this list's place: did work sent before it write the page?
                        split.Defer([page, begin = static_cast<u32>(*device - page),
                                     end = static_cast<u32>(*device - page + part.size())] {
                            Nx2CmdPageDiag::CheckMissedWrite(page, begin, end);
                        }, VideoCommon::GpuSplit::FastDrawNeutral);
                    }
                } else {
                    diag.reads_unknown.fetch_add(1, std::memory_order_relaxed);
                    if (Nx2CmdPageDiag::IsDrawPage(page)) {
                        diag.reads_unknown_draw.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
        if (where == GpuWrittenList::Unknown) {
            return false;
        }
        if (where == GpuWrittenList::Synced) {
            memory_manager.ReadBlockUnsafe(chunk, part.data(), part.size());
        }
        chunk = chunk_end;
    }
    return true;
}

bool DmaPusher::TakeListIndexedDraw(GPUVAddr address, u32 count) {
    namespace ListDraw = Tegra::Nx2ListIndexedDraw;
    const int mode = ListDraw::Mode();
    if (mode == 0) {
        return false;
    }
    ListDraw::MaybeLog();
    if (mode == 1 && !ListDraw::AbOn()) {
        return false;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    // The five words are the remaining parameters of a 3D macro call begun in the entry before,
    // on one mapped page that draws write.
    constexpr size_t bytes = 5 * sizeof(u32);
    if (count != 5 || dma_state.method_count != 5 || command_resume_offset != 0 ||
        !split.Active() || !split.FrontMacros() || dma_state.method < MacroRegistersStart ||
        (address & 0xfff) > 0x1000 - bytes || subchannels[dma_state.subchannel] == nullptr ||
        subchannel_type[dma_state.subchannel] != Engines::EngineTypes::Maxwell3D ||
        rasterizer == nullptr) {
        return false;
    }
    const auto device = memory_manager.GpuToCpuAddress(address);
    if (!device || !rasterizer->IsDrawWrittenCommandListPage(*device)) {
        return false;
    }
    // What guest memory holds of the record: the registers and constant buffer words the macro
    // writes from it get these. Only the reset record's shape is taken.
    const auto is_reset_shape = [](const std::array<u32, 5>& record) {
        return record[1] == 1 && record[2] == 0 && record[3] == 0 && record[4] == 0;
    };
    std::array<u32, 5> words{};
    memory_manager.ReadBlockUnsafe(address, words.data(), bytes);
    if (!is_reset_shape(words)) {
        ListDraw::Count(ListDraw::g_stats.refused_record);
        return false;
    }
    if (mode == 2) {
        // The old way, then the record as the GPU left it.
        if (FlushGpuWrittenCommands(address, bytes)) {
            std::array<u32, 5> fresh{};
            memory_manager.ReadBlockUnsafe(address, fresh.data(), bytes);
            ListDraw::Count(ListDraw::g_stats.checked);
            if (!is_reset_shape(fresh)) {
                ListDraw::Count(ListDraw::g_stats.mismatched);
                static u32 logged{};
                if (logged < 16) {
                    ++logged;
                    LOG_WARNING(HW_GPU, "List indexed draw check at {:#x}: record {:#x}", address,
                                fmt::join(fresh, " "));
                }
            }
        }
        return false;
    }
    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannels[dma_state.subchannel]);
    if (!maxwell3d->FrontTakeListIndexedDraw(system, split, dma_state.method, address, words)) {
        ListDraw::Count(ListDraw::g_stats.refused);
        return false;
    }
    ListDraw::Count(ListDraw::g_stats.taken);
    dma_state.method_count = 0;
    dma_state.is_last_call = true;
    return true;
}

bool DmaPusher::TakeListDraw(GPUVAddr address, u32 count) {
    namespace ListDraw = Tegra::Nx2ListDraw;
    if (ListDraw::Mode() == 0) {
        return false;
    }
    ListDraw::MaybeLog();
    auto& split = VideoCommon::GpuSplit::Get();
    // The two words are all the parameters of a macro call begun in the entry before, on one
    // mapped page.
    if (count != 2 || dma_state.method_count != 2 || command_resume_offset != 0 ||
        !split.Active() || !split.FrontMacros() || dma_state.method < MacroRegistersStart ||
        (dma_state.method & 1) != 0 || (address & 0xfff) > 0x1000 - 2 * sizeof(u32) ||
        subchannels[dma_state.subchannel] == nullptr ||
        subchannel_type[dma_state.subchannel] != Engines::EngineTypes::Maxwell3D ||
        !memory_manager.GpuToCpuAddress(address)) {
        return false;
    }
    auto* const maxwell3d = static_cast<Engines::Maxwell3D*>(subchannels[dma_state.subchannel]);
    const Tegra::Nx2ListDispatch::ListReader reader{
        address, Tegra::Nx2ListDispatch::NextKeepId(),
        [](void* self, GPUVAddr list, u64 keep_id, std::span<u32> words) {
            return static_cast<DmaPusher*>(self)->ReadListWords(list, keep_id, words);
        },
        this};
    if (!maxwell3d->FrontTakeListDraw(system, split, dma_state.method, address, reader)) {
        ListDraw::Count(ListDraw::g_stats.refused);
        return false;
    }
    ListDraw::Count(ListDraw::g_stats.taken);
    dma_state.method_count = 0;
    dma_state.is_last_call = true;
    return true;
}

bool DmaPusher::TakeListDispatch(GPUVAddr address, u32 count) {
    namespace ListDispatch = Tegra::Nx2ListDispatch;
    if (ListDispatch::Mode() == 0) {
        return false;
    }
    ListDispatch::MaybeLog();
    auto& split = VideoCommon::GpuSplit::Get();
    // The three words are all the parameters of a compute macro call begun in the entry before,
    // on one mapped page.
    if (count != 3 || dma_state.method_count != 3 || command_resume_offset != 0 ||
        !split.Active() || !split.FrontMacros() || dma_state.method < MacroRegistersStart ||
        (dma_state.method & 1) != 0 || (address & 0xfff) > 0x1000 - 3 * sizeof(u32) ||
        subchannels[dma_state.subchannel] == nullptr ||
        subchannel_type[dma_state.subchannel] != Engines::EngineTypes::KeplerCompute ||
        !memory_manager.GpuToCpuAddress(address)) {
        return false;
    }
    auto* const compute = static_cast<Engines::KeplerCompute*>(subchannels[dma_state.subchannel]);
    const ListDispatch::ListReader reader{
        address, ListDispatch::NextKeepId(),
        [](void* self, GPUVAddr list, u64 keep_id, std::span<u32> words) {
            return static_cast<DmaPusher*>(self)->ReadListWords(list, keep_id, words);
        },
        this};
    if (!compute->FrontRunsMacros() ||
        !compute->FrontTakeListDispatch(split, dma_state.method, address, reader)) {
        ListDispatch::Count(ListDispatch::g_stats.refused);
        return false;
    }
    ListDispatch::Count(ListDispatch::g_stats.taken);
    dma_state.method_count = 0;
    dma_state.is_last_call = true;
    return true;
}

bool DmaPusher::ReadListWords(GPUVAddr address, u64 keep_id, std::span<u32> words) {
    if (words.empty()) {
        return false;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    // The copy the back kept at the list's place in the stream: the words as the list had them,
    // whatever later work wrote there, and whether or not the list is still mapped.
    if (keep_id != 0 && rasterizer != nullptr) {
        bool kept = false;
        split.Run([&] { kept = rasterizer->Nx2ReadKeptListWords(keep_id, words); },
                  VideoCommon::DrainSite::ListFlush);
        if (kept) {
            return true;
        }
    }
    // No copy (the draw was not recorded): the list as it is now.
    if (!memory_manager.GpuToCpuAddress(address)) {
        return false;
    }
    // The work that writes the words is among what the front sent: the back runs it first.
    split.Drain(VideoCommon::DrainSite::ListFlush);
    FlushGpuWrittenCommands(address, words.size_bytes());
    memory_manager.ReadBlockUnsafe(address, words.data(), words.size_bytes());
    return true;
}

bool DmaPusher::FlushCachedCommands(GPUVAddr address, size_t size, bool live) {
    if (rasterizer == nullptr) {
        return false;
    }
    // The back registers images and reports as it runs: look once the work the GPU fetches this
    // list after (everything before the last host-level wait) has run.
    auto& split = VideoCommon::GpuSplit::Get();
    split.WaitForSync();
    bool cached = false;
    for (GPUVAddr chunk = address; chunk < address + size && !cached;) {
        const GPUVAddr chunk_end = (std::min)(address + size, (chunk & ~GPUVAddr{0xfff}) + 0x1000);
        const auto device = memory_manager.GpuToCpuAddress(chunk);
        cached = device && rasterizer->MayHoldImagesOrReports(*device, chunk_end - chunk);
        chunk = chunk_end;
    }
    if (!cached) {
        return false;
    }
    bool image_written = false;
    split.Run(
        [memory = &memory_manager, address, size, live, image_written = &image_written] {
            using VideoCommon::CacheType;
            *image_written = memory->IsMemoryDirty(address, size, CacheType::TextureCache);
            if (*image_written) {
                memory->FlushRegion(address, size, CacheType::All);
            } else if (live) {
                memory->FlushRegion(address, size, CacheType::TextureCache | CacheType::QueryCache);
            }
        },
        VideoCommon::DrainSite::SafeRead);
    static std::atomic<u64> flushes{};
    if (const u64 count = flushes.fetch_add(1, std::memory_order_relaxed); (count & 1023) == 0) {
        LOG_INFO(HW_GPU, "Safe command list reads on the split that waited for the back: {}",
                 count + 1);
    }
    return image_written;
}

bool DmaPusher::FlushGpuWrittenCommands(GPUVAddr address, size_t size) {
    if (!g_nx2_ampere.load(std::memory_order_relaxed) || size == 0) {
        return false;
    }
    if (!IsGpuWrittenCommands(address, size)) {
        return false;
    }
    // The caches belong to the split's back: it first runs what the front queued (the dispatch
    // that writes these words among it). The whole pages are flushed: their next lists read
    // guest memory until GPU work writes them again.
    const bool diag = Nx2CmdPageDiag::g_enabled;
    const auto diag_start =
        diag ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::vector<u32> diag_before;
    if (diag) {
        diag_before.resize(size / sizeof(u32));
        memory_manager.ReadBlockUnsafe(address, diag_before.data(), diag_before.size() * sizeof(u32));
    }
    VideoCommon::GpuSplit::Get().Drain(VideoCommon::DrainSite::ListFlush);
    const GPUVAddr first_page = address & ~GPUVAddr{0xfff};
    const GPUVAddr end_page = (address + size + 0xfff) & ~GPUVAddr{0xfff};
    const bool dirty = memory_manager.IsMemoryDirty(first_page, end_page - first_page,
                                                    VideoCommon::CacheType::BufferCache);
    if (rasterizer != nullptr) {
        std::vector<DAddr> pages;
        for (GPUVAddr page = first_page; page < end_page; page += 0x1000) {
            if (const auto device = memory_manager.GpuToCpuAddress(page)) {
                pages.push_back(*device);
            }
        }
        VideoCommon::GpuSplit::Get().Run(
            [rasterizer = rasterizer, pages = std::span<const DAddr>{pages}] {
                rasterizer->FlushGpuWrittenCommandListPages(pages);
            },
            VideoCommon::DrainSite::ListFlush);
    } else if (dirty) {
        VideoCommon::GpuSplit::Get().Run(
            [memory = &memory_manager, first_page, size = end_page - first_page] {
                memory->FlushRegion(first_page, size, VideoCommon::CacheType::BufferCache);
            },
            VideoCommon::DrainSite::ListFlush);
    }
    if (diag) {
        auto kind = Nx2CmdPageDiag::Kind::NoWrite;
        Nx2CmdPageDiag::PageView first_view;
        u64 first_device{};
        for (GPUVAddr page = first_page; page < end_page; page += 0x1000) {
            const auto device = memory_manager.GpuToCpuAddress(page);
            if (!device) {
                continue;
            }
            const u32 begin = static_cast<u32>((std::max)(address, page) - page);
            const u32 end = static_cast<u32>((std::min)(address + size, page + 0x1000) - page);
            const auto view = Nx2CmdPageDiag::TakePage(*device, begin, end);
            if (page == first_page) {
                first_view = view;
                first_device = *device;
            }
            kind = (std::max)(kind, view.kind);
        }
        std::vector<u32> after(diag_before.size());
        memory_manager.ReadBlockUnsafe(address, after.data(), after.size() * sizeof(u32));
        u64 changed{};
        for (size_t i = 0; i < after.size(); ++i) {
            changed += after[i] != diag_before[i] ? 1 : 0;
        }
        const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - diag_start)
                                            .count());
        Nx2CmdPageDiag::RecordSlow(kind, changed, dirty, ns, address, first_device,
                                   static_cast<u32>(address - first_page),
                                   static_cast<u32>((std::min)(address + size, first_page + 0x1000) -
                                                    first_page),
                                   first_view);
    }
    if (rasterizer != nullptr) {
        for (GPUVAddr page = first_page; page < end_page; page += 0x1000) {
            if (const auto device = memory_manager.GpuToCpuAddress(page);
                device && Tegra::Nx2IsCommandListPage(*device)) {
                rasterizer->NoteGpuWrittenCommandListSynced(*device);
            }
        }
    }
    return true;
}

void DmaPusher::ReportUnboundSubchannel() {
    // Methods sent to a subchannel with no engine (no SetObject yet) are dropped.
    static std::atomic<u32> reported{};
    if (reported.fetch_add(1) < 8) {
        LOG_WARNING(HW_GPU, "Dropping method {:#x} on unbound subchannel {}", dma_state.method,
                    dma_state.subchannel);
    }
}

void DmaPusher::CheckSubmitHash(const CommandListHeader& header, u64 submit_hash) {
    std::vector<u32> words(header.size);
    memory_manager.ReadBlockUnsafe(header.addr, words.data(), words.size() * sizeof(u32));
    static std::atomic<u64> checked{};
    static std::atomic<u64> changed{};
    ++checked;
    if (HashPushbufferWords(words) != submit_hash) {
        if (changed.fetch_add(1) < 16) {
            LOG_WARNING(HW_GPU, "pushbuffer entry {:#x}+{:#x} changed between submit and execution",
                        header.addr.Value(), header.size.Value());
        }
    }
    if ((checked % 20000) == 0) {
        LOG_WARNING(HW_GPU, "pushbuffer check: {} of {} entries changed after submit",
                    changed.load(), checked.load());
    }
}

void DmaPusher::RecordParsedEntry(const CommandListHeader& header,
                                  std::span<const CommandHeader> commands) {
    if (!record_parsed_entries) {
        return;
    }
    u64 hash = 0xcbf29ce484222325ULL;
    for (const CommandHeader& command : commands) {
        hash = (hash ^ command.argument) * 0x100000001b3ULL;
    }
    parsed_entries[parsed_entry_count++ % parsed_entries.size()] = {header.addr, static_cast<u32>(header.size), hash};
}

void DmaPusher::DumpCurrentEntry(const char* reason) {
    // Entries whose memory changed after they were parsed (the CPU rewrote them meanwhile).
    for (size_t i = 0; i < std::min(parsed_entry_count, parsed_entries.size()); ++i) {
        const auto& entry = parsed_entries[(parsed_entry_count - 1 - i) % parsed_entries.size()];
        std::vector<u32> words(entry.size);
        memory_manager.ReadBlockUnsafe(entry.address, words.data(), words.size() * sizeof(u32));
        u64 hash = 0xcbf29ce484222325ULL;
        for (const u32 word : words) {
            hash = (hash ^ word) * 0x100000001b3ULL;
        }
        LOG_WARNING(HW_GPU, "  parsed -{}: {:#x}+{:#x} {}", i, entry.address, entry.size,
                    hash == entry.hash ? "unchanged" : "CHANGED since parsed");
    }
    // EDEN_NX2_PB_DUMP=<file>: also write the whole command list (u64 address, u32 size and the
    // current words of every entry, then the current entry index) for offline replay.
    if (static const char* const path = std::getenv("EDEN_NX2_PB_DUMP");
        path != nullptr && !dma_pushbuffer.empty()) {
        if (std::FILE* file = std::fopen(path, "wb")) {
            const auto& lists = dma_pushbuffer.front().command_lists;
            const u64 current = dma_pushbuffer_subindex;
            const u64 count = lists.size();
            std::fwrite(&count, sizeof(count), 1, file);
            std::fwrite(&current, sizeof(current), 1, file);
            for (const CommandListHeader& header : lists) {
                const u64 address = header.addr;
                const u32 size = static_cast<u32>(header.size);
                std::vector<u32> words(size);
                memory_manager.ReadBlockUnsafe(address, words.data(), words.size() * sizeof(u32));
                std::fwrite(&address, sizeof(address), 1, file);
                std::fwrite(&size, sizeof(size), 1, file);
                std::fwrite(words.data(), sizeof(u32), words.size(), file);
            }
            std::fclose(file);
        }
    }
    LOG_WARNING(HW_GPU, "pushbuffer dump ({}): method={:#x} sub={} count={} non_inc={} get={:#x}",
                reason, dma_state.method, dma_state.subchannel, dma_state.method_count,
                dma_state.non_incrementing, dma_state.dma_get);
    if (dma_pushbuffer.empty()) {
        return;
    }
    const auto& lists = dma_pushbuffer.front().command_lists;
    const size_t first = dma_pushbuffer_subindex >= 2 ? dma_pushbuffer_subindex - 2 : 0;
    for (size_t i = first; i <= dma_pushbuffer_subindex && i < lists.size(); ++i) {
        const CommandListHeader& header = lists[i];
        LOG_WARNING(HW_GPU, "  entry {} of {}: addr={:#x} size={:#x}", i, lists.size(),
                    header.addr.Value(), header.size.Value());
        for (u64 word = 0; word < std::min<u64>(header.size, 0x80); word += 8) {
            std::string gpu_line;
            std::string cpu_line;
            for (u64 j = word; j < std::min<u64>(header.size, word + 8); ++j) {
                const GPUVAddr address = header.addr + j * sizeof(u32);
                const u32 gpu_value = memory_manager.Read<u32>(address);
                const u32 cpu_value = system.ApplicationMemory().Read32(address);
                gpu_line += fmt::format(" {:08x}", gpu_value);
                cpu_line += gpu_value == cpu_value ? std::string(" ........")
                                                   : fmt::format(" {:08x}", cpu_value);
            }
            LOG_WARNING(HW_GPU, "    +{:03x}:{}", word * 4, gpu_line);
            LOG_WARNING(HW_GPU, "    cpu :{}", cpu_line);
        }
    }
}

void DmaPusher::BindRasterizer(VideoCore::RasterizerInterface* rasterizer_) {
    rasterizer = rasterizer_;
}

} // namespace Tegra
