// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <cstdlib>

#include "common/assert.h"
#include "common/logging.h"
#include "common/settings.h"
#include "core/core.h"
#include <optional>

#include "video_core/nx2_profile.h"
#include "video_core/control/channel_state.h"
#include "video_core/dma_pusher.h"
#include "video_core/engines/fermi_2d.h"
#include "video_core/engines/kepler_compute.h"
#include "video_core/engines/kepler_memory.h"
#include "video_core/engines/maxwell_3d.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/engines/puller.h"
#include "video_core/gpu.h"
#include "video_core/fence_forced_wait.h"
#include "video_core/gpu_split.h"
#include "video_core/memory_manager.h"
#include "video_core/nx2.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/rasterizer_interface.h"

namespace Tegra::Engines {

namespace {

constexpr u32 Gf100BindClassMask = 0xffff;
constexpr u32 Gf100BindValidMask =  0x1f0000 | Gf100BindClassMask;

// Reads a semaphore word as a GPU acquire sees it, flushing a GPU-written copy out of the buffer
// cache first. A mirrored release the guest memory does not hold counts (Nx2MirrorShadow).
u32 ReadSemaphoreWord(DmaPusher& dma_pusher, GPUVAddr address) {
    const auto device = dma_pusher.memory_manager.GpuToCpuAddress(address);
    if (device && dma_pusher.rasterizer->MustFlushRegion(*device, sizeof(u32),
                                                         VideoCommon::CacheType::BufferCache)) {
        VideoCommon::GpuSplit::Get().Run(
            [rasterizer = dma_pusher.rasterizer, device = *device] {
                rasterizer->FlushRegion(device, sizeof(u32), VideoCommon::CacheType::BufferCache);
            },
            VideoCommon::DrainSite::SemaphoreFlush);
    }
    const u32 guest = dma_pusher.memory_manager.Read<u32>(address);
    if (!device) {
        return guest;
    }
    return Nx2MirrorShadow::Get().Read(*device, guest).value_or(guest);
}

// The word as a GPU acquire sees it, without a flush: guest memory, unless a mirrored release
// went to the shadow (#979's Nx2MirrorShadow, words that also get direct releases).
u32 ReadAcquireWord(DmaPusher& dma_pusher, GPUVAddr address) {
    const u32 guest = dma_pusher.memory_manager.Read<u32>(address);
    if (!Nx2MirrorShadow::Get().HasWords()) {
        return guest;
    }
    const auto device = dma_pusher.memory_manager.GpuToCpuAddress(address);
    return device ? Nx2MirrorShadow::Get().Read(*device, guest).value_or(guest) : guest;
}

// With the GPU thread split (gpu_split.h) the rasterizer belongs to the back thread: work that
// only feeds it runs there in order; reads of what it wrote first wait for it (DrainBack).
template <typename Func>
void OnBack(const Func& func) {
    if (auto& split = VideoCommon::GpuSplit::Get(); split.Active()) {
        split.Defer(func);
    } else {
        VideoCommon::Nx2FastDraw::BreakUnsplit(VideoCommon::Nx2FastDraw::Reason::Call);
        func();
    }
}

void DrainBack() {
    VideoCommon::GpuSplit::Get().Drain(VideoCommon::DrainSite::Acquire);
}

// A semaphore release just queued for the back: the payload, and the time stamp unless it is a
// one-word release (IsAFence without HasTimeout), for the narrow drains.
void NoteRelease(DmaPusher& dma_pusher, GPUVAddr address, u32 payload, bool one_word) {
    auto& split = VideoCommon::GpuSplit::Get();
    split.NoteWrite(&dma_pusher.memory_manager, address, one_word ? 4 : 16, true);
    split.NoteRelease(&dma_pusher.memory_manager, address, payload);
}

// EDEN_NX2_SEM_PREDICT: met by a release still queued for the back (GpuSplit::NoteRelease). The
// work after the acquire is queued behind the release, as the hardware would run it once the
// release lands, and command list reads wait for the work before the release (NoteSyncAt).
// `matches` checks a release's value; `at_least` a max release's (EDEN_NX2_QMD_PREDICT), after
// which the word holds at least that value.
template <typename Matches, typename AtLeast>
bool PredictedMet(DmaPusher& dma_pusher, GPUVAddr address, const Matches& matches,
                  const AtLeast& at_least) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (!split.Active() || !split.SemaphorePredict() || VideoCommon::GpuSplit::NarrowVerify()) {
        return false;
    }
    const std::optional<VideoCommon::SemaphorePrediction> predicted =
        split.PredictedRelease(&dma_pusher.memory_manager, address);
    if (!predicted ||
        !(predicted->at_least ? at_least(predicted->value) : matches(predicted->value))) {
        return false;
    }
    split.NoteSyncAt(predicted->position, VideoCommon::UnboundedCause::PredictedSync);
    return true;
}

// Narrow drains (GpuSplit::NarrowDrains): the semaphore word once the queued work that may write
// it ran, not all of it. Nothing where only a full drain tells (GPU-written pages, where the
// buffer cache may hold a newer word): the caller drains and reads it with ReadSemaphoreWord.
std::optional<u32> NarrowSemaphoreRead(DmaPusher& dma_pusher, GPUVAddr address) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (!split.Active() || !split.NarrowDrains()) {
        return std::nullopt;
    }
    // Acquire base: QMD releases are written by dispatches (EDEN_NX2_NARROW_COMPUTE keeps those
    // out of the read position). With EDEN_NX2_QMD_PREDICT the front records them as writes
    // instead, and launches only count where a grid ran without EDEN_NX2_ACQUIRE_POLL.
    split.WaitForWritesTo(&dma_pusher.memory_manager, address, sizeof(u32),
                          VideoCommon::DrainSite::NarrowAcquire,
                          VideoCommon::NarrowBase::Acquire);
    if (dma_pusher.memory_manager.Nx2ReadNeedsDrain(address, sizeof(u32))) {
        return std::nullopt;
    }
    return ReadAcquireWord(dma_pusher, address);
}

// EDEN_NX2_ACQUIRE_POLL: the semaphore word from guest memory once the recorded writes over it
// ran. A hardware acquire doesn't wait for earlier dispatches either, and a word that doesn't meet
// the acquire yet is polled again (CanResumeAcquire) until the CPU or the back writes it, so no
// other queued work is waited for. Nothing where the buffer cache may hold a newer word
// (GPU-written pages): the caller drains and reads it with ReadSemaphoreWord.
std::optional<u32> PollSemaphoreRead(DmaPusher& dma_pusher, GPUVAddr address) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (!split.Active() || !split.AcquirePoll() || VideoCommon::GpuSplit::NarrowVerify()) {
        return std::nullopt;
    }
    split.WaitForWritesTo(&dma_pusher.memory_manager, address, sizeof(u32),
                          VideoCommon::DrainSite::NarrowAcquire,
                          VideoCommon::NarrowBase::Recorded);
    if (dma_pusher.memory_manager.Nx2ReadNeedsDrain(address, sizeof(u32))) {
        return std::nullopt;
    }
    return ReadAcquireWord(dma_pusher, address);
}

// A met acquire on a word the GPU releases orders the command list reads after it behind the
// work before the release (NoteSyncDone: it ran, the word is in guest memory); one only the CPU
// writes doesn't (GpuSplit::AcquireSyncs).
void NoteAcquireSync(GPUVAddr address) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (split.AcquireSyncs(address)) {
        split.NoteSyncDone(VideoCommon::UnboundedCause::AcquireSync);
    }
}

// The fence manager records into the scheduler and downloads the CPU's writes over GPU data:
// the back's state, which a drained back still uses from its idle hook (it submits).
void ReleaseFences(DmaPusher& dma_pusher,
                   VideoCore::ForcedWait::Site site = VideoCore::ForcedWait::Site::Unknown) {
    VideoCommon::GpuSplit::Get().Run(
        [rasterizer = dma_pusher.rasterizer, site] {
            const VideoCore::ForcedWait::SiteScope site_scope{site};
            rasterizer->ReleaseFences();
        },
        VideoCommon::DrainSite::FenceRelease);
}

// A forced fence wait queued on the back, tagged with its caller (fence_forced_wait.h).
auto TaggedRelease(VideoCore::RasterizerInterface* rasterizer, VideoCore::ForcedWait::Site site) {
    return [rasterizer, site] {
        const VideoCore::ForcedWait::SiteScope site_scope{site};
        rasterizer->ReleaseFences();
    };
}

// How an acquire was decided without a drain (#717's checks), for EDEN_NX2_ACQUIRE_VERIFY.
enum class AcquireCheck {
    Met,         ///< By the word in memory (the polled or the narrowed read)
    MetByQueued, ///< By a release sent to the word that the back has not run yet (PredictedMet)
    NotMet,      ///< A poll that keeps waiting without a drain (the 1 ms valve)
};

// EDEN_NX2_ACQUIRE_VERIFY=1 (from #949): drains anyway and counts where the word after the drain
// disagrees with what was decided without one.
void VerifyWithoutDrain(DmaPusher& dma_pusher, const Puller::PendingAcquire& acquire,
                        AcquireCheck decided) {
    if (!VideoCommon::g_acquire_verify) {
        return;
    }
    DrainBack();
    const u32 word = ReadSemaphoreWord(dma_pusher, acquire.address);
    auto& stats = VideoCommon::g_acquire_stats;
    VideoCommon::Count(stats.verified);
    if (acquire.Matches(word)) {
        if (decided == AcquireCheck::NotMet) {
            VideoCommon::Count(stats.late);
        }
        return;
    }
    if (decided == AcquireCheck::MetByQueued) {
        // A fence-flagged release writes memory once the host GPU passed it.
        VideoCommon::Count(stats.unlanded);
        return;
    }
    if (decided != AcquireCheck::Met) {
        return;
    }
    if (!acquire.WaitsToReach()) {
        // An equal or mask acquire met when it was read: a later queued release may have moved
        // the word on since (it doesn't only advance).
        VideoCommon::Count(stats.moved);
        return;
    }
    VideoCommon::Count(stats.mismatches);
    if (static std::atomic<u32> logged{}; logged.fetch_add(1) < 16) {
        LOG_WARNING(HW_GPU,
                    "Acquire verify: channel {} passed semaphore {:#x} (>= {:#x}) without a "
                    "drain, the word is {:#x} after it",
                    dma_pusher.channel_state.bind_id, acquire.address, acquire.value, word);
    }
}

// [bazzite acq] EDEN_NX2_ACQ_UNMET_DEFER=1: an equal or mask acquire whose word, read without a drain once the
// recorded writes over it ran (EDEN_NX2_ACQUIRE_POLL), doesn't meet it, and with no release to it
// the front knows of (EDEN_NX2_SEM_PREDICT), suspends without the narrowed read (it waits for
// every dispatch sent) and the full drain, and its fence release is queued to the back instead of
// waited for. Bananza: ~2,000 such acquires per 10 s, all equal, none met right after the drain.
// The suspended channel's polls see the word (and drain once per 1 ms) as before. In-session
// A/B: EDEN_NX2_ACQ_AB_MS=<ms> turns it on in odd periods of the steady clock
// ((steady_ns / 1e6 / ms) % 2 == 1), off in even ones (EDEN_NX2_PRESENT_LOG times are that clock).
bool AcqUnmetDefer() {
    static const bool on = [] {
        const char* value = std::getenv("EDEN_NX2_ACQ_UNMET_DEFER");
        return value != nullptr && value[0] == '1';
    }();
    static const s64 ab_ms = [] {
        const char* value = std::getenv("EDEN_NX2_ACQ_AB_MS");
        const s64 ms = value != nullptr ? std::strtoll(value, nullptr, 10) : 0;
        if (ms > 0) {
            LOG_INFO(HW_GPU, "EDEN_NX2_ACQ_AB_MS={}: unmet defer on in odd periods of the steady "
                             "clock, off in even ones", ms);
        }
        return ms;
    }();
    if (ab_ms > 0) {
        const s64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
        return (now_ms / ab_ms) % 2 == 1;
    }
    return on;
}

// The front's time in an acquire's waits (narrowed read, drain, fence release), by phase.
struct AcqWaitScope {
    explicit AcqWaitScope(bool defer_) : defer{defer_} {
        if (VideoCommon::g_acquire_counting) {
            begin = std::chrono::steady_clock::now();
            VideoCommon::Count(VideoCommon::g_acquire_stats.acq_checks[defer ? 1 : 0]);
        }
    }
    ~AcqWaitScope() {
        if (VideoCommon::g_acquire_counting) {
            VideoCommon::Count(
                VideoCommon::g_acquire_stats.acq_wait_ns[defer ? 1 : 0],
                static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - begin)
                                     .count()));
        }
    }
    bool defer;
    std::chrono::steady_clock::time_point begin{};
};

// Whether an acquire not met by `polled` (read without a drain) skips the narrowed read and the
// drain: the switch, and no release to the word the front knows of.
bool SkipUnmetDrain(DmaPusher& dma_pusher, const Puller::PendingAcquire& acquire, bool polled,
                    bool defer) {
    // Not greater-or-equal ones: the narrowed read meets those where a dispatch's release is
    // still queued (Bananza: ~35 per 10 s on one word, which a skip left to the next poll).
    if (!defer || !polled || acquire.WaitsToReach() || VideoCommon::GpuSplit::NarrowVerify()) {
        return false;
    }
    const GPUVAddr address = acquire.address;
    auto& split = VideoCommon::GpuSplit::Get();
    return split.Active() && split.NarrowDrains() &&
           !(split.SemaphorePredict() &&
             split.PredictedRelease(&dma_pusher.memory_manager, address));
}

// EDEN_NX2_ACQUIRE_VERIFY with a skipped drain: drains anyway and counts where the word met it.
void VerifySkip(DmaPusher& dma_pusher, const Puller::PendingAcquire& acquire) {
    if (!VideoCommon::g_acquire_verify) {
        return;
    }
    DrainBack();
    const u32 word = ReadSemaphoreWord(dma_pusher, acquire.address);
    auto& stats = VideoCommon::g_acquire_stats;
    VideoCommon::Count(stats.skip_verified);
    if (acquire.Matches(word)) {
        VideoCommon::Count(stats.skip_would_meet);
        if (static std::atomic<u32> logged{}; logged.fetch_add(1) < 16) {
            LOG_WARNING(HW_GPU,
                        "Acquire unmet defer verify: channel {} skipped the drain for semaphore "
                        "{:#x} (op {}, {:#x}); the word is {:#x} after one",
                        dma_pusher.channel_state.bind_id, acquire.address, acquire.operation,
                        acquire.value, word);
        }
    }
}

// [bazzite acq] With the acquire counters on: why an acquire drains the split (see AcquireStats),
// and when; CountAcquireDrainEnd adds the drain's time and whether the word met it after.
std::chrono::steady_clock::time_point CountAcquireDrain(DmaPusher& dma_pusher,
                                                        const Puller::PendingAcquire& acquire,
                                                        bool overdue) {
    if (!VideoCommon::g_acquire_counting) {
        return {};
    }
    auto& stats = VideoCommon::g_acquire_stats;
    if (overdue) {
        VideoCommon::Count(stats.drain_overdue);
    } else if (dma_pusher.memory_manager.Nx2ReadNeedsDrain(acquire.address, sizeof(u32))) {
        VideoCommon::Count(stats.drain_needs_drain);
    } else if (VideoCommon::GpuSplit::Get().Active() &&
               VideoCommon::GpuSplit::Get().NarrowDrains()) {
        // Read without a drain (narrowed or polled) and not met.
        VideoCommon::Count(stats.drain_unmet);
    } else {
        VideoCommon::Count(stats.drain_other);
    }
    // Puller::GpuSemaphoreOperation (private): 1 equal, 4 greater-or-equal, 8 mask.
    VideoCommon::Count(stats.drain_by_op[acquire.operation == 1 ? 0 : acquire.operation == 4 ? 1 : 2]);
    auto& split = VideoCommon::GpuSplit::Get();
    if (split.Active() && split.SemaphorePredict() &&
        split.PredictedRelease(&dma_pusher.memory_manager, acquire.address)) {
        VideoCommon::Count(stats.drain_predicted);
    }
    return std::chrono::steady_clock::now();
}

void CountAcquireDrainEnd(std::chrono::steady_clock::time_point begin, bool met) {
    if (!VideoCommon::g_acquire_counting) {
        return;
    }
    auto& stats = VideoCommon::g_acquire_stats;
    VideoCommon::Count(stats.drain_ns,
                       static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now() - begin)
                                            .count()));
    if (met) {
        VideoCommon::Count(stats.drain_met_after);
    }
}

} // Anonymous namespace

Puller::~Puller() {
    Nx2SemaphoreWaiters::Get().Remove(this);
}

bool Puller::PendingAcquire::Matches(u32 current) const {
    switch (static_cast<GpuSemaphoreOperation>(operation)) {
    case GpuSemaphoreOperation::AcquireEqual:
        return current == value;
    case GpuSemaphoreOperation::AcquireGequal:
        return current >= value;
    case GpuSemaphoreOperation::AcquireMask:
        return (current & value) != 0;
    default:
        return true;
    }
}

bool Puller::PendingAcquire::WaitsToReach() const {
    return static_cast<GpuSemaphoreOperation>(operation) == GpuSemaphoreOperation::AcquireGequal;
}

bool Puller::CanResumeAcquire(DmaPusher& dma_pusher) {
    if (!pending_acquire) {
        return true;
    }
    auto& stats = VideoCommon::g_acquire_stats;
    if (PredictedMet(
            dma_pusher, pending_acquire->address,
            [this](u32 value) { return pending_acquire->Matches(value); },
            [this](u32 lower) {
                return pending_acquire->operation ==
                           static_cast<u32>(GpuSemaphoreOperation::AcquireGequal) &&
                       lower >= pending_acquire->value;
            })) {
        VideoCommon::Count(stats.passed);
        VideoCommon::Count(stats.by_queued);
        VerifyWithoutDrain(dma_pusher, *pending_acquire, AcquireCheck::MetByQueued);
        return true;
    }
    // Once, after 2 s without the value, the drained read below (it reports the wait).
    const bool overdue =
        !pending_acquire->reported &&
        std::chrono::steady_clock::now() - pending_acquire->since >= std::chrono::seconds{2};
    const std::optional<u32> polled =
        overdue ? std::optional<u32>{} : PollSemaphoreRead(dma_pusher, pending_acquire->address);
    if (polled) {
        const bool matches = pending_acquire->Matches(*polled);
        if (matches || Nx2SemaphoreWaiters::Get().Latched(this)) {
            NoteAcquireSync(pending_acquire->address);
            if (matches) {
                VideoCommon::Count(stats.passed);
                VideoCommon::Count(stats.by_poll);
                VerifyWithoutDrain(dma_pusher, *pending_acquire, AcquireCheck::Met);
            } else {
                VideoCommon::Count(stats.latched);
            }
            return true;
        }
    }
    const bool defer = AcqUnmetDefer();
    const AcqWaitScope wait_scope{defer};
    const bool skip = !overdue && SkipUnmetDrain(dma_pusher, *pending_acquire,
                                                  polled.has_value(), defer);
    // Not met in guest memory: the release may still be queued for the back (one the front
    // doesn't record, such as a QMD release or a report). Check it as below rather than wait for
    // the next poll: suspended channels are polled with yields and 1 ms sleeps, and that latency
    // (hundreds of acquires a second) took OoT from 39 to 20 FPS. With the back caught up the
    // drain returns at once, so an acquire the CPU releases costs no wait on the back.
    // Met without waiting for all queued work: the work after it is queued behind the work
    // before it, and command list reads wait for that work (NoteSync).
    std::optional<u32> narrowed =
        skip ? std::nullopt : NarrowSemaphoreRead(dma_pusher, pending_acquire->address);
    const bool read_without_drain = polled.has_value() && (skip || narrowed.has_value());
    if (skip) {
        VideoCommon::Count(stats.skip_polls);
    }
    if (narrowed && pending_acquire->Matches(*narrowed)) {
        if (!VideoCommon::GpuSplit::NarrowVerify()) {
            VideoCommon::GpuSplit::Get().NoteSyncDone(VideoCommon::UnboundedCause::AcquireSync);
            VideoCommon::Count(stats.passed);
            VideoCommon::Count(stats.by_narrow);
            VerifyWithoutDrain(dma_pusher, *pending_acquire, AcquireCheck::Met);
            return true;
        }
    } else {
        narrowed.reset();
    }
    // #949's valve (PantACRO4life's b837e742c4): the word in guest memory doesn't meet it, after
    // the recorded writes over it and the work that may write it ran. Only a release the front
    // doesn't record could still meet it, and the polls of a suspended channel read the word again
    // every 50 us. Hundreds of these full drains a second never met an acquire (gpuback-sync.md),
    // so a waiting acquire drains at most once per 1 ms: work only a drain finishes (the back's
    // idle hook submits what the host GPU writes) still lands. Not where only a drained read
    // tells (GPU-written words), not for the overdue report, not with EDEN_NX2_NARROW_VERIFY.
    if (read_without_drain && !VideoCommon::GpuSplit::NarrowVerify()) {
        const auto now = std::chrono::steady_clock::now();
        if (now - pending_acquire->last_drain < std::chrono::milliseconds{1}) {
            VideoCommon::Count(stats.polls);
            VerifyWithoutDrain(dma_pusher, *pending_acquire, AcquireCheck::NotMet);
            return false;
        }
        pending_acquire->last_drain = now;
        VideoCommon::Count(stats.valve_drains);
    }
    VideoCommon::Count(stats.drained);
    const auto drain_begin = CountAcquireDrain(dma_pusher, *pending_acquire, overdue);
    // The release may still be queued for the split GPU thread's back half (and the caches
    // ReadSemaphoreWord asks are its state).
    DrainBack();
    const u32 current = ReadSemaphoreWord(dma_pusher, pending_acquire->address);
    CountAcquireDrainEnd(drain_begin, pending_acquire->Matches(current));
    if (narrowed) {
        VideoCommon::GpuSplit::ReportNarrowCheck(VideoCommon::DrainSite::NarrowAcquire,
                                                 *narrowed != current ? 1U : 0U, 0,
                                                 pending_acquire->address);
    }
    if (Nx2SemaphoreWaiters::Get().Latched(this)) {
        if (static std::atomic<u32> rescued{};
            !pending_acquire->Matches(current) && rescued.fetch_add(1) < 64) {
            LOG_INFO(HW_GPU, "Channel {} met semaphore {:#x} value {:#x} at its release (now {:#x})",
                     dma_pusher.channel_state.bind_id, pending_acquire->address,
                     pending_acquire->value, current);
        }
        return true;
    }
    if (pending_acquire->Matches(current)) {
        return true;
    }
    // With delayed fence operations (Balanced or Accurate fences, accurate GPU), a release
    // queued after the acquire released the fences waits in the caches for the next fence. With
    // every channel waiting none comes: release them again now and then while waiting.
    const bool delayed = Settings::IsGPUFenceBehaviorDefault()
                             ? Settings::IsGPULevelHigh()
                             : Settings::IsGPUFenceBehaviorBalanced() ||
                                   Settings::IsGPUFenceBehaviorAccurate();
    if (const auto now = std::chrono::steady_clock::now();
        delayed && now - pending_acquire->last_fences >= std::chrono::milliseconds{1}) {
        pending_acquire->last_fences = now;
        ReleaseFences(dma_pusher, VideoCore::ForcedWait::Site::ResumeAcquire);
        if (Nx2SemaphoreWaiters::Get().Latched(this) ||
            pending_acquire->Matches(ReadSemaphoreWord(dma_pusher, pending_acquire->address))) {
            return true;
        }
    }
    if (!pending_acquire->reported &&
        std::chrono::steady_clock::now() - pending_acquire->since > std::chrono::seconds{2}) {
        pending_acquire->reported = true;
        const auto device = dma_pusher.memory_manager.GpuToCpuAddress(pending_acquire->address);
        LOG_WARNING(HW_GPU, "Channel {} waits on semaphore {:#x} (op {}, {:#x}, now {:#x}) for 2 s; "
                    "device {:#x}, buffer cache holds GPU data: {}, words {:08x} {:08x} {:08x} {:08x}",
                    dma_pusher.channel_state.bind_id, pending_acquire->address,
                    pending_acquire->operation, pending_acquire->value, current, device.value_or(0),
                    device && dma_pusher.rasterizer->MustFlushRegion(*device, 16, VideoCommon::CacheType::All),
                    dma_pusher.memory_manager.Read<u32>(pending_acquire->address & ~GPUVAddr{0xf}),
                    dma_pusher.memory_manager.Read<u32>((pending_acquire->address & ~GPUVAddr{0xf}) + 4),
                    dma_pusher.memory_manager.Read<u32>((pending_acquire->address & ~GPUVAddr{0xf}) + 8),
                    dma_pusher.memory_manager.Read<u32>((pending_acquire->address & ~GPUVAddr{0xf}) + 12));
    }
    return false;
}

bool Puller::ResumeAcquire(DmaPusher& dma_pusher) {
    if (!CanResumeAcquire(dma_pusher)) {
        return false;
    }
    // Only a resume from a suspension counts: DmaPusher::Step calls this before every entry, and
    // counting those made the count odd ("suspended") at random, so submit-time snapshots were
    // thrown away for about half of all entries (CommandList::snapshot_suspensions).
    if (pending_acquire) {
        pending_acquire.reset();
        dma_pusher.suspensions.fetch_add(1, std::memory_order_release);
        Nx2SemaphoreWaiters::Get().Remove(this);
    }
    return true;
}

void Puller::ProcessBindMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    LOG_DEBUG(HW_GPU, "Binding subchannel {} to engine {:#x}", method_call.subchannel, method_call.argument);
    u32 engine = method_call.argument;
    if ((engine & ~Gf100BindClassMask) != 0 && (engine & ~Gf100BindValidMask) == 0) {
        engine &= Gf100BindClassMask;
    }
    // Switch 2 binds Ampere classes; run them on the Maxwell engines (same method layout for
    // most state). Class 0 unbinds the subchannel.
    switch (engine & 0xFFFF) {
    case 0xC797: // AMPERE_B
        engine = static_cast<u32>(EngineID::MAXWELL_B);
        break;
    case 0xC7C0: // AMPERE_COMPUTE_B
        engine = static_cast<u32>(EngineID::KEPLER_COMPUTE_B);
        break;
    case 0xC7B5: // AMPERE_DMA_COPY_B
        engine = static_cast<u32>(EngineID::MAXWELL_DMA_COPY_A);
        break;
    case 0x0:
        if (g_nx2_ampere) {
            LOG_DEBUG(HW_GPU, "Switch 2 unbinds subchannel {}", method_call.subchannel);
            return;
        }
        break;
    default:
        break;
    }

    const auto engine_id = static_cast<EngineID>(engine);
    bound_engines[method_call.subchannel] = engine_id;
    switch (engine_id) {
    case EngineID::FERMI_TWOD_A:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->fermi_2d, method_call.subchannel, EngineTypes::Fermi2D);
        break;
    case EngineID::MAXWELL_B:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->maxwell_3d, method_call.subchannel, EngineTypes::Maxwell3D);
        break;
    case EngineID::KEPLER_COMPUTE_B:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->kepler_compute, method_call.subchannel, EngineTypes::KeplerCompute);
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->maxwell_dma, method_call.subchannel, EngineTypes::MaxwellDMA);
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->kepler_memory, method_call.subchannel, EngineTypes::KeplerMemory);
        break;
    case EngineID::NV01_TIMER:
        dma_pusher.BindSubchannel(&dma_pusher.channel_state.payload->nv01_timer, method_call.subchannel, EngineTypes::Nv01Timer);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine {:04X}", engine_id);
        break;
    }
}

void Puller::ProcessFenceActionMethod(DmaPusher& dma_pusher) {
    switch (regs.fence_action.op) {
    case Puller::FenceOperation::Acquire:
        // UNIMPLEMENTED_MSG("Channel Scheduling pending.");
        // WaitFence(regs.fence_action.syncpoint_id, regs.fence_value);
        OnBack(TaggedRelease(dma_pusher.rasterizer, VideoCore::ForcedWait::Site::SyncpointAcquire));
        VideoCommon::GpuSplit::Get().NoteSync(VideoCommon::UnboundedCause::SyncpointAcquire);
        // A forced release writes what the fences before it hold.
        VideoCommon::GpuSplit::Get().NoteUnboundedWrite(
            false, VideoCommon::UnboundedCause::SyncpointAcquire);
        VideoCommon::Nx2FastDraw::NoteSync();
        break;
    case Puller::FenceOperation::Increment:
        OnBack([rasterizer = dma_pusher.rasterizer, id = static_cast<u32>(regs.fence_action.syncpoint_id.Value())] {
            rasterizer->SignalSyncPoint(id);
        });
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented operation {}", regs.fence_action.op.Value());
        break;
    }
}


void Puller::ProcessSemaphoreTriggerMethod(DmaPusher& dma_pusher) {
    const auto semaphoreOperationMask = 0xF;
    const auto op = GpuSemaphoreOperation(regs.semaphore_trigger & semaphoreOperationMask);
    // EDEN_NX2_SEM_WATCH=<gpu address>: log every release/acquire on the 16 bytes there.
    static const GPUVAddr watch = [] {
        const char* value = std::getenv("EDEN_NX2_SEM_WATCH");
        return value ? GPUVAddr{std::strtoull(value, nullptr, 16)} : GPUVAddr{};
    }();
    if (watch != 0 && (regs.semaphore_address.SemaphoreAddress() & ~GPUVAddr{0xf}) == watch) {
        LOG_INFO(HW_GPU, "Semaphore watch: channel {} as {} device {:#x} op {} {:#x} value {:#x} (now {:#x})",
                 dma_pusher.channel_state.bind_id, dma_pusher.memory_manager.GetID(),
                 dma_pusher.memory_manager.GpuToCpuAddress(regs.semaphore_address.SemaphoreAddress()).value_or(0),
                 static_cast<u32>(op),
                 regs.semaphore_address.SemaphoreAddress(), regs.semaphore_sequence,
                 dma_pusher.memory_manager.Read<u32>(regs.semaphore_address.SemaphoreAddress()));
    }
    if (op == GpuSemaphoreOperation::WriteLong) {
        const GPUVAddr sequence_address{regs.semaphore_address.SemaphoreAddress()};
        const u32 payload = regs.semaphore_sequence;
        // RELEASE_SIZE (bit 24) set means a 4-byte release without the timestamp; writing 16
        // bytes there clobbers the words next to it (Switch 2 packs semaphores tightly).
        const auto properties = g_nx2_ampere && (regs.semaphore_trigger & (1U << 24)) != 0
                                    ? VideoCommon::QueryPropertiesFlags::IsAFence
                                    : VideoCommon::QueryPropertiesFlags::HasTimeout;
        const GPUVAddr mirror = g_nx2_ampere ? Nx2SemaphoreMirror(sequence_address) : 0;
        if (mirror != 0) {
            LOG_DEBUG(HW_GPU, "Switch 2 semaphore {:#x}={:#x} mirrored to {:#x}", sequence_address, payload, mirror);
        }
        OnBack([rasterizer = dma_pusher.rasterizer, sequence_address, mirror, properties, payload] {
            rasterizer->Query(sequence_address, VideoCommon::QueryType::Payload, properties, payload, 0);
            if (mirror != 0) {
                rasterizer->Query(mirror, VideoCommon::QueryType::Payload,
                                  properties | VideoCommon::QueryPropertiesFlags::Nx2Mirror, payload, 0);
            }
        });
        NoteRelease(dma_pusher, sequence_address, payload,
                    properties == VideoCommon::QueryPropertiesFlags::IsAFence);
        if (mirror != 0) {
            // #717: the mirrored release is a queued release of its own, so acquires on the
            // first-page word are predicted (PredictedMet) and the polled read waits for it.
            // Whether it lands in guest memory or in the shadow is decided on the back; both
            // show GPU acquires this value.
            NoteRelease(dma_pusher, mirror, payload,
                        properties == VideoCommon::QueryPropertiesFlags::IsAFence);
        }
    } else if (g_nx2_ampere) {
        // Switch 2 waits on semaphores the CPU (or another channel) releases, e.g. once it has
        // written the commands this channel runs next: suspend the channel until the value is
        // met instead of reading ahead (approach from changes.patch).
        // Without the split the draws before it already ran: this ends their uniform keeps. On the
        // split's back they may run after it, so the paths below note it again once the acquire is
        // met, or send the fences (a deferred call) before it waits.
        VideoCommon::Nx2FastDraw::NoteSync();
        PendingAcquire acquire{
            .address = regs.semaphore_address.SemaphoreAddress(),
            .value = regs.semaphore_sequence,
            .operation = static_cast<u32>(op),
            .since = std::chrono::steady_clock::now(),
            .last_fences = std::chrono::steady_clock::now(),
            .last_drain = std::chrono::steady_clock::now(),
            .reported = false,
        };
        if (op != GpuSemaphoreOperation::AcquireEqual && op != GpuSemaphoreOperation::AcquireGequal &&
            op != GpuSemaphoreOperation::AcquireMask) {
            LOG_ERROR(HW_GPU, "Invalid semaphore operation {}", static_cast<u32>(op));
            return;
        }
        VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::AcquireChecks, 1);
        // Already met: as in CanResumeAcquire.
        auto& stats = VideoCommon::g_acquire_stats;
        if (PredictedMet(
                dma_pusher, acquire.address, [&acquire](u32 value) { return acquire.Matches(value); },
                [&acquire](u32 lower) {
                    return acquire.operation ==
                               static_cast<u32>(GpuSemaphoreOperation::AcquireGequal) &&
                           lower >= acquire.value;
                })) {
            VideoCommon::Count(stats.passed);
            VideoCommon::Count(stats.by_queued);
            VerifyWithoutDrain(dma_pusher, acquire, AcquireCheck::MetByQueued);
            return;
        }
        const std::optional<u32> polled = PollSemaphoreRead(dma_pusher, acquire.address);
        if (polled && acquire.Matches(*polled)) {
            NoteAcquireSync(acquire.address);
            VideoCommon::Count(stats.passed);
            VideoCommon::Count(stats.by_poll);
            VerifyWithoutDrain(dma_pusher, acquire, AcquireCheck::Met);
            // Found met: the CPU may have rewritten what the next draws read before it released.
            VideoCommon::Nx2FastDraw::NoteSync();
            return;
        }
        const bool defer = AcqUnmetDefer();
        const AcqWaitScope wait_scope{defer};
        const bool skip = SkipUnmetDrain(dma_pusher, acquire, polled.has_value(), defer);
        // Not met in guest memory: the release may still be queued for the back, so check it
        // with the drained read below before suspending (see CanResumeAcquire). Suspending at
        // once left the channel to the pending-channel polling, whose latency halved the FPS.
        std::optional<u32> narrowed =
            skip ? std::nullopt : NarrowSemaphoreRead(dma_pusher, acquire.address);
        if (narrowed && acquire.Matches(*narrowed)) {
            if (!VideoCommon::GpuSplit::NarrowVerify()) {
                VideoCommon::GpuSplit::Get().NoteSyncDone(
                    VideoCommon::UnboundedCause::AcquireSync);
                VideoCommon::Count(stats.passed);
                VideoCommon::Count(stats.by_narrow);
                VerifyWithoutDrain(dma_pusher, acquire, AcquireCheck::Met);
                VideoCommon::Nx2FastDraw::NoteSync();
                return;
            }
        } else {
            narrowed.reset();
        }
        // The first check still drains and releases the fences when not met (#949 too; skipping
        // that crashed the field load, gpuback-sync.md): only the polls use the 1 ms valve.
        u32 current;
        if (skip) {
            VideoCommon::Count(stats.skip_first);
            VerifySkip(dma_pusher, acquire);
            current = *polled;
        } else {
            VideoCommon::Count(stats.drained);
            VideoCommon::Count(stats.drain_first);
            const auto drain_begin = CountAcquireDrain(dma_pusher, acquire, false);
            DrainBack();
            current = ReadSemaphoreWord(dma_pusher, acquire.address);
            CountAcquireDrainEnd(drain_begin, acquire.Matches(current));
        }
        if (narrowed) {
            VideoCommon::GpuSplit::ReportNarrowCheck(VideoCommon::DrainSite::NarrowAcquire,
                                                     *narrowed != current ? 1U : 0U, 0,
                                                     acquire.address);
        }
        if (acquire.Matches(current)) {
            VideoCommon::Nx2FastDraw::NoteSync();
            return;
        }
        // Registered before the fences run, so a release among them that meets the value counts
        // even if a later one overwrites it. The word in memory is watched for the guest CPU's
        // stores (Nx2SemaphoreWaiters::WordStored).
        auto& waiters = Nx2SemaphoreWaiters::Get();
        u32* word = reinterpret_cast<u32*>(dma_pusher.memory_manager.GetPointer(acquire.address));
        if (reinterpret_cast<uintptr_t>(word) % alignof(u32) != 0) {
            word = nullptr;
        }
        if (const auto device = dma_pusher.memory_manager.GpuToCpuAddress(acquire.address);
            device && !waiters.Add(this, *device, acquire.value, acquire.operation, word)) {
            if (static std::atomic<u32> full{}; full.fetch_add(1) < 8) {
                LOG_ERROR(HW_GPU, "Channel {} waits on semaphore {:#x} unlatched: {} channels wait",
                          dma_pusher.channel_state.bind_id, acquire.address,
                          Nx2SemaphoreWaiters::MaxWaiters);
            }
        }
        if (skip) {
            // Queued, not waited for: the back runs it after the work sent so far.
            OnBack(TaggedRelease(dma_pusher.rasterizer,
                                 VideoCore::ForcedWait::Site::TriggerQueued));
        } else {
            ReleaseFences(dma_pusher, VideoCore::ForcedWait::Site::TriggerWait);
        }
        if (!waiters.Latched(this) &&
            !acquire.Matches(skip ? ReadAcquireWord(dma_pusher, acquire.address)
                                  : ReadSemaphoreWord(dma_pusher, acquire.address))) {
            pending_acquire = acquire;
            dma_pusher.suspensions.fetch_add(1, std::memory_order_release);
            VideoCommon::Nx2Profile::Add(VideoCommon::Nx2Profile::Counter::AcquireWaits, 1);
        } else {
            waiters.Remove(this);
        }
    } else {
        DrainBack();
        VideoCommon::Nx2FastDraw::NoteSync();
        do {
            const u32 word = dma_pusher.memory_manager.Read<u32>(regs.semaphore_address.SemaphoreAddress());
            regs.acquire_source = true;
            regs.acquire_value = regs.semaphore_sequence;
            if (op == GpuSemaphoreOperation::AcquireEqual) {
                regs.acquire_active = true;
                regs.acquire_mode = false;
                if (word != regs.acquire_value) {
                    ReleaseFences(dma_pusher, VideoCore::ForcedWait::Site::TriggerLegacy);
                    continue;
                }
            } else if (op == GpuSemaphoreOperation::AcquireGequal) {
                regs.acquire_active = true;
                regs.acquire_mode = true;
                if (word < regs.acquire_value) {
                    ReleaseFences(dma_pusher, VideoCore::ForcedWait::Site::TriggerLegacy);
                    continue;
                }
            } else if (op == GpuSemaphoreOperation::AcquireMask) {
                if (word && regs.semaphore_sequence == 0) {
                    ReleaseFences(dma_pusher, VideoCore::ForcedWait::Site::TriggerLegacy);
                    continue;
                }
            } else {
                LOG_ERROR(HW_GPU, "Invalid semaphore operation");
            }
        } while (false);
    }
}

void Puller::ProcessSemaphoreRelease(DmaPusher& dma_pusher) {
    const GPUVAddr sequence_address{regs.semaphore_address.SemaphoreAddress()};
    const u32 payload = regs.semaphore_release;
    OnBack([rasterizer = dma_pusher.rasterizer, sequence_address, payload] {
        rasterizer->Query(sequence_address, VideoCommon::QueryType::Payload,
                          VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0);
    });
    NoteRelease(dma_pusher, sequence_address, payload, true);
}

void Puller::ProcessSemaphoreAcquire(DmaPusher& dma_pusher) {
    DrainBack();
    // The CPU may rewrite what the next draws read once it sees the release this waits for.
    VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence);
    u32 word = dma_pusher.memory_manager.Read<u32>(regs.semaphore_address.SemaphoreAddress());
    const auto value = regs.semaphore_acquire;
    while (word != value) {
        regs.acquire_active = true;
        regs.acquire_value = value;
        ReleaseFences(dma_pusher, VideoCore::ForcedWait::Site::SemaphoreAcquire);
        word = dma_pusher.memory_manager.Read<u32>(regs.semaphore_address.SemaphoreAddress());
        // TODO(kemathe73) figure out how to do the acquire_timeout
        regs.acquire_mode = false;
        regs.acquire_source = false;
    }
}

// Ampere SEM_EXECUTE (method 0x1B): operation in bits 2:0 on the semaphore at
// SEM_ADDR_HI:SEM_ADDR_LO (methods 0x18/0x17) with payload SEM_PAYLOAD_LO (0x19).
void Puller::ProcessSemaphoreExecute(DmaPusher& dma_pusher, u32 argument) {
    const GPUVAddr address = (GPUVAddr{regs.reg_array[0x18] & 0x1FFFFFF} << 32) |
                             (regs.reg_array[0x17] & ~3U);
    const u32 payload = regs.reg_array[0x19];
    const u32 operation = argument & 7;
    if (operation == 1) { // RELEASE
        OnBack([rasterizer = dma_pusher.rasterizer, address, payload] {
            rasterizer->Query(address, VideoCommon::QueryType::Payload,
                              VideoCommon::QueryPropertiesFlags::IsAFence, payload, 0);
        });
        NoteRelease(dma_pusher, address, payload, true);
        return;
    }
    const auto met = [operation, payload](u32 word) {
        return operation == 0   ? word == payload
               : operation == 2 ? word >= payload
               : operation == 3 ? static_cast<s32>(word - payload) >= 0
               : operation == 4 ? (word & payload) != 0
               : operation == 5 ? (word & payload) == 0
                                : true;
    };
    if (PredictedMet(dma_pusher, address, met,
                     [operation, payload](u32 lower) { return operation == 2 && lower >= payload; })) {
        return;
    }
    // Acquires: check once after flushing pending fences; never block the GPU thread on them.
    // EDEN_NX2_ACQUIRE_POLL: only the warning below reads a word not met, so it doesn't drain.
    // Fast draw: the CPU may rewrite what the next draws read once it sees the release this waits
    // for, so draw reuse ends here, in stream order on the back (the poll doesn't drain it).
    OnBack([] { VideoCommon::Nx2FastDraw::Break(VideoCommon::Nx2FastDraw::Reason::Fence); });
    u32 word{};
    if (const std::optional<u32> polled = PollSemaphoreRead(dma_pusher, address)) {
        word = *polled;
        if (met(word)) {
            NoteAcquireSync(address);
            return;
        }
    } else {
        DrainBack();
        ReleaseFences(dma_pusher, VideoCore::ForcedWait::Site::Execute);
        word = ReadAcquireWord(dma_pusher, address);
    }
    const bool ready = met(word);
    if (!ready) {
        static std::atomic<u32> reported{};
        if (reported.fetch_add(1) < 8) {
            LOG_WARNING(HW_GPU, "SEM_EXECUTE op {} at {:#x}: {:#x} vs {:#x} not met, continuing",
                        operation, address, word, payload);
        }
    }
}

// A semaphore release queued for the split's back: the front's macro DMA reads of those bytes
// wait for it (Maxwell3D::FrontDmaRead).
// A fence release (`fence_payload`): reads overlay its payload while it is queued.
static void NoteSemaphoreWrite(DmaPusher& dma_pusher, GPUVAddr address,
                               std::optional<u32> fence_payload) {
    auto& split = VideoCommon::GpuSplit::Get();
    const auto device = dma_pusher.memory_manager.GpuToCpuAddress(address);
    if (!device) {
        return; // Queries write nothing at an unmapped address.
    } else if (fence_payload) {
        split.NoteMemoryWriteData(*device, &*fence_payload, 1);
        split.NoteReportWrite(*device, 4);
    } else {
        // Written when its fence is signalled: reads wait until the back ran it and it was.
        split.NoteAsyncWrite(*device, 16);
        split.NoteMemoryWrite(*device, 16, "semaphore (timed)");
    }
}

// The mirrored copy of a release (#979): lands when its fence signals, and in guest memory only
// unless the word also gets direct releases (Nx2MirrorShadow, decided on the back). So reads wait
// for it instead of overlaying its payload.
static void NoteMirrorWrite(DmaPusher& dma_pusher, GPUVAddr mirror, u64 size) {
    auto& split = VideoCommon::GpuSplit::Get();
    if (const auto device = dma_pusher.memory_manager.GpuToCpuAddress(mirror)) {
        split.NoteAsyncWrite(*device, size);
        split.NoteMemoryWrite(*device, size, "semaphore mirror");
    }
}

/// Calls a GPU puller method.
void Puller::CallPullerMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    static const bool nx2_trace = std::getenv("EDEN_NX2_PULLER_TRACE") != nullptr;
    if (nx2_trace) {
        LOG_INFO(HW_GPU, "nx2 puller sub={} method={:#x} arg={:#x}", method_call.subchannel,
                 method_call.method, method_call.argument);
    }
    regs.reg_array[method_call.method] = method_call.argument;
    const auto method = static_cast<BufferMethods>(method_call.method);

    switch (method) {
    case BufferMethods::BindObject: {
        ProcessBindMethod(dma_pusher, method_call);
        break;
    }
    case BufferMethods::Nop:
    case BufferMethods::SemaphoreAddressHigh:
    case BufferMethods::SemaphoreAddressLow:
    case BufferMethods::SemaphoreSequencePayload:
    case BufferMethods::SyncpointPayload:
    case BufferMethods::WrcacheFlush:
        break;
    case BufferMethods::RefCnt:
        OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->SignalReference(); });
        break;
    case BufferMethods::SyncpointOperation:
        ProcessFenceActionMethod(dma_pusher);
        break;
    case BufferMethods::WaitForIdle:
        OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->WaitForIdle(); });
        VideoCommon::GpuSplit::Get().NoteSync(VideoCommon::UnboundedCause::PullerWfi);
        // The draws before it are done.
        VideoCommon::GpuSplit::Get().NoteUnboundedWrite(false,
                                                        VideoCommon::UnboundedCause::PullerWfi);
        break;
    case BufferMethods::SemaphoreOperation: {
        ProcessSemaphoreTriggerMethod(dma_pusher);
        if (static_cast<GpuSemaphoreOperation>(regs.semaphore_trigger & 0xF) ==
            GpuSemaphoreOperation::WriteLong) {
            const bool fence = g_nx2_ampere && (regs.semaphore_trigger & (1U << 24)) != 0;
            NoteSemaphoreWrite(dma_pusher, regs.semaphore_address.SemaphoreAddress(),
                               fence ? std::optional<u32>{regs.semaphore_sequence} : std::nullopt);
            if (g_nx2_ampere) {
                if (const GPUVAddr mirror =
                        Nx2SemaphoreMirror(regs.semaphore_address.SemaphoreAddress())) {
                    NoteMirrorWrite(dma_pusher, mirror, fence ? 4 : 16);
                }
            }
        }
        break;
    }
    case BufferMethods::NonStallInterrupt: {
        LOG_ERROR(HW_GPU, "Special puller engine method NonStallInterrupt not implemented");
        break;
    }
    case BufferMethods::MemOpA: {
        LOG_TRACE(HW_GPU, "Memory Operation A");
        break;
    }
    case BufferMethods::MemOpB: {
        // Implement this better.
        OnBack([rasterizer = dma_pusher.rasterizer] { rasterizer->InvalidateGPUCache(); });
        VideoCommon::GpuSplit::Get().NoteUnboundedWrite(false,
                                                        VideoCommon::UnboundedCause::MemOpB);
        break;
    }
    case BufferMethods::MemOpC:
    case BufferMethods::MemOpD: {
        LOG_TRACE(HW_GPU, "Memory Operation C,D");
        break;
    }
    case BufferMethods::SemaphoreAcquire: {
        // On Ampere host classes 0x17..0x1A are SEM_ADDR_LO/HI and SEM_PAYLOAD_LO/HI.
        if (!g_nx2_ampere) {
            ProcessSemaphoreAcquire(dma_pusher);
        }
        break;
    }
    case BufferMethods::SemaphoreRelease: {
        if (g_nx2_ampere) {
            ProcessSemaphoreExecute(dma_pusher, method_call.argument);
        } else {
            ProcessSemaphoreRelease(dma_pusher);
        }
        if (g_nx2_ampere && (method_call.argument & 7) == 1) {
            NoteSemaphoreWrite(dma_pusher,
                               (GPUVAddr{regs.reg_array[0x18] & 0x1FFFFFF} << 32) |
                                   (regs.reg_array[0x17] & ~3U),
                               regs.reg_array[0x19]);
        } else if (!g_nx2_ampere) {
            NoteSemaphoreWrite(dma_pusher, regs.semaphore_address.SemaphoreAddress(),
                               std::nullopt);
        }
        break;
    }
    case BufferMethods::Yield: {
        // TODO(Kmather73): Research and implement this method.
        LOG_ERROR(HW_GPU, "Special puller engine method Yield not implemented");
        break;
    }
    default:
        LOG_ERROR(HW_GPU, "Special puller engine method {:X} not implemented", method);
        if (static bool dumped = false; g_nx2_ampere && !dumped) {
            dumped = true;
            dma_pusher.DumpCurrentEntry("unknown host method");
        }
        break;
    }
}

/// Calls a GPU engine method.
static bool Nx2MethodTrace() {
    static const bool trace = std::getenv("EDEN_NX2_METHOD_TRACE") != nullptr;
    return trace;
}

void Puller::CallEngineMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    const EngineID engine = bound_engines[method_call.subchannel];
    if (Nx2MethodTrace()) {
        LOG_INFO(HW_GPU, "nx2 method sub={} engine={:04X} method={:#x} arg={:#x}",
                 method_call.subchannel, static_cast<u32>(engine), method_call.method,
                 method_call.argument);
    }
    switch (engine) {
    case EngineID::FERMI_TWOD_A:
        dma_pusher.channel_state.payload->fermi_2d.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::MAXWELL_B:
        dma_pusher.channel_state.payload->maxwell_3d.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::KEPLER_COMPUTE_B:
        dma_pusher.channel_state.payload->kepler_compute.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        dma_pusher.channel_state.payload->maxwell_dma.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        dma_pusher.channel_state.payload->kepler_memory.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    case EngineID::NV01_TIMER:
        dma_pusher.channel_state.payload->nv01_timer.CallMethod(dma_pusher.system, method_call.method, method_call.argument, method_call.IsLastCall());
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine");
        break;
    }
}

/// Calls a GPU engine multivalue method.
void Puller::CallEngineMultiMethod(DmaPusher& dma_pusher, u32 method, u32 subchannel, const u32* base_start, u32 amount, u32 methods_pending) {
    const EngineID engine = bound_engines[subchannel];
    if (Nx2MethodTrace()) {
        LOG_INFO(HW_GPU, "nx2 multimethod sub={} engine={:04X} method={:#x} amount={} first={:#x}",
                 subchannel, static_cast<u32>(engine), method, amount, base_start[0]);
    }
    switch (engine) {
    case EngineID::FERMI_TWOD_A:
        dma_pusher.channel_state.payload->fermi_2d.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::MAXWELL_B:
        dma_pusher.channel_state.payload->maxwell_3d.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::KEPLER_COMPUTE_B:
        dma_pusher.channel_state.payload->kepler_compute.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::MAXWELL_DMA_COPY_A:
        dma_pusher.channel_state.payload->maxwell_dma.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::KEPLER_INLINE_TO_MEMORY_B:
        dma_pusher.channel_state.payload->kepler_memory.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    case EngineID::NV01_TIMER:
        dma_pusher.channel_state.payload->nv01_timer.CallMultiMethod(dma_pusher.system, method, base_start, amount, methods_pending);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented engine");
        break;
    }
}

/// Calls a GPU method.
void Puller::CallMethod(DmaPusher& dma_pusher, const MethodCall& method_call) {
    LOG_TRACE(HW_GPU, "Processing method {:08X} on subchannel {}", method_call.method, method_call.subchannel);
    ASSERT(method_call.subchannel < bound_engines.size());

    if (ExecuteMethodOnEngine(dma_pusher, method_call.method)) {
        CallEngineMethod(dma_pusher, method_call);
    } else {
        CallPullerMethod(dma_pusher, method_call);
    }
}

/// Calls a GPU multivalue method.
void Puller::CallMultiMethod(DmaPusher& dma_pusher, u32 method, u32 subchannel, const u32* base_start, u32 amount, u32 methods_pending) {
    LOG_TRACE(HW_GPU, "Processing method {:08X} on subchannel {}", method, subchannel);
    ASSERT(subchannel < bound_engines.size());
    if (ExecuteMethodOnEngine(dma_pusher, method)) {
        CallEngineMultiMethod(dma_pusher, method, subchannel, base_start, amount, methods_pending);
    } else {
        for (u32 i = 0; i < amount; i++) {
            CallPullerMethod(dma_pusher, MethodCall{
                method,
                base_start[i],
                subchannel,
                methods_pending - i,
            });
        }
    }
}

/// Determines where the method should be executed.
[[nodiscard]] bool Puller::ExecuteMethodOnEngine(DmaPusher& dma_pusher, u32 method) {
    const auto buffer_method = BufferMethods(method);
    return buffer_method >= BufferMethods::NonPullerMethods;
}

} // namespace Tegra::Engines
