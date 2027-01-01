// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <thread>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <cstdlib>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "common/adpf.h"
#include "common/alignment.h"
#include "common/display_hdr.h"
#include "common/div_ceil.h"
#include "common/dkb_frame_trace.h"
#include "common/game_presets.h"
#include "common/memory_detect.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/thread.h"
#include "core/core.h"
#include "core/loader/fps_target.h"
#include "core/hle/service/nx2_fe_dynamic.h"
#include "core/arm/dynarmic/window_trace.h"
#include "core/device_memory.h"
#include "video_core/rasterizer_interface.h"
#include "video_core/renderer_base.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/framebuffer_layout.h"
#include "core/perf_stats.h"
#include "video_core/gpu.h"
#include "video_core/gpu_split.h"
#include "video_core/nx2_render_progress.h"
#include "video_core/framebuffer_config.h"
#include "core/core_timing.h"
#include "core/hle/kernel/k_client_session.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/kernel/nx2_thread_stats.h"
#include "core/hle/kernel/k_system_resource.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_system_control.h"
#include "core/hle/kernel/k_page_group.h"
#include "core/hle/kernel/k_resource_limit.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/kernel/k_hardware_timer.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_session.h"
#include "core/hle/kernel/k_synchronization_object.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/k_transfer_memory.h"
#include "core/hle/kernel/svc_results.h"
#include "core/memory.h"
#include "video_core/host_vsync.h"
#include "video_core/host1x/host1x.h"
#include "video_core/host1x/nx2_video_decoder.h"
#include "video_core/nx2.h"
#include "video_core/textures/decoders.h"
#include "video_core/textures/texture.h"
#include "core/hle/service/hle_ipc.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/nvdrv/core/container.h"
#include "core/hle/service/nvdrv/core/syncpoint_manager.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "core/hle/service/nvdrv/nvdrv_interface.h"
#include "core/hle/service/nx2_stub_interface.h"
#include "core/hle/service/nx2_fence_action.h"
#include "core/hle/service/nx2_frame_interval.h"
#include "core/hle/service/nx2_frames_ahead.h"
#include "core/hle/service/nx2_hdr_notifications.h"
#include "core/hle/service/nx2_image_layout.h"
#ifdef LICHII_ENABLE_VTX_HLE
#include "core/hle/nvn/hle_running.h"
#include "core/hle/nvn/hle_runtime.h"
#include "core/hle/service/nx2_native_image_directory.h"
#endif
#include "core/hle/service/nx2_movie_clock.h"
#include "core/hle/service/nx2_video_input_queue.h"
#include "core/hle/service/nx2_present_pacer.h"
#include "core/hle/service/nx2_present_queue.h"
#include "core/hle/service/nx2_present_settings.h"
#include "core/hle/service/nx2_video_ready.h"
#include "core/hle/service/sm/sm.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"

namespace Service {

// Creates a session served by `iface`. Unlike PushIpcInterface this works from a domain too, for
// callers that want a raw session handle.
template <class T>
inline Result CreateRawSession(Kernel::KClientSession** out_client, Core::System& system,
                               HLERequestContext& ctx, std::shared_ptr<T> iface) {
    auto& kernel = system.Kernel();
    auto& server_manager = ctx.GetManager()->GetServerManager();
    auto manager = std::make_shared<SessionRequestManager>(kernel, server_manager);
    manager->SetSessionHandler(std::move(iface));
    R_RETURN(CreateSession(out_client, kernel, server_manager, std::move(manager)));
}

// Replies to a TIPC request with success and raw u32 data words. ResponseBuilder::Push(Result)
// writes the CMIF two-word result, which shifts TIPC data one word past where the client reads
// it (and past the copied size); TIPC has a one-word result followed directly by the data.
inline void TipcReplyWords(HLERequestContext& ctx, std::span<const u32> words) {
    IPC::ResponseBuilder rb{ctx, static_cast<u32>(2 + words.size())};
    rb.PushRaw<u32>(ResultSuccess.raw);
    for (const u32 w : words) {
        rb.Push<u32>(w);
    }
}

inline void TipcReplyWords(HLERequestContext& ctx, std::initializer_list<u32> words) {
    TipcReplyWords(ctx, std::span<const u32>{words.begin(), words.size()});
}

// Replies to a TIPC request with a failure result and no data.
inline void TipcReplyResult(HLERequestContext& ctx, Result result) {
    IPC::ResponseBuilder rb{ctx, 2};
    rb.PushRaw<u32>(result.raw);
}

// TIPC 0(u64 token) on the Switch 2 sessions: a handshake newer SDKs send first; the reply echoes
// the token. (The auto stub's reply only echoed it by leaving the request's words in place.)
inline void TipcHandshake(HLERequestContext& ctx, std::string_view session) {
    const auto* w = ctx.CommandBuffer();
    LOG_INFO(Service, "{} TIPC 0 handshake {:#x}", session, u64{w[2]} | (u64{w[3]} << 32));
    TipcReplyWords(ctx, {w[2], w[3]});
}

// Replies with a copied handle to a new session served by `iface`, or with the kernel's error and
// no handle.
template <class T>
inline void ReturnRawSession(Core::System& system, HLERequestContext& ctx, std::shared_ptr<T> iface) {
    Kernel::KClientSession* client{};
    const Result result = CreateRawSession(&client, system, ctx, std::move(iface));
    IPC::ResponseBuilder rb{ctx, 2, 1, 0};
    rb.Push(result);
    // Moved, though the reply calls the handle copied: a copy keeps our reference, and the kernel
    // session then stays in use after the game closes its handle.
    ctx.AddMoveObject(client);
}

// Placeholder for the Switch 2 NVIDIA driver server (nn::nvsrv). It has no handlers, so every
// command (CMIF or TIPC) gets an empty success and is logged through the nx2: prefix.
class INx2NvsrvSession final : public ServiceFramework<INx2NvsrvSession> {
public:
    explicit INx2NvsrvSession(Core::System& system_) : ServiceFramework{system_, "nx2:nvsrv"} {}
};

// GPU time session handed out by gsv 1121. Welcome Tour opens it during graphics setup and
// terminated with InvalidHandle (0xe401) when the zeroed reply carried no session handle.
class INx2GpuTimeSession final : public ServiceFramework<INx2GpuTimeSession> {
public:
    explicit INx2GpuTimeSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:gpu_time"} {
        RegisterHandlersTipc({
            {0, &INx2GpuTimeSession::Handshake, "Handshake"},
            {11, &INx2GpuTimeSession::QueryApplicationGpuTimeSpan, "QueryApplicationGpuTimeSpan"},
        });
    }

private:
    void Handshake(HLERequestContext& ctx) {
        TipcHandshake(ctx, "nx2:gpu_time");
    }

    void QueryApplicationGpuTimeSpan(HLERequestContext& ctx) {
        IPC::ResponseBuilder rb{ctx, 2};
        rb.PushRaw<u32>(IPC::ResultNotSupported.raw);
    }
};

/// What Nx2FrameWaitLimit looks at.
inline Nx2FrameWaitLimit::Activity Nx2GpuActivity(Core::System& system) {
    const auto& progress = VideoCommon::g_nx2_render_progress;
    return {
        .building = progress.building.load(std::memory_order_relaxed) != 0,
        .suspended = system.GPU().HasSuspendedChannels(),
        .built = progress.built.load(std::memory_order_relaxed),
        .chunks = progress.chunks.load(std::memory_order_relaxed),
    };
}

// Placeholder for the Switch 2 syncpoint server (nn::syncpt), handed out by gsv 202. TIPC 1
// returns a u32 the SDK requires to be < 0x400 and then passes min(value, 63) to TIPC 21.
// Everything else is auto-stubbed through the nx2: prefix.
// - TIPC 0(u64): handshake, echo the token (newer SDKs).
// - TIPC 22(u32 slot): an event handle for that slot (copy handle at word 3, result at word 4).
//   NVN's NvOsEventPool asks for slots and multi-waits on them.
// - TIPC 201(slot, counter, u64 value, mode): signal the slot's event once the counter reaches
//   value. The counter is a SyncCounterId, the bitwise NOT of the host1x syncpoint id; mode 0
//   compares 32-bit wrapping, mode 1 64-bit. Eden's guest syncpoints back it.
// - TIPC 202(slot): cancel the slot's request.
class INx2SyncptSession final : public ServiceFramework<INx2SyncptSession> {
public:
    explicit INx2SyncptSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:syncpt"}, m_context{system_, "nx2:syncpt"} {
        RegisterHandlersTipc({
            {0, &INx2SyncptSession::Handshake, "Handshake"},
            {1, &INx2SyncptSession::GetCount, "GetCount (guessed)"},
            {22, &INx2SyncptSession::GetSlotEvent, "GetSlotEvent (guessed)"},
            {103, &INx2SyncptSession::QueryCounter, "QueryCounter"},
            {201, &INx2SyncptSession::RequestSlotEvent, "RequestSlotEvent (guessed)"},
            {202, &INx2SyncptSession::CancelSlotEvent, "CancelSlotEvent (guessed)"},
            // Firmware commands without a known meaning: zeroed replies.
            {21, &INx2SyncptSession::StubReplyZeroed, "Unknown21"},
        });
    }

    ~INx2SyncptSession() override {
        // A registered action may be running on the GPU thread right now: mark the session dead
        // under the lock it signals under, so it can't touch a request or event closed below.
        {
            std::scoped_lock lk{m_shared->mutex};
            m_shared->alive = false;
        }
        for (auto& [slot, request] : m_requests) {
            Cancel(request);
        }
        for (auto& [slot, event] : m_events) {
            m_context.CloseEvent(event);
        }
    }

private:
    // Newer SDKs (title 1) open with TIPC 0(u64 token) and abort unless the reply echoes it.
    void Handshake(HLERequestContext& ctx) {
        TipcHandshake(ctx, "nx2:syncpt");
    }

    void GetCount(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:syncpt TIPC 1, returning 32");
        TipcReplyWords(ctx, {32});
    }

    // From changes.patch: the counter is the bitwise NOT of the host1x syncpoint id.
    void QueryCounter(HLERequestContext& ctx) {
        const u32 syncpoint = ~ctx.CommandBuffer()[2];
        const u64 value = syncpoint < HostSyncpoints
                              ? system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(syncpoint)
                              : 0;
        LOG_DEBUG(Service, "nx2:syncpt 103 syncpoint={} value={:#x}", syncpoint, value);
        TipcReplyWords(ctx, {static_cast<u32>(value), static_cast<u32>(value >> 32), 0});
    }

    void GetSlotEvent(HLERequestContext& ctx) {
        const u32 slot = ctx.CommandBuffer()[2];
        LOG_WARNING(Service, "(STUBBED) nx2:syncpt TIPC 22 slot={:#x}, returning an event", slot);
        auto*& event = m_events[slot];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:syncpt:Slot{:x}", slot));
        }
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    // Map nodes are stable, so a registered action can hold a reference to its request.
    struct SlotRequest {
        u32 syncpoint{};
        u32 value{};
        std::chrono::steady_clock::time_point first_asked{};
        std::atomic<bool> pending{};
        Tegra::Host1x::SyncpointManager::ActionHandle handle{};
    };

    // Outlives the session (actions hold a reference): signalling happens under `mutex` and only
    // while `alive`.
    struct SharedState {
        std::mutex mutex;
        bool alive{true};
    };

    void RequestSlotEvent(HLERequestContext& ctx) {
        const auto* cmd_buf = ctx.CommandBuffer();
        const u32 slot = cmd_buf[2];
        const u32 syncpoint = ~cmd_buf[3];
        const u64 value = u64{cmd_buf[4]} | (u64{cmd_buf[5]} << 32);
        const u32 mode = cmd_buf[6];
        LOG_DEBUG(Service, "nx2:syncpt TIPC 201 slot={:#x} syncpoint={} value={:#x} mode={}", slot,
                  syncpoint, value, mode);
        auto*& event = m_events[slot];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:syncpt:Slot{:x}", slot));
        }
        if (syncpoint >= HostSyncpoints) {
            LOG_WARNING(Service, "nx2:syncpt TIPC 201 syncpoint {} out of range, signalling",
                        syncpoint);
            event->Signal(system.Kernel());
            TipcReplyWords(ctx, {});
            return;
        }
        auto& request = m_requests[slot];
        Cancel(request);
        // A new request starts unsignalled. Slots are reused by different client objects: title 1's
        // movie player got slot 0 after NVN's fence waits had left it signalled, took that as a
        // decoded frame and aborted when the decoder had none.
        event->Clear(system.Kernel());
        auto& manager = system.Host1x().GetSyncpointManager();
        request.syncpoint = syncpoint;
        request.value = static_cast<u32>(value);
        // The SDK asks for the same value again every 100 ms while it waits. Only FinishLongWait
        // looks at the time of the first request.
        if (Nx2PatientPresent(system.GetApplicationProcessProgramID())) {
            std::erase_if(m_first_asked, [&manager](const auto& asked) {
                return manager.IsReadyGuest(asked.first.first, asked.first.second);
            });
            request.first_asked = m_first_asked
                                      .try_emplace({syncpoint, request.value},
                                                   std::chrono::steady_clock::now())
                                      .first->second;
        }
        request.pending = true;
        // The action runs on the thread that reaches the value, or inline if it is already
        // reached.
        request.handle = manager.RegisterGuestAction(
            syncpoint, static_cast<u32>(value),
            [shared = m_shared, &kernel = system.Kernel(), &request, event] {
                std::scoped_lock lk{shared->mutex};
                if (!shared->alive) {
                    return;
                }
                request.pending = false;
                event->Signal(kernel);
            });
        TipcReplyWords(ctx, {});
    }

    void CancelSlotEvent(HLERequestContext& ctx) {
        const u32 slot = ctx.CommandBuffer()[2];
        LOG_DEBUG(Service, "nx2:syncpt TIPC 202 slot={:#x}", slot);
        if (auto it = m_requests.find(slot); it != m_requests.end()) {
            FinishLongWait(it->second, *m_events[slot]);
            Cancel(it->second);
        }
        // nn::syncpt::sdk's cancel always waits on the slot's event after this reply, so a cancel
        // signals it like a completion, also when nothing was pending; the client rechecks the
        // counter (TIPC 103) itself. Title 1 hung forever there when the GPU thread ran a frame
        // behind (EDEN_NX2_FRAMES_AHEAD) and a mid-frame wait outlasted NvOsEventPool's 100 ms,
        // and its movie player cancels each slot before its first request: signalled only for
        // pending requests, the player never got to start a movie.
        auto*& event = m_events[slot];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:syncpt:Slot{:x}", slot));
        }
        event->Signal(system.Kernel());
        TipcReplyWords(ctx, {});
    }

    /// Kirby Air Riders waits at most 3 s for its frame, then writes over data the GPU has not read
    /// yet. While the GPU side still moves, a cancel close to that limit waits for the fence
    /// instead: the client checks the counter again after the reply and finds it reached.
    void FinishLongWait(const SlotRequest& request, Kernel::KEvent& event) {
        const auto start = std::chrono::steady_clock::now();
        if (!request.pending || !Nx2HoldsCancel(system.GetApplicationProcessProgramID(),
                                                start - request.first_asked)) {
            return;
        }
        auto& kernel = system.Kernel();
        Nx2FrameWaitLimit limit{true, start, start, Nx2GpuActivity(system)};
        Kernel::KSynchronizationObject* object = &event.GetReadableEvent();
        while (request.pending && system.IsPoweredOn() &&
               !limit.Expired(std::chrono::steady_clock::now(), Nx2GpuActivity(system))) {
            s32 index = -1;
            const auto timeout = kernel.HardwareTimer().GetTick() + 50'000'000;
            const Result result =
                Kernel::KSynchronizationObject::Wait(kernel, &index, &object, 1, timeout);
            if (result == ResultSuccess || result == Kernel::ResultTerminationRequested) {
                break;
            }
        }
        if (m_long_waits++ < 256) {
            const auto now = std::chrono::steady_clock::now();
            LOG_INFO(Service, "nx2:syncpt fence ({}, {}) {} after {:.1f} s, {:.1f} s of it held here",
                     request.syncpoint, request.value,
                     request.pending ? "not reached" : "reached",
                     std::chrono::duration<double>(now - request.first_asked).count(),
                     std::chrono::duration<double>(now - start).count());
        }
    }

    /// Returns true if the request was still pending.
    bool Cancel(SlotRequest& request) {
        const bool was_pending = request.pending.exchange(false);
        // The callback clears pending before signalling. Join it before reusing the slot.
        if (request.handle != 0) {
            system.Host1x().GetSyncpointManager().DeregisterGuestAction(request.syncpoint,
                                                                        request.handle);
            request.handle = {};
        }
        return was_pending;
    }

    static constexpr u32 HostSyncpoints = 192; // Tegra::Host1x::SyncpointManager

    KernelHelpers::ServiceContext m_context;
    std::map<u32, Kernel::KEvent*> m_events;
    std::map<u32, SlotRequest> m_requests;
    /// When a (syncpoint, value) that is not reached yet was first asked for.
    std::map<std::pair<u32, u32>, std::chrono::steady_clock::time_point> m_first_asked;
    u32 m_long_waits{};
    std::shared_ptr<SharedState> m_shared = std::make_shared<SharedState>();
};

// Placeholder for the Switch 2 GPU session (nn::gpu::sdk), handed out by gsv 497.
// - TIPC 11: [first, last] id range (first <= min(last, 64)); ids outside it are masked out.
// - TIPC 12(id): event handle for that id (handle at word 3, result at word 4); the SDK attaches
//   it as a SystemEvent.
// - TIPC 21(id): starts an operation; the SDK then waits on the id's event. Nothing runs here, so
//   the event is signalled at once.
// - TIPC 22: another handle the SDK keeps like a session; a placeholder session is returned.
class INx2GpuSession final : public ServiceFramework<INx2GpuSession> {
public:
    explicit INx2GpuSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:gpu"}, m_context{system_, "nx2:gpu"} {
        RegisterHandlersTipc({
            {0, &INx2GpuSession::Handshake, "Handshake"},
            {11, &INx2GpuSession::GetIdRange, "GetIdRange (guessed)"},
            {12, &INx2GpuSession::GetIdEvent, "GetIdEvent (guessed)"},
            {21, &INx2GpuSession::Start, "Start (guessed)"},
            {22, &INx2GpuSession::OpenSubSession, "OpenSubSession (guessed)"},
            {33, &INx2GpuSession::GetCount33, "Unknown33 (u32 count)"},
            {41, &INx2GpuSession::CreateGraphicsDevice, "CreateGraphicsDevice"},
            {42, &INx2GpuSession::DestroyGraphicsDevice, "DestroyGraphicsDevice"},
            {201, &INx2GpuSession::GetUserPartition, "GetUserPartition (newer SDKs)"},
            {202, &INx2GpuSession::GetGsvPartition, "GetGsvPartition (newer SDKs)"},
            {203, &INx2GpuSession::GetVaRange, "GetVaRange (guessed)"},
            // Sub-session commands (gpu 22 hands out a second session to this same object).
            {101, &INx2GpuSession::SubRegisterMemory, "CreateGpuAccessibleMemory"},
            {102, &INx2GpuSession::SubDestroyMemory, "DestroyGpuAccessibleMemory (guessed)"},
            {211, &INx2GpuSession::SubSubmitJob, "NormalMapGpuMemory4K"},
            {212, &INx2GpuSession::SubModifyKind, "NormalModifyMemoryKind4K"},
            {213, &INx2GpuSession::SubUnmapJob, "NormalUnmapGpuMemory4K"},
            {214, &INx2GpuSession::SubCreateGpuOnlyRegion, "CreateSparseRegion"},
            {215, &INx2GpuSession::SubDestroySparseRegion, "DestroySparseRegion"},
            {216, &INx2GpuSession::SubSparseMap, "ExecuteSparseMapRequests"},
            // Firmware commands without a known meaning: zeroed replies.
            {23, &INx2GpuSession::StubReplyZeroed, "Unknown23"},
            {24, &INx2GpuSession::StubReplyZeroed, "Unknown24"},
            {25, &INx2GpuSession::StubReplyZeroed, "Unknown25"},
            {34, &INx2GpuSession::StubReplyZeroed, "Unknown34"},
            {51, &INx2GpuSession::StubReplyZeroed, "Unknown51"},
            {8001, &INx2GpuSession::StubReplyZeroed, "Unknown8001"},
            {8002, &INx2GpuSession::StubReplyZeroed, "Unknown8002"},
            {8003, &INx2GpuSession::StubReplyZeroed, "Unknown8003"},
            {8004, &INx2GpuSession::StubReplyZeroed, "Unknown8004"},
        });
        if (LazySparseRegions()) {
            Tegra::Nx2SetSparseBacking(
                [this](u64 gpu_address, u64 size, const u8* data) {
                    BackSparseWrite(gpu_address, size, data);
                });
            m_reserve_thread =
                system.Kernel().RunOnHostCoreThread("nx2:GpuBacking", [this] { FillReserve(); });
        }
    }

    ~INx2GpuSession() override {
        // Waits for a backing the GPU thread may be doing.
        Tegra::Nx2SetSparseBacking({});
        m_reserve_stop.request_stop();
        if (m_reserve_thread.joinable()) {
            m_reserve_thread.join();
        }
        for (auto* event : m_events) {
            if (event != nullptr) {
                m_context.CloseEvent(event);
            }
        }
    }

private:
    void Handshake(HLERequestContext& ctx) {
        TipcHandshake(ctx, "nx2:gpu");
    }

    static constexpr u32 NumIds = 32;

    Kernel::KEvent* EventFor(u32 id) {
        id %= NumIds;
        if (m_events[id] == nullptr) {
            m_events[id] = m_context.CreateEvent(fmt::format("nx2:gpu:Event{}", id));
        }
        return m_events[id];
    }

    void GetIdRange(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 11, returning [0, {}]", NumIds - 1);
        TipcReplyWords(ctx, {0, NumIds - 1});
    }

    void GetIdEvent(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 12 id={}", id);
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, EventFor(id)->GetReadableEvent());
    }

    void Start(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 21 id={}, signalling completion", id);
        EventFor(id)->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void GetCount33(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 33 [2]={:#x}, returning 1", ctx.CommandBuffer()[2]);
        TipcReplyWords(ctx, {1});
    }

    /// Reports the GPU VA range NVN reserves, [Nx2GpuVaStart, Nx2GpuVaEnd), to
    /// nn::gpu::sdk::CreateGpuAddressSpace. Three u64s follow the result: a kind (< 5, 0 =
    /// none) and the range of the in-process VirtualMachine that serves AllocSpace
    /// (nn::gpu::sdk::util::ExecuteVirtualMachineAllocSpace).
    void GetVaRange(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 203 [2]={:#x}", ctx.CommandBuffer()[2]);
        constexpr u64 kind = 1;
        constexpr u64 start = Tegra::Nx2GpuVaStart;
        constexpr u64 size = Tegra::Nx2GpuVaEnd - start;
        TipcReplyWords(ctx, {static_cast<u32>(kind), static_cast<u32>(kind >> 32),
                             static_cast<u32>(start), static_cast<u32>(start >> 32),
                             static_cast<u32>(size), static_cast<u32>(size >> 32)});
    }

    /// Reports the user partition (TIPC 201) as two u64s, [Nx2GpuVaStart, Nx2GpuVaEnd).
    /// Newer SDKs (title 1) also query the gsv partition with 202. The user value works
    /// whether it is read as (start, size) or (min, max). Title 4 leaves gsv empty.
    void GetUserPartition(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 201 [2]={:#x}", ctx.CommandBuffer()[2]);
        constexpr u64 first = Tegra::Nx2GpuVaStart;
        constexpr u64 second = Tegra::Nx2GpuVaEnd - first;
        TipcReplyWords(ctx, {static_cast<u32>(first), static_cast<u32>(first >> 32),
                             static_cast<u32>(second), static_cast<u32>(second >> 32)});
    }

    // An empty partition is min = ~0, max = 0 (min > max). Fire Emblem: Fortune's Weave's SDK
    // reads (0, 0) as a one-byte partition at address 0 and aborts in nn::gpu::sdk.
    void GetGsvPartition(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 202 [2]={:#x}, empty", ctx.CommandBuffer()[2]);
        TipcReplyWords(ctx, {~0U, ~0U, 0, 0});
    }

    // Fire Emblem: Fortune's Weave: 41(name u64, flags u64, debug label u64) returns a device id
    // that later NvRm calls name; 0 is not a valid id. Only flags 0 has been seen.
    void CreateGraphicsDevice(HLERequestContext& ctx) {
        const auto* b = ctx.CommandBuffer();
        const u64 name = u64{b[2]} | (u64{b[3]} << 32);
        const u64 flags = u64{b[4]} | (u64{b[5]} << 32);
        u32 id = 0;
        for (u32 candidate = 1; candidate < m_devices.size(); ++candidate) {
            if (!m_devices[candidate]) {
                m_devices[candidate] = true;
                id = candidate;
                break;
            }
        }
        LOG_INFO(Service, "nx2:gpu 41 create graphics device name={:#x} flags={:#x} -> id {}", name,
                 flags, id);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(id != 0 ? ResultSuccess : Kernel::ResultOutOfResource);
        rb.Push(id);
    }

    void DestroyGraphicsDevice(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2] & 0xff;
        const bool existed = id < m_devices.size() && std::exchange(m_devices[id], false);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(existed ? ResultSuccess : Kernel::ResultNotFound);
    }

    void OpenSubSession(HLERequestContext& ctx) {
        // Served by this object so sub-session jobs can signal the per-id events.
        LOG_WARNING(Service, "(STUBBED) nx2:gpu TIPC 22, returning a sub-session on nx2:gpu");
        ReturnRawSession(system, ctx, std::static_pointer_cast<INx2GpuSession>(shared_from_this()));
    }

    // Sub 101: (start u64, last u64, flags...) after CreateGpuAccessibleMemory's svc 0x80.
    void SubRegisterMemory(HLERequestContext& ctx) {
        const auto* b = ctx.CommandBuffer();
        const u64 start = u64{b[2]} | (u64{b[3]} << 32);
        const u64 last = u64{b[4]} | (u64{b[5]} << 32);
        LOG_DEBUG(Service, "nx2:gpu sub 101 start={:#x} last={:#x} [6]={:#x} [7]={:#x}", start,
                    last, b[6], b[7]);
        if (last > start) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().Register(start, last - start + 1);
            // Two-page regions hold queue semaphores: GPU releases go to the second page, waits
            // read the first (see video_core/nx2.h).
            if (last - start + 1 == 0x2000) {
                Tegra::Nx2AddSemaphoreRegion(start);
                LOG_DEBUG(Service, "nx2:gpu semaphore page {:#x} mirrored to {:#x}", start + 0x1000,
                         start);
            }
        }
        // nn::gpu::sdk::CreateGpuAccessibleMemory stores word 3 of the reply as the
        // GpuMemoryHandle that later map jobs (211) name.
        const u32 handle = m_next_memory_handle++;
        m_memory[handle] = {start, last - start + 1};
        TipcReplyWords(ctx, {handle});
    }

    // Jobs that complete through a job-slot event (word Slot of the request), like 211.
    template <size_t Slot>
    void SubSlotJob(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        LOG_DEBUG(Service, "(STUBBED) nx2:gpu {} words {:08x} slot={}", ctx.GetCommand(),
                 fmt::join(std::span<const u32>{w + 2, 18}, " "), w[Slot]);
        EventFor(w[Slot])->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // Sub 211: job submission (nn::gpu::sdk job tracking). Word 2 is a constant id; word 17 is
    // the job slot whose event (gpu TIPC 12) the SDK then waits on. Nothing runs here, so
    // complete it at once.
    void SubSubmitJob(HLERequestContext& ctx) {
        const auto* cmd_buf = ctx.CommandBuffer();
        const u32 slot = cmd_buf[17];
        const u64 a = u64{cmd_buf[3]} | (u64{cmd_buf[4]} << 32);
        const u64 b = u64{cmd_buf[5]} | (u64{cmd_buf[6]} << 32);
        const u64 c = u64{cmd_buf[8]} | (u64{cmd_buf[9]} << 32);
        // Words 3-4: first GPU address, 5-6: last, 7: memory handle, 8-9: offset into it.
        const u32 handle = cmd_buf[7];
        LOG_DEBUG(Service, "nx2:gpu 211 map [{:#x}, {:#x}] handle={} offset={:#x} slot={}", a, b,
                 handle, c, slot);
        if (const auto it = m_memory.find(handle); it != m_memory.end() && b > a) {
            // Also at the memory's own address: an earlier 213 may have unmapped the mapping 101
            // made there.
            const u64 cpu = it->second.address + c;
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().MapAt(handle, c, a, cpu, b - a + 1);
        } else {
            LOG_WARNING(Service, "nx2:gpu 211 map of unknown handle {}", handle);
        }
        EventFor(slot)->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // Sub 212 (nn::gpu::sdk::NormalModifyMemoryKind4K, behind NvRmGpuMappingModify): word 2 the
    // address space, 3-4 first GPU address, 5-6 last, 7 the wanted (compressible) kind, 8 the
    // fallback kind, 9 a sync flag, 10 the job slot. The reply's word 3 is the kind applied. Kinds
    // do not matter to the emulated GPU, so keep the mapping and report the wanted kind.
    void SubModifyKind(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 first = u64{w[3]} | (u64{w[4]} << 32);
        const u64 last = u64{w[5]} | (u64{w[6]} << 32);
        const u32 kind = w[7] & 0xff;
        LOG_DEBUG(Service, "nx2:gpu 212 modify [{:#x}, {:#x}] kind={:#x} fallback={:#x} slot={}",
                  first, last, kind, w[8] & 0xff, w[10]);
        EventFor(w[10])->Signal(system.Kernel());
        TipcReplyWords(ctx, {kind});
    }

    // Sub 213: words 3-4 first GPU address, 5-6 last, job slot in word 8.
    void SubUnmapJob(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 first = u64{w[3]} | (u64{w[4]} << 32);
        const u64 last = u64{w[5]} | (u64{w[6]} << 32);
        LOG_DEBUG(Service, "nx2:gpu 213 unmap [{:#x}, {:#x}] slot={}", first, last, w[8]);
        if (last > first) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().Unmap(first, last - first + 1);
        }
        SignalAfterGpu(w[8]);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // Signals a job slot's event once the GPU thread has run everything queued so far, as the
    // console's graphics server completes unmap jobs behind the submitted work.
    void SignalAfterGpu(u32 slot) {
        // The session may be closed before the GPU thread gets there: the job keeps the event.
        auto& kernel = system.Kernel();
        auto* const event = EventFor(slot);
        event->Open(kernel);
        const std::shared_ptr<Kernel::KEvent> kept{
            event, [&kernel](Kernel::KEvent* e) { e->Close(kernel); }};
        system.GPU().RunInOrder([&kernel, kept] { kept->Signal(kernel); });
    }

    // Sub 102: word 2 is the memory handle 101 returned, word 3 the job slot. The game frees the
    // memory (svc 0x80 clears GPU access) and reuses it as ordinary heap right after, so nothing
    // on the GPU side may keep it: drop the mapping 101 made at its own address and every other
    // GPU range still mapped into it. Parts of GPU-only regions show the region's memory again.
    void SubDestroyMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 handle = w[2];
        if (const auto it = m_memory.find(handle); it != m_memory.end()) {
            const auto [address, size] = it->second;
            LOG_DEBUG(Service, "nx2:gpu 102 destroy handle={} [{:#x}, +{:#x}] slot={}", handle,
                      address, size, w[3]);
            if (size != 0) {
                // The registry's listener calls wait for the GPU thread, whose back takes
                // m_region_mutex in BackSparseWrite: they run once the lock is released.
                const Nvidia::Devices::Nx2GpuMemoryRegistry::DeferScope defer;
                std::scoped_lock lk{m_region_mutex};
                std::vector<std::pair<u64, u64>> tiles;
                for (const auto& [tile_address, tile] : m_gpu_only_tiles) {
                    if (tile.memory_handle == handle) {
                        tiles.emplace_back(tile_address, tile.size);
                    }
                }
                for (const auto& [tile_address, tile_size] : tiles) {
                    DropGpuOnlyTiles(tile_address, tile_size, false);
                }
                auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
                const auto leftovers = registry.UnmapMemory(address, size);
                for (const auto& [gpu_address, range_size] : leftovers) {
                    // Only what still reached this memory: a later map of the range is kept.
                    if (const auto backing = OwnBackingOf(gpu_address, range_size)) {
                        registry.MapAt(gpu_address, *backing, range_size);
                    }
                    // The first 32, then every 1000th.
                    if (++m_destroy_leftovers <= 32 || m_destroy_leftovers % 1000 == 0) {
                        LOG_WARNING(Service,
                                    "nx2:gpu 102 destroy of memory {} [{:#x}, +{:#x}] also unmapped "
                                    "GPU range [{:#x}, +{:#x}] still mapped into it ({} so far)",
                                    handle, address, size, gpu_address, range_size,
                                    m_destroy_leftovers);
                    }
                }
                // No GPU range reaches the memory any more: free its device range, so registering
                // the address again gets a new one on the pages it has then.
                registry.ReleaseBacking(address, size);
            }
            if (size == 0x2000) {
                Tegra::Nx2RemoveSemaphoreRegion(address);
            }
            m_memory.erase(it);
        } else {
            LOG_WARNING(Service, "nx2:gpu 102 destroy of unknown handle {}", handle);
        }
        SignalAfterGpu(w[3]);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // Sub 214: GPU-only memory [start, last] (words 3-6, job slot in word 11). The graphics
    // server backs it itself: the client never maps anything there but renders into it (title 4
    // keeps its render targets in six 300 MB regions at 0x81_0000_0000). Back each region with
    // kernel memory placed in the process's alias code region and map that for the GPU.
    void SubCreateGpuOnlyRegion(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 start = u64{w[3]} | (u64{w[4]} << 32);
        const u64 last = u64{w[5]} | (u64{w[6]} << 32);
        const u32 slot = w[11];
        LOG_DEBUG(Service, "nx2:gpu 214 words {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x} {:#x}",
                 w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12]);
        if (last > start && ((last + 1 - start) % Core::Memory::LICHII_PAGESIZE) == 0) {
            const u64 size = last + 1 - start;
            const Nvidia::Devices::Nx2GpuMemoryRegistry::DeferScope defer; // as in 102
            const bool lazy_sparse = (w[7] & SparseRegionFlag) != 0 && LazySparseRegions();
            const bool back_whole =
                !lazy_sparse && (!LazyGpuOnlyRegions() || KeepsConstantsInGpuOnlyRegions());
            // Kernel calls are made without m_region_mutex, which the GPU thread takes: mapping can
            // wait on the guest page table lock. Released regions go back first, so their memory
            // can back this one.
            {
                std::unique_lock lk{m_region_mutex};
                auto freed = TakeReleasedRegions();
                lk.unlock();
                FreeBackings(std::move(freed));
            }
            auto backing = back_whole ? AllocateGpuOnlyBacking(size, true, false) : std::nullopt;
            std::scoped_lock lk{m_region_mutex};
            // A title may create the same region again from the same start with a different size,
            // without 215 (Mario Kart World walks 300 MB -> 600 MB -> 1 GB on the same address):
            // the earlier region goes first, as 215 would drop it. Here, on the service thread:
            // the blocks it left behind would otherwise be released by the GPU thread's back when
            // it backs the new region, and the back must not wait for a guest thread's turn.
            u64 old_size = 0;
            if (const auto old = m_sparse_regions.find(start); old != m_sparse_regions.end()) {
                old_size = old->second.size;
            } else if (const auto whole = m_gpu_only_regions.find(start);
                       whole != m_gpu_only_regions.end()) {
                old_size = whole->second.size;
            }
            if (old_size != 0) {
                DestroyRegion(start, start + old_size - 1);
            }
            if ((w[7] & SparseRegionFlag) == 0) {
                m_gpu_only_ranges[start] = size; // kept out of 216, however it is backed
            }
            if (lazy_sparse) {
                // Title 1's terrain texture arrays and layer pools (170 MB-5.8 GB, mostly empty):
                // backed whole, they ran the pool dry and the later ones got no memory at all.
                // The region gets a device range of its own, unbacked pages read zero, and
                // BackSparseWrite gives a block memory before the GPU writes into it.
                m_sparse_regions[start] = {
                    .size = size,
                    .blocks = std::vector<u8>(Common::DivCeil(size, SparseBlockSize)),
                };
                Nvidia::Devices::Nx2GpuMemoryRegistry::Get().CreateSparse(start, size);
                Tegra::Nx2SparseRegionCreated(start, size, SparseBlockSize);
                Tegra::Nx2AddSparseSpan(start, size);
                WantReserve();
                LOG_INFO(Service, "nx2:gpu 214 sparse region [{:#x}, {:#x}] backed as the GPU writes it",
                         start, last);
            } else {
                // A region that cannot be backed whole is still usable block by block.
                if (backing) {
                    const u64 address = backing->address;
                    RegisterGpuOnlyBacking(start, std::move(*backing));
                    Nvidia::Devices::Nx2GpuMemoryRegistry::Get().MapAt(start, address, size);
                    LOG_INFO(Service, "nx2:gpu 214 GPU-only region [{:#x}, {:#x}] backed at {:#x} "
                                      "({} MiB of GPU-only memory in use, peak {} MiB)",
                             start, last, address, m_gpu_only_bytes >> 20, m_gpu_only_peak >> 20);
                } else {
                    if (back_whole && KeepsConstantsInGpuOnlyRegions()) {
                        // This title writes constants into some of its GPU-only regions from the
                        // CPU; if this is one of them, those writes read back as zero.
                        LOG_WARNING(Service, "nx2:gpu 214 GPU-only region [{:#x}, {:#x}] could not be "
                                             "backed whole; CPU writes before a GPU write read zero",
                                    start, last);
                    }
                    // The rest is written by the host GPU, not through guest memory (title 1's and
                    // title 4's render targets, 285-300 MB regions): like a sparse region it gets a
                    // device range of its own and memory per block only when something writes guest
                    // memory there (downloads, copies). The texture cache sees ordinary memory.
                    m_sparse_regions[start] = {
                        .gpu_only = true,
                        .size = size,
                        .blocks = std::vector<u8>(Common::DivCeil(size, SparseBlockSize)),
                    };
                    Nvidia::Devices::Nx2GpuMemoryRegistry::Get().CreateSparse(start, size);
                    Tegra::Nx2AddSparseSpan(start, size);
                    WantReserve();
                    LOG_INFO(Service, "nx2:gpu 214 GPU-only region [{:#x}, {:#x}] backed as it is written",
                             start, last);
                }
            }
        } else {
            LOG_WARNING(Service, "nx2:gpu 214 unexpected region [{:#x}, {:#x}]", start, last);
        }
        EventFor(slot)->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    /// Drops a sparse or GPU-only region (nn::gpu::sdk::DestroySparseRegion, sub 215).
    /// Words 3-6 are the inclusive range, word 8 the job slot, like 213. The GPU mapping
    /// goes first, then the backing 214 added: its SMMU mapping (in GPU-thread order) and,
    /// once the GPU thread is past that, its pages. Kept allocated, title 1 ran the pool dry
    /// within minutes and later regions had no memory at all (GPU writes to them lost).
    /// A range that extends past the GMMU is refused whole: the page tables would keep the
    /// part that fits, so releasing backing here would free memory that is still mapped.
    void SubDestroySparseRegion(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 first = u64{w[3]} | (u64{w[4]} << 32);
        const u64 last = u64{w[5]} | (u64{w[6]} << 32);
        LOG_DEBUG(Service, "nx2:gpu 215 destroy sparse region [{:#x}, {:#x}] words {:#x} {:#x} {:#x} {:#x}",
                 first, last, w[1], w[2], w[7], w[8]);
        // last is inclusive. Both ends have to sit inside the address space; `last - first + 1`
        // is then the size PageTableOp will actually unmap.
        if (last > first && (first >= Tegra::Nx2GpuAddressSpaceSize ||
                             last >= Tegra::Nx2GpuAddressSpaceSize)) {
            LOG_ERROR(Service,
                      "nx2:gpu 215 region [{:#x}, {:#x}] extends past the {:#x}-byte GPU address "
                      "space; leaving it mapped",
                      first, last, Tegra::Nx2GpuAddressSpaceSize);
            SignalAfterGpu(w[8]);
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultSuccess);
            return;
        }
        const Nvidia::Devices::Nx2GpuMemoryRegistry::DeferScope defer; // as in 102
        std::vector<GpuOnlyRegion> freed;
        SCOPE_EXIT {
            FreeBackings(std::move(freed));
        };
        std::scoped_lock lk{m_region_mutex};
        freed = TakeReleasedRegions();
        DestroyRegion(first, last);
        // Behind the unmaps above, outside m_region_mutex.
        Nvidia::Devices::Nx2GpuMemoryRegistry::Defer([this, slot = w[8]] { SignalAfterGpu(slot); });
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // Drops the region at first (215, or 214 creating it again), as SubDestroySparseRegion
    // describes. Needs m_region_mutex and an open DeferScope, which holds the listener calls back
    // until the lock is released.
    void DestroyRegion(u64 first, u64 last) {
        if (m_gpu_only_ranges.erase(first) != 0 && last > first) {
            DropGpuOnlyTiles(first, last - first + 1, false);
            m_shared_regions.erase(first);
            std::erase_if(m_shared_memory, [first](const auto& entry) { return entry.second == first; });
        }
        if (last > first) {
            if (const auto region = m_sparse_regions.find(first); region != m_sparse_regions.end()) {
                auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
                const auto& pages = region->second.tile_pages;
                const auto mapped = static_cast<u64>(std::count(pages.begin(), pages.end(), true));
                if (region->second.gpu_only && mapped != 0) {
                    registry.MapSparseTile(first, 0, region->second.size, true);
                }
                m_tile_bytes -= Core::Memory::LICHII_PAGESIZE * mapped;
                m_sparse_regions.erase(region);
                Tegra::Nx2SparseRegionDestroyed(first);
                registry.DestroySparse(first, last - first + 1);
            } else {
                Nvidia::Devices::Nx2GpuMemoryRegistry::Get().Unmap(first, last - first + 1);
            }
            // The region's backing: all of it, or the blocks a sparse region got as it was written.
            std::shared_ptr<std::atomic<bool>> done;
            for (auto region = m_gpu_only_regions.lower_bound(first);
                 region != m_gpu_only_regions.end() && region->first <= last;) {
                if (region->first + region->second.size - 1 > last) {
                    ++region;
                    continue;
                }
                Nvidia::Devices::Nx2GpuMemoryRegistry::Get().ReleaseBacking(
                    region->second.cpu_address, region->second.size);
                if (!done) {
                    done = std::make_shared<std::atomic<bool>>(false);
                    Nvidia::Devices::Nx2GpuMemoryRegistry::Defer([this, done] {
                        system.GPU().RunInOrder(
                            [done] { done->store(true, std::memory_order_release); });
                    });
                }
                m_released_regions.push_back({std::move(region->second), done});
                region = m_gpu_only_regions.erase(region);
            }
        }
    }

    // Sub 216 (nn::gpu::sdk::ExecuteSparseMapRequests, behind nvnMemoryPoolMapVirtual and NvRm's
    // remap): an A buffer of SparseMapRequests and a B buffer that gets the kind applied to each;
    // word 8-9 is 1, 10 the address space, 11-12 the request size (40), 13 a sync flag, 14 the job
    // slot. The reply is the number of requests done. This is how the game commits and releases
    // its sparse texture tiles: a map points a tile at its own memory (sub 101), an unmap makes it
    // read zero again. A region the game maps tiles into needs no memory of its own.
    void SubSparseMap(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 slot = w[14];
        const auto data = ctx.BufferDescriptorA().empty() ? std::span<const u8>{} : ctx.ReadBufferA(0);
        const size_t count = data.size() / sizeof(SparseMapRequest);
        std::vector<u8> kinds(count);
        std::vector<GpuOnlyRegion> freed;
        {
            const Nvidia::Devices::Nx2GpuMemoryRegistry::DeferScope defer; // as in 102
            std::scoped_lock lk{m_region_mutex};
            freed = TakeReleasedRegions();
            ++m_tile_calls;
            for (size_t i = 0; i < count; ++i) {
                SparseMapRequest request;
                std::memcpy(&request, data.data() + i * sizeof(SparseMapRequest), sizeof(request));
                kinds[i] = request.kind;
                ApplySparseMapRequest(request);
            }
            // The first request, then at most every 30 s.
            const auto now = std::chrono::steady_clock::now();
            if (count != 0 && (m_tile_requests == count ||
                               now - m_tile_log_time >= std::chrono::seconds{30})) {
                m_tile_log_time = now;
                LOG_INFO(Service, "nx2:gpu 216: {} calls, {} maps, {} unmaps; {} MiB of sparse tiles "
                                  "and {} MiB in GPU-only regions mapped, {} maps into regions that "
                                  "keep their own memory left out; {} MiB of sparse blocks backed, {} "
                                  "MiB released",
                         m_tile_calls, m_tile_maps, m_tile_unmaps, m_tile_bytes >> 20,
                         m_gpu_only_tile_bytes >> 20, m_tile_kept, m_sparse_backed_bytes >> 20,
                         m_sparse_released_bytes >> 20);
            }
        }
        FreeBackings(std::move(freed));
        if (!ctx.BufferDescriptorB().empty() && count != 0) {
            ctx.WriteBufferB(kinds.data(), kinds.size(), 0);
        }
        SignalAfterGpu(slot);
        TipcReplyWords(ctx, {static_cast<u32>(count), static_cast<u32>(u64{count} >> 32)});
    }

    static bool IsAllZero(const u8* data, size_t size) {
        size_t i = 0;
        for (; i + sizeof(u64) <= size; i += sizeof(u64)) {
            u64 word;
            std::memcpy(&word, data + i, sizeof(word));
            if (word != 0) {
                return false;
            }
        }
        for (; i < size; ++i) {
            if (data[i] != 0) {
                return false;
            }
        }
        return true;
    }

    struct MappedBacking {
        u64 address;
        u64 size;
        std::unique_ptr<Kernel::KPageGroup> pages;
        u64 reserved; ///< Application memory reserved for pages taken from its pool
    };

    // Allocates kernel memory and maps it in the alias code region. This waits for the kernel's
    // pool and page table locks, which a guest thread can hold while it needs a CPU core that is
    // waiting on the GPU: never call it on a GPU thread, or with m_region_mutex held (the GPU thread
    // takes it). The service thread and FillReserve call it.
    std::optional<MappedBacking> AllocateGpuOnlyBacking(u64 size, bool log_failure, bool clear) {
        ASSERT(!VideoCommon::GpuSplit::OnGpuThread() && !VideoCommon::GpuSplit::OnBackThread());
        using Core::Memory::LICHII_PAGESIZE;
        auto& kernel_core = system.Kernel();
        auto* const process = system.ApplicationProcess();
        if (process == nullptr) {
            return std::nullopt;
        }
        auto pg = std::make_unique<Kernel::KPageGroup>(
            kernel_core, std::addressof(kernel_core.GetSystemSystemResource().GetBlockInfoManager()));
        // The graphics server's own memory, not the application's: taken from the application
        // pool, title 4's six regions left it 1.8 GB less than the kernel reports to it. Not
        // cleared: the GPU writes these before reading them, and touching 300 MB would commit it
        // on the host.
        // A title that fills the system pool (The Duskbloods network test's six regions) falls
        // back to the application pool, only when that pool was grown for the title.
        const bool application_fallback = Kernel::KSystemControl::Init::GetApplicationPoolGrowth() != 0;
        const auto allocate = [&](Kernel::KMemoryManager::Pool pool) {
            return kernel_core.MemoryManager().AllocateAndOpen(
                pg.get(), size / LICHII_PAGESIZE,
                Kernel::KMemoryManager::EncodeOption(pool,
                                                     Kernel::KMemoryManager::Direction::FromBack));
        };
        // Pages from the application pool count against the application's memory limit, so the
        // totals the game reads leave them out and its own allocations cannot overrun the pool.
        u64 reserved = 0;
        if (R_FAILED(allocate(Kernel::KMemoryManager::Pool::SystemNonSecure))) {
            Kernel::KScopedResourceReservation reservation(
                kernel_core, process, Kernel::LimitableResource::PhysicalMemoryMax,
                static_cast<s64>(size));
            if (!application_fallback || !reservation.Succeeded() ||
                R_FAILED(allocate(Kernel::KMemoryManager::Pool::Application))) {
                if (log_failure) {
                    LOG_ERROR(Service, "nx2:gpu 214 could not allocate {:#x} bytes", size);
                }
                return std::nullopt;
            }
            reservation.Commit();
            reserved = size;
        }
        if (clear) {
            // Cheap for memory that's still zero (most of it): only reused pages get cleared.
            for (const auto& block : *pg) {
                system.DeviceMemory().buffer.ClearBackingRegion(
                    GetInteger(block.GetAddress()) - Core::DramMemoryMap::Base, block.GetSize(), 0);
            }
        }
        auto& page_table = process->GetPageTable();
        const u64 region_start = GetInteger(page_table.GetAliasCodeRegionStart());
        const u64 region_size = page_table.GetAliasCodeRegionSize();
        constexpr u64 Alignment = 0x200000; // 2 MiB
        // From where the last backing went (sparse regions back hundreds of blocks), then wrapping.
        const u64 slots = region_size / Alignment;
        for (u64 i = 0; i < slots; ++i) {
            const u64 offset = ((m_alias_hint.load(std::memory_order_relaxed) + i) % slots) * Alignment;
            if (offset + size > region_size) {
                continue;
            }
            const Common::ProcessAddress address{region_start + offset};
            if (R_SUCCEEDED(page_table.MapPageGroup(address, *pg, Kernel::KMemoryState::IoMemory,
                                                    Kernel::KMemoryPermission::UserReadWrite))) {
                m_alias_hint.store((offset + Common::AlignUp(size, Alignment)) / Alignment,
                                   std::memory_order_relaxed);
                return MappedBacking{GetInteger(address), size, std::move(pg), reserved};
            }
        }
        LOG_ERROR(Service, "nx2:gpu 214 no room for {:#x} bytes in the alias code region "
                           "[{:#x}, +{:#x})", size, region_start, region_size);
        pg->Close(kernel_core);
        ReleaseReservation(reserved);
        return std::nullopt;
    }

    // Gives back application memory reserved for a GPU-only backing from the application pool.
    void ReleaseReservation(u64 reserved) {
        auto* const process = system.ApplicationProcess();
        if (reserved != 0 && process != nullptr && process->GetResourceLimit() != nullptr) {
            process->GetResourceLimit()->Release(system.Kernel(),
                                                 Kernel::LimitableResource::PhysicalMemoryMax,
                                                 static_cast<s64>(reserved));
        }
    }

    // Records a mapped backing for the region at gpu_address. Needs m_region_mutex.
    // The GPU thread's back calls it (MapBlock), so it makes no registry calls: an entry already
    // at gpu_address was an earlier region's, and 214 drops that region before making the new one.
    // Overwriting an entry would leave its backing mapped and its pages lost (Mario Kart World's
    // GPU-only total grew 250 MiB -> 6.5 GiB in one session that way).
    void RegisterGpuOnlyBacking(u64 gpu_address, MappedBacking&& backing) {
        ASSERT_MSG(!m_gpu_only_regions.contains(gpu_address),
                   "nx2:gpu GPU-only backing at {:#x} registered twice", gpu_address);
        m_gpu_only_regions[gpu_address] = {backing.address, backing.size, std::move(backing.pages),
                                           backing.reserved};
        m_gpu_only_bytes += backing.size;
        m_gpu_only_peak = (std::max)(m_gpu_only_peak, m_gpu_only_bytes);
    }

    // Runs before a GPU-side write that may land in a sparse region (Tegra::Nx2BackSparseWrite,
    // usually on the GPU thread): the blocks the write touches get memory, cleared, behind the
    // region's device pages. The GPU mapping stays as it is, so the images over the region keep
    // their storage and only see the write.
    // The memory comes from m_reserve, and nothing here waits for the kernel: the GPU thread can
    // hold a cache lock that a guest core waits for in host code (a CPU read of GPU-written
    // memory), and the guest thread holding the kernel lock can need that core. Mario Kart World
    // deadlocked loading a race that way. A block with no memory ready keeps what is written to
    // it, and reads it back, until FillReserve gives it memory (BlockDeferred).
    void BackSparseWrite(u64 gpu_address, u64 size, const u8* data) {
        const u64 end = gpu_address + size;
        u64 zero_bytes = 0;
        bool touched = false;
        std::scoped_lock lk{m_region_mutex};
        auto it = m_sparse_regions.upper_bound(gpu_address);
        if (it != m_sparse_regions.begin()) {
            --it;
        }
        for (; it != m_sparse_regions.end() && it->first < end; ++it) {
            auto& [start, region] = *it;
            if (start + region.size <= gpu_address) {
                continue;
            }
            const u64 first = ((std::max)(gpu_address, start) - start) / SparseBlockSize;
            const u64 last = ((std::min)(end, start + region.size) - 1 - start) / SparseBlockSize;
            for (u64 block = first; block <= last; ++block) {
                if (region.blocks[block] != BlockEmpty) {
                    continue;
                }
                if (region.tiles) {
                    // The write lands in the game's own memory (a tile it mapped) or nowhere;
                    // the texture cache only learns that the block has contents now.
                    region.blocks[block] = BlockWritten;
                    Tegra::Nx2SparseBlockWritten(start, block);
                    continue;
                }
                // Zeros over a block nobody wrote change nothing: it reads zero without
                // memory. Title 1 clears ~1 GB of them at boot.
                const u64 block_begin = start + block * SparseBlockSize;
                const u64 write_begin = (std::max)(gpu_address, block_begin);
                const u64 write_end =
                    (std::min)({end, block_begin + SparseBlockSize, start + region.size});
                if (data != nullptr &&
                    IsAllZero(data + (write_begin - gpu_address), write_end - write_begin) &&
                    !Tegra::Nx2SparseBlockIsWritten(start, block)) {
                    zero_bytes += write_end - write_begin;
                    continue;
                }
                BackBlock(start, region, block);
                touched = true;
            }
        }
        if (zero_bytes != 0) {
            const u64 before = m_sparse_zero_bytes;
            m_sparse_zero_bytes += zero_bytes;
            if (before == 0 || (before >> 28) != (m_sparse_zero_bytes >> 28)) {
                LOG_INFO(Service, "nx2:gpu {} MiB of zeros over unwritten sparse blocks left out "
                                  "(they read zero without memory)",
                         m_sparse_zero_bytes >> 20);
            }
        }
        if (touched) {
            m_reserve_cv.notify_all();
        }
    }

    // EDEN_NX2_SPARSE_LAZY=0 backs sparse regions whole, as before.
    static bool LazySparseRegions() {
        static const bool lazy = [] {
            const char* value = std::getenv("EDEN_NX2_SPARSE_LAZY");
            return value == nullptr || value[0] != '0';
        }();
        return lazy;
    }

    // EDEN_NX2_GPU_ONLY_LAZY=0 backs GPU-only regions whole, as before.
    // The Duskbloods network test binds constant buffers there and the CPU writes them, so unbacked
    // blocks read as zero and nothing draws.
    bool KeepsConstantsInGpuOnlyRegions() const {
        const auto* const process = system.ApplicationProcess();
        return process != nullptr && process->GetProgramId() == 0x0400D1D02399A000ULL;
    }

    // Metroid Prime 4: Beyond NS2 creates its 3D SH irradiance volume pools via 214 without
    // SparseRegionFlag and streams 64 KiB uncompressed cacheable tiles into them via 216.
    // Other titles (such as Mario Kart World) also send 64 KiB 216 maps into lazily-backed
    // GPU-only regions whose backing memory is untouched or shared across render targets,
    // which faults in hundreds of MiB and triggers per-frame CPU-read / render-target flushes.
    bool MapsTilesInGpuOnlyRegions() const {
        const auto* const process = system.ApplicationProcess();
        return process != nullptr && process->GetProgramId() == 0x040019A01E2F2001ULL;
    }

    static bool LazyGpuOnlyRegions() {
        static const bool lazy = [] {
            const char* value = std::getenv("EDEN_NX2_GPU_ONLY_LAZY");
            return value == nullptr || value[0] != '0';
        }();
        return lazy;
    }

    static constexpr u32 SparseRegionFlag = 0x200; ///< Word 7 of 214 (0x60c arrays, 0xa0c pools)
    static constexpr u64 SparseBlockSize = 4ULL << 20;
    static constexpr size_t ReserveBlocks = 16; ///< Whole blocks FillReserve keeps ready (64 MiB)
    static constexpr u8 BlockEmpty = 0;
    static constexpr u8 BlockBacked = 1;
    static constexpr u8 BlockDeferred = 3; ///< Waits for memory; its writes are kept meanwhile
    static constexpr u8 BlockWritten = 4; ///< Written in a region the game maps tiles into
    struct SparseRegion {
        bool gpu_only{};        ///< A GPU-only region (no sparse flag), backed lazily as well
        u64 size;
        std::vector<u8> blocks; ///< BlockEmpty / Backed / Deferred / Written per block
        bool warned{};          ///< Logged that the pool ran out for its blocks
        bool tiles{};           ///< The game maps its own memory into it (216): no blocks
        std::vector<bool> tile_pages; ///< Pages a tile maps, once `tiles`
    };
    std::map<u64, SparseRegion> m_sparse_regions; ///< By GPU address
    u64 m_sparse_blocks{};       ///< Sparse blocks backed so far
    u64 m_sparse_backed_bytes{}; ///< Sparse region memory given out so far
    u64 m_sparse_zero_bytes{};   ///< Zeros written over unwritten sparse blocks, left out
    u64 m_sparse_released_bytes{}; ///< Blocks given back once the game mapped tiles there

    // Gives a sparse region's block memory from the reserve. Without memory ready, the block keeps
    // what is written to it in the SMMU, which reads it back and copies it into the memory
    // BackDeferredBlocks maps there later. Needs m_region_mutex.
    void BackBlock(u64 start, SparseRegion& region, u64 block) {
        const u64 block_address = start + block * SparseBlockSize;
        const u64 block_size = (std::min)(SparseBlockSize, region.size - block * SparseBlockSize);
        if (auto backing = TakeBacking(block_size)) {
            MapBlock(start, region, block, std::move(*backing));
            return;
        }
        if (m_reserve_exhausted && !region.warned) {
            region.warned = true;
            LOG_WARNING(Service, "nx2:gpu sparse region at {:#x}: pool exhausted, its blocks keep "
                                 "their writes in host memory until memory is freed",
                        start);
        }
        // The guest may have freed memory since the last fill failed: FillReserve tries again for
        // this block, so kept writes only pile up while the pool really has none.
        m_reserve_exhausted = false;
        region.blocks[block] = BlockDeferred;
        Nvidia::Devices::Nx2GpuMemoryRegistry::Get().KeepSparseWrites(block_address, block_size);
        Tegra::Nx2SparseBlockWritten(start, block);
        m_deferred_blocks.push_back({start, block});
        if (++m_deferred_count <= 16 || (m_deferred_count % 1000) == 0) {
            LOG_WARNING(Service, "nx2:gpu sparse block {:#x}: no memory ready for it, its writes are "
                                 "kept until there is ({} blocks so far)",
                        block_address, m_deferred_count);
        }
    }

    // Needs m_region_mutex.
    void MapBlock(u64 start, SparseRegion& region, u64 block, MappedBacking&& backing) {
        const u64 block_address = start + block * SparseBlockSize;
        const u64 address = backing.address;
        const u64 block_size = backing.size;
        region.blocks[block] = BlockBacked;
        RegisterGpuOnlyBacking(block_address, std::move(backing));
        Nvidia::Devices::Nx2GpuMemoryRegistry::Get().BackSparse(block_address, address, block_size);
        Tegra::Nx2SparseBlockWritten(start, block);
        m_sparse_backed_bytes += block_size;
        if (++m_sparse_blocks == 1 || (m_sparse_blocks % 64) == 0) {
            LOG_INFO(Service, "nx2:gpu {} sparse blocks backed ({} MiB); {} MiB of GPU-only "
                              "memory in use, peak {} MiB",
                     m_sparse_blocks, m_sparse_backed_bytes >> 20, m_gpu_only_bytes >> 20,
                     m_gpu_only_peak >> 20);
        }
    }

    // Maps reserve memory behind the blocks that wait for it, oldest first. Needs m_region_mutex.
    void BackDeferredBlocks() {
        while (!m_deferred_blocks.empty()) {
            const auto [start, block] = m_deferred_blocks.front();
            const auto it = m_sparse_regions.find(start);
            if (it == m_sparse_regions.end() || block >= it->second.blocks.size() ||
                it->second.blocks[block] != BlockDeferred) {
                m_deferred_blocks.pop_front(); // destroyed, or given to the game's tiles
                continue;
            }
            auto& region = it->second;
            auto backing =
                TakeBacking((std::min)(SparseBlockSize, region.size - block * SparseBlockSize));
            if (!backing) {
                return;
            }
            m_deferred_blocks.pop_front();
            MapBlock(start, region, block, std::move(*backing));
        }
    }

    // Reserve memory for size bytes: the smallest entry that holds them, split when it is larger
    // (a region's last block can be short). Needs m_region_mutex.
    std::optional<MappedBacking> TakeBacking(u64 size) {
        using Core::Memory::LICHII_PAGESIZE;
        auto best = m_reserve.end();
        for (auto it = m_reserve.begin(); it != m_reserve.end(); ++it) {
            if (it->size >= size && (best == m_reserve.end() || it->size < best->size)) {
                best = it;
            }
        }
        if (best == m_reserve.end()) {
            return std::nullopt;
        }
        if (best->size == size) {
            MappedBacking backing = std::move(*best);
            m_reserve.erase(best);
            return backing;
        }
        auto& kernel_core = system.Kernel();
        auto* const block_infos =
            std::addressof(kernel_core.GetSystemSystemResource().GetBlockInfoManager());
        auto front = std::make_unique<Kernel::KPageGroup>(kernel_core, block_infos);
        auto rest = std::make_unique<Kernel::KPageGroup>(kernel_core, block_infos);
        u64 front_pages = size / LICHII_PAGESIZE;
        for (const auto& block : *best->pages) {
            const u64 pages = block.GetNumPages();
            const u64 taken = (std::min)(front_pages, pages);
            front_pages -= taken;
            if (R_FAILED(front->AddBlock(block.GetAddress(), taken)) ||
                R_FAILED(rest->AddBlock(block.GetAddress() + taken * LICHII_PAGESIZE, pages - taken))) {
                return std::nullopt;
            }
        }
        const bool reserved = best->reserved != 0;
        MappedBacking backing{best->address, size, std::move(front), reserved ? size : 0};
        best->address += size;
        best->size -= size;
        best->pages = std::move(rest);
        best->reserved = reserved ? best->size : 0;
        return backing;
    }

    // A lazily backed region exists: FillReserve keeps memory ready for its blocks. Needs
    // m_region_mutex.
    void WantReserve() {
        m_reserve_wanted = true;
        m_reserve_cv.notify_all();
    }

    // Allocates and maps the memory BackSparseWrite takes, ahead of the writes, and backs the blocks
    // that had to wait for it. Ports the spare blocks of godpow/Eglantine 7c815b729b (Eglantine
    // #503), without the wait for them there: this thread waits for the kernel so that the GPU
    // thread never does.
    void FillReserve() {
        const auto stop = m_reserve_stop.get_token();
        const auto needs_block = [this] {
            const auto whole = std::ranges::count_if(
                m_reserve, [](const MappedBacking& backing) { return backing.size == SparseBlockSize; });
            return m_reserve_wanted && !m_reserve_exhausted &&
                   static_cast<size_t>(whole) < ReserveBlocks;
        };
        std::unique_lock lk{m_region_mutex};
        while (m_reserve_cv.wait(lk, stop, needs_block) && !stop.stop_requested()) {
            lk.unlock();
            auto backing = AllocateGpuOnlyBacking(SparseBlockSize, false, true);
            lk.lock();
            if (backing) {
                m_reserve.push_back(std::move(*backing));
                BackDeferredBlocks();
            } else {
                m_reserve_exhausted = true;
            }
        }
    }

    // nn::gpu::sdk::SparseMapRequest (216), filled from NvRm's nvgpu_as_remap_op.
    struct SparseMapRequest {
        u64 gpu_address;
        u64 size;
        u8 no_write;
        u8 cacheable;
        u8 unknown_12;
        u8 kind;          ///< Wanted: the compressible kind if there is one
        u8 fallback_kind; ///< The incompressible kind
        u8 unknown_15;    ///< Remap op flag bit 15
        u16 padding_16;
        u32 memory_handle; ///< Sub 101's handle; 0 unmaps the range
        u32 padding_1c;
        u64 offset; ///< Into that memory
    };
    static_assert(sizeof(SparseMapRequest) == 40);
    u64 m_tile_calls{};
    u64 m_tile_requests{};
    std::chrono::steady_clock::time_point m_tile_log_time{};
    u64 m_tile_maps{};
    u64 m_tile_unmaps{};
    u64 m_tile_kept{}; ///< Maps into GPU-only regions that keep their own memory, left out
    u64 m_destroy_leftovers{}; ///< GPU ranges 102 unmapped besides the memory's own address
    u64 m_tile_bytes{}; ///< Sparse region pages a tile maps right now

    bool IsWorldMapStaging(const SparseRegion& region, const SparseMapRequest& request) const {
        if (!region.gpu_only || request.memory_handle == 0 || request.no_write ||
            !request.cacheable || request.kind == request.fallback_kind ||
            request.size != region.size || request.size % Tegra::Nx2SparseTileSize != 0 ||
            region.blocks.size() != 1 || region.blocks.front() != BlockEmpty) {
            return false;
        }
        const auto* const process = system.ApplicationProcess();
        return process && process->GetProgramId() == Settings::MarioKartWorldProgramId;
    }

    void ApplySparseMapRequest(const SparseMapRequest& request) {
        ++m_tile_requests;
        if (request.size == 0) {
            return;
        }
        const u64 gpu_address = request.gpu_address;
        const u64 size = request.size;
        if (size > std::numeric_limits<u64>::max() - gpu_address) {
            LOG_WARNING(Service, "nx2:gpu 216 [{:#x}, +{:#x}] wraps the address space", gpu_address,
                        size);
            return;
        }
        auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
        auto it = m_sparse_regions.upper_bound(gpu_address);
        SparseRegion* region = nullptr;
        u64 start = 0;
        if (it != m_sparse_regions.begin()) {
            --it;
            if (size <= it->second.size && gpu_address - it->first <= it->second.size - size) {
                start = it->first;
                region = &it->second;
            }
        }
        const bool publish = region && region->gpu_only && region->tiles;
        if (const auto gpu_only = GpuOnlyRegionOf(gpu_address, size);
            gpu_only && !publish && (!region || !IsWorldMapStaging(*region, request))) {
            ApplyGpuOnlyRequest(*gpu_only, request);
            return;
        }
        if (request.memory_handle == 0) {
            ++m_tile_unmaps;
            LOG_DEBUG(Service, "nx2:gpu 216 unmap [{:#x}, +{:#x}]", gpu_address, size);
            if (region != nullptr) {
                Tegra::Nx2SparseTilesMapped(start, gpu_address - start, size, false);
                registry.MapSparseTile(gpu_address, 0, size, publish);
                MarkTiles(*region, gpu_address - start, size, false);
            } else {
                registry.Unmap(gpu_address, size);
            }
            return;
        }
        ++m_tile_maps;
        const auto memory = m_memory.find(request.memory_handle);
        if (memory == m_memory.end() || request.offset > memory->second.size || size > memory->second.size - request.offset) {
            LOG_WARNING(Service, "nx2:gpu 216 map [{:#x}, +{:#x}] of unknown memory {} offset {:#x}",
                        gpu_address, size, request.memory_handle, request.offset);
            return;
        }
        const u64 cpu_address = memory->second.address + request.offset;
        LOG_DEBUG(Service, "nx2:gpu 216 map [{:#x}, +{:#x}] -> memory {} offset {:#x} kind {:#x}",
                  gpu_address, size, request.memory_handle, request.offset, request.kind);
        if (region == nullptr) {
            registry.MapAt(gpu_address, cpu_address, size);
            return;
        }
        if (!region->tiles) {
            StartTiles(start, *region);
        }
        // The game's memory already holds what the tile shows (title 1 fills nine world-sized
        // masks, R8/RG16/R16 at 8192-16384 texels, in its own memory before mapping them): the
        // blocks count as written, so the texture cache gives the images over them memory and
        // loads them. Left unwritten, those images read zero and the static world was unlit.
        const u64 first_block = (gpu_address - start) / SparseBlockSize;
        const u64 last_block = (gpu_address + size - 1 - start) / SparseBlockSize;
        for (u64 block = first_block; block <= last_block; ++block) {
            if (region->blocks[block] == BlockEmpty) {
                region->blocks[block] = BlockWritten;
            }
            Tegra::Nx2SparseBlockWritten(start, block);
        }
        Tegra::Nx2SparseTilesMapped(start, gpu_address - start, size, true);
        registry.MapSparseTile(gpu_address, cpu_address, size, publish);
        MarkTiles(*region, gpu_address - start, size, true);
    }

    // Start of the region 214 made without the sparse flag that holds the range (by its flags,
    // not by how it is backed).
    std::optional<u64> GpuOnlyRegionOf(u64 gpu_address, u64 size) const {
        auto it = m_gpu_only_ranges.upper_bound(gpu_address);
        if (it == m_gpu_only_ranges.begin()) {
            return std::nullopt;
        }
        --it;
        if (size > it->second || gpu_address - it->first > it->second - size) {
            return std::nullopt;
        }
        return it->first;
    }

    // 216 into a GPU-only region: render targets, and with remap support also some texture arrays
    // (title 1: 5.8 GB and 1.4 GB). The game backs those with its own memory too, which it fills
    // through its own address, so a map points the range at that memory the way 211 does: both
    // addresses reach the same device pages and the texture cache sees the writes. (Re-pointing the
    // region's own device pages instead, as for sparse tiles, left the arrays stale: black terrain.)
    // Left alone:
    // - Regions whose memory the game shares with another GPU-only region (render targets): the
    //   texture cache would flush and re-upload such overlapping render targets every frame. All of
    //   a group keep the memory 214 gave them.
    // - Regions 214 backs as they are written: the texture cache reads an image's memory in full
    //   when it uploads it, which makes the game's pages behind it resident on the host, while
    //   unwritten blocks read as zero for free (title 1: ~1 GB less resident at 150 s).
    void ApplyGpuOnlyRequest(u64 region, const SparseMapRequest& request) {
        auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
        const u64 gpu_address = request.gpu_address;
        const u64 size = request.size;
        if (request.memory_handle == 0) {
            ++m_tile_unmaps;
            DropGpuOnlyTiles(gpu_address, size, true);
            return;
        }
        ++m_tile_maps;
        const bool is_lazy_gpu_only = m_sparse_regions.contains(region);
        if (is_lazy_gpu_only &&
            (!MapsTilesInGpuOnlyRegions() || request.cacheable == 0 ||
             request.kind != request.fallback_kind || size > Tegra::Nx2SparseTileSize)) {
            ++m_tile_kept;
            return;
        }
        if (!is_lazy_gpu_only && m_shared_regions.contains(region)) {
            m_shared_memory[{request.memory_handle, request.offset}] = region;
            ++m_tile_kept;
            return;
        }
        const auto memory = m_memory.find(request.memory_handle);
        if (memory == m_memory.end() || request.offset > memory->second.size || size > memory->second.size - request.offset) {
            LOG_WARNING(Service, "nx2:gpu 216 map [{:#x}, +{:#x}] of unknown memory {} offset {:#x}",
                        gpu_address, size, request.memory_handle, request.offset);
            return;
        }
        if (!is_lazy_gpu_only) {
            if (const auto other =
                    RegionSharing(request.memory_handle, request.offset, size, region)) {
                ++m_tile_kept;
                for (const u64 shared : {region, *other}) {
                    if (m_shared_regions.insert(shared).second) {
                        const auto range = m_gpu_only_ranges.find(shared);
                        if (range != m_gpu_only_ranges.end()) {
                            DropGpuOnlyTiles(shared, range->second, true);
                        }
                        LOG_INFO(Service,
                                 "nx2:gpu GPU-only region at {:#x} shares memory with another: "
                                 "it keeps its own",
                                 shared);
                    }
                }
                return;
            }
        }
        DropGpuOnlyTiles(gpu_address, size, false);
        registry.MapAt(gpu_address, memory->second.address + request.offset, size);
        m_gpu_only_tiles[gpu_address] = {size, region, request.memory_handle, request.offset};
        if (!is_lazy_gpu_only) {
            m_gpu_only_memory[{request.memory_handle, request.offset}] = {request.offset + size,
                                                                          region};
            m_gpu_only_tile_max = (std::max)(m_gpu_only_tile_max, size);
        }
        m_gpu_only_tile_bytes += size;
    }

    // Another GPU-only region whose tiles hold any of [offset, +size) of the memory, if one does.
    std::optional<u64> RegionSharing(u32 handle, u64 offset, u64 size, u64 region) const {
        auto it = m_gpu_only_memory.lower_bound({handle, offset + size});
        while (it != m_gpu_only_memory.begin()) {
            --it;
            const auto& [key, value] = *it;
            const auto& [end, owner] = value;
            if (key.first != handle || key.second + m_gpu_only_tile_max <= offset) {
                break;
            }
            if (end > offset && owner != region) {
                return owner;
            }
        }
        // Regions that already keep their own memory record no tiles: compare with their requests.
        if (const auto kept = m_shared_memory.find({handle, offset}); kept != m_shared_memory.end() &&
                                                                     kept->second != region) {
            return kept->second;
        }
        return std::nullopt;
    }

    // The memory 214 gave a GPU-only region at [gpu_address, +size), when it was backed whole.
    std::optional<u64> OwnBackingOf(u64 gpu_address, u64 size) const {
        auto it = m_gpu_only_regions.upper_bound(gpu_address);
        if (it == m_gpu_only_regions.begin()) {
            return std::nullopt;
        }
        --it;
        if (size > it->second.size || gpu_address - it->first > it->second.size - size) {
            return std::nullopt;
        }
        return it->second.cpu_address + (gpu_address - it->first);
    }

    // Forgets the game's tiles in [gpu_address, +size) of GPU-only regions; with `restore` (an
    // unmap) those ranges show the region's own memory again, or nothing where it has none.
    void DropGpuOnlyTiles(u64 gpu_address, u64 size, bool restore) {
        auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
        auto it = m_gpu_only_tiles.upper_bound(gpu_address);
        if (it != m_gpu_only_tiles.begin()) {
            const auto previous = std::prev(it);
            if (previous->first + previous->second.size > gpu_address) {
                it = previous;
            }
        }
        while (it != m_gpu_only_tiles.end() && it->first < gpu_address + size) {
            const auto& [tile_address, tile] = *it;
            if (restore) {
                if (const auto backing = OwnBackingOf(tile_address, tile.size)) {
                    registry.MapAt(tile_address, *backing, tile.size);
                } else {
                    registry.Unmap(tile_address, tile.size);
                }
            }
            if (const auto owner = m_gpu_only_memory.find({tile.memory_handle, tile.offset});
                owner != m_gpu_only_memory.end() && owner->second.second == tile.region) {
                if (m_shared_regions.contains(tile.region)) {
                    m_shared_memory[owner->first] = tile.region;
                }
                m_gpu_only_memory.erase(owner);
            }
            m_gpu_only_tile_bytes -= tile.size;
            it = m_gpu_only_tiles.erase(it);
        }
    }

    // The game maps tiles into this region itself (216): writes outside its tiles are dropped, as
    // on the console, so it gets no more blocks, and the blocks it got before (written while no
    // tile was mapped, which the console would have dropped) go back.
    void StartTiles(u64 start, SparseRegion& region) {
        using Core::Memory::LICHII_PAGESIZE;
        region.tiles = true;
        region.tile_pages.assign(Common::DivCeil(region.size, LICHII_PAGESIZE), false);
        std::shared_ptr<std::atomic<bool>> done;
        u64 released = 0;
        for (u64 block = 0; block < region.blocks.size(); ++block) {
            const u64 block_address = start + block * SparseBlockSize;
            if (region.blocks[block] == BlockDeferred) {
                // What it kept goes, as a backed block's memory does.
                region.blocks[block] = BlockWritten;
                Nvidia::Devices::Nx2GpuMemoryRegistry::Get().MapSparseTile(
                    block_address, 0, (std::min)(SparseBlockSize, region.size - block * SparseBlockSize));
                continue;
            }
            if (region.blocks[block] != BlockBacked) {
                continue;
            }
            region.blocks[block] = BlockWritten;
            const auto backing = m_gpu_only_regions.find(block_address);
            if (backing == m_gpu_only_regions.end()) {
                continue;
            }
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().MapSparseTile(block_address, 0,
                                                                        backing->second.size);
            if (!done) {
                done = std::make_shared<std::atomic<bool>>(false);
                // Behind the tile unmap above, held back with it (216's DeferScope).
                Nvidia::Devices::Nx2GpuMemoryRegistry::Defer([this, done] {
                    system.GPU().RunInOrder(
                        [done] { done->store(true, std::memory_order_release); });
                });
            }
            released += backing->second.size;
            m_released_regions.push_back({std::move(backing->second), done});
            m_gpu_only_regions.erase(backing);
        }
        m_sparse_released_bytes += released;
        LOG_INFO(Service, "nx2:gpu sparse region at {:#x}: the game maps its tiles, {} MiB of blocks "
                          "released",
                 start, released >> 20);
    }

    // Counts the bytes of tiles mapped, page by page.
    void MarkTiles(SparseRegion& region, u64 offset, u64 size, bool mapped) {
        using Core::Memory::LICHII_PAGESIZE;
        if (!region.tiles) {
            return;
        }
        const u64 last = (std::min)(Common::DivCeil(offset + size, LICHII_PAGESIZE),
                                    static_cast<u64>(region.tile_pages.size()));
        for (u64 page = offset / LICHII_PAGESIZE; page < last; ++page) {
            if (region.tile_pages[page] != mapped) {
                region.tile_pages[page] = mapped;
                if (mapped) {
                    m_tile_bytes += LICHII_PAGESIZE;
                } else {
                    m_tile_bytes -= LICHII_PAGESIZE;
                }
            }
        }
    }

    u64 m_gpu_only_bytes{};      ///< Backing of GPU-only regions and sparse blocks right now
    u64 m_gpu_only_peak{};
    std::atomic<u64> m_alias_hint{}; ///< 2 MiB slot after the last backing in the alias code region
    /// Regions are created and destroyed on the service thread and backed on the GPU thread. Never
    /// held across kernel calls: the GPU thread takes it (BackSparseWrite).
    std::recursive_mutex m_region_mutex;
    std::condition_variable_any m_reserve_cv; ///< Wakes FillReserve
    std::vector<MappedBacking> m_reserve; ///< Mapped and cleared memory for sparse blocks
    bool m_reserve_wanted{};    ///< A lazily backed region was created
    bool m_reserve_exhausted{}; ///< The last fill found no memory; again once backing is freed or a block defers
    std::deque<std::pair<u64, u64>> m_deferred_blocks; ///< BlockDeferred (region, block), oldest first
    u64 m_deferred_count{};     ///< Blocks that had to wait for memory
    std::stop_source m_reserve_stop;
    std::jthread m_reserve_thread; ///< FillReserve, joined by the destructor

    struct GpuOnlyRegion {
        u64 cpu_address;
        u64 size;
        std::unique_ptr<Kernel::KPageGroup> pages;
        u64 reserved; ///< Application memory reserved for pages taken from its pool
    };
    struct ReleasedRegion {
        GpuOnlyRegion region;
        std::shared_ptr<std::atomic<bool>> done; ///< Set by the GPU thread past the region's last use
    };
    std::map<u64, GpuOnlyRegion> m_gpu_only_regions; ///< By GPU address
    std::map<u64, u64> m_gpu_only_ranges; ///< 214 regions without the sparse flag: GPU address -> size
    struct GpuOnlyTile {
        u64 size;
        u64 region; ///< Start of its GPU-only region
        u32 memory_handle;
        u64 offset;
    };
    std::map<u64, GpuOnlyTile> m_gpu_only_tiles; ///< The game's memory 216 put in GPU-only regions
    /// (memory handle, offset) -> (end offset, region) of those tiles, to find shared memory
    std::map<std::pair<u32, u64>, std::pair<u64, u64>> m_gpu_only_memory;
    /// Memory mapped into regions that keep their own (handle, offset) -> region
    std::map<std::pair<u32, u64>, u64> m_shared_memory;
    std::set<u64> m_shared_regions; ///< GPU-only regions sharing memory: they keep their own
    u64 m_gpu_only_tile_max{};   ///< Largest such tile, bounds the search
    u64 m_gpu_only_tile_bytes{}; ///< GPU-only region memory the game maps right now
    std::vector<ReleasedRegion> m_released_regions;

    // Takes the destroyed regions the GPU thread is done with. Needs m_region_mutex; FreeBackings
    // returns their pages to the kernel without it.
    std::vector<GpuOnlyRegion> TakeReleasedRegions() {
        std::vector<GpuOnlyRegion> regions;
        std::erase_if(m_released_regions, [&](ReleasedRegion& released) {
            if (!released.done->load(std::memory_order_acquire)) {
                return false;
            }
            regions.push_back(std::move(released.region));
            return true;
        });
        return regions;
    }

    // Unmaps backings and frees their pages. Takes kernel locks: called without m_region_mutex.
    void FreeBackings(std::vector<GpuOnlyRegion>&& regions) {
        if (regions.empty()) {
            return;
        }
        auto* const process = system.ApplicationProcess();
        u64 freed = 0;
        for (auto& region : regions) {
            if (process != nullptr &&
                R_FAILED(process->GetPageTable().UnmapPageGroup(
                    region.cpu_address, *region.pages, Kernel::KMemoryState::IoMemory))) {
                LOG_ERROR(Service, "nx2:gpu could not unmap GPU-only backing {:#x}+{:#x}",
                          region.cpu_address, region.size);
                continue; // still mapped: keep its pages
            }
            region.pages->Close(system.Kernel());
            ReleaseReservation(region.reserved);
            freed += region.size;
        }
        std::scoped_lock lk{m_region_mutex};
        m_gpu_only_bytes -= freed;
        // Memory came back: a fill that found none can try again.
        m_reserve_exhausted = false;
        m_reserve_cv.notify_all();
    }

    struct GpuMemory {
        u64 address;
        u64 size;
    };

    KernelHelpers::ServiceContext m_context;
    std::array<Kernel::KEvent*, NumIds> m_events{};
    std::map<u32, GpuMemory> m_memory;
    u32 m_next_memory_handle{1};
    std::array<bool, 64> m_devices{}; // gpu 41 graphics device ids (0 unused)

    // Every 30 s: the backing of sparse blocks and GPU-only regions is marked cold. The game
    // writes it once (texture uploads by 2D blits: title 1 fills 2-4 GB of texture pools) and it
    // is read again only when the texture cache builds an image over it, so the OS may compress or
    // page it out before anything else. Only while the host is short of RAM, as for uploads
    // (DeviceMemoryManager::HintCold). Last member: stops before the regions are destroyed.
    void HintColdBacking() {
        if (!Common::IsHostLowOnMemory()) {
            return;
        }
        struct Range {
            u64 physical_offset;
            u64 virtual_address;
            u64 size;
        };
        std::vector<Range> ranges;
        {
            std::scoped_lock lk{m_region_mutex};
            for (const auto& [gpu_address, region] : m_gpu_only_regions) {
                u64 virtual_address = region.cpu_address;
                for (const auto& block : *region.pages) {
                    ranges.push_back({GetInteger(block.GetAddress()) - Core::DramMemoryMap::Base,
                                      virtual_address, block.GetSize()});
                    virtual_address += block.GetSize();
                }
            }
        }
        auto& buffer = system.DeviceMemory().buffer;
        for (const Range& range : ranges) {
            buffer.HintCold(range.physical_offset, range.size, range.virtual_address);
        }
    }
    std::jthread m_cold_hint_thread{[this](std::stop_token stop) {
        Common::SetCurrentThreadName("nx2:ColdHint");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        while (!stop.stop_requested()) {
            for (int i = 0; i < 30 && !stop.stop_requested(); ++i) {
                std::this_thread::sleep_for(std::chrono::seconds{1});
            }
            if (!stop.stop_requested()) {
                HintColdBacking();
            }
        }
    }};
};

inline bool Nx2VideoTraceEnabled() {
    static const bool enabled = std::getenv("EDEN_NX2_VDEC_TRACE") != nullptr;
    return enabled;
}

// Native memory and images handed out by the Switch 2 graphics server (gsv 111/114/423/429/315),
// shared with the vi2 session so presents can find an image's memory. Command meanings follow
// the shared changes.patch (IGraphicsSupervisor), re-checked against title 4's SDK.
struct Nx2NativeObjects {
    struct VideoTrace {
        u32 syncpoint{};
        u64 decoded_frames{};
        u32 image{};
        u64 gpu_address{};
        u64 device_address{};
        u64 pts{};
        std::string codec;
    };
    struct Memory {
        u64 size{};
        u64 address{}; // CPU (== GPU) address once bound by 114/423
        u64 bound_size{}; // the range 114/423 bound, once `bound`
        bool bound{};
        u32 parent{};
        u64 parent_offset{};
    };
    struct Image {
        u32 memory{};
        std::array<u32, 16> preference{};
        u64 size{};
        u32 count{1}; // images in the pool; handle id + i is image i
        u64 offset{}; // into the pool's memory
        bool window_pool{};
        bool decoder{}; // a video decoder output image (gsv 911)
        // A decoder image the client reads on the GPU (gsv 428/426): written block-linear.
        bool gpu_read{};
        bool pitch_frame{}; // holds a frame written before gpu_read was set
        std::shared_ptr<std::mutex> decoder_mutex; // serializes 426/427/428 and writes (911/1211)
        bool owns_backing{};   // 426 owns the SMMU backing for this image (release when unmapped)
        enum class Primary { None, Borrowed, Owned };
        Primary primary{};
        std::vector<u64> alias_gpu_vas; // extra GPU VAs when 426 maps the image simultaneously
    };
    std::mutex mutex;
    std::map<u32, Memory> memories;
    std::map<u32, Image> images;
    static constexpr u64 FirstAliasVa = 0xB000000000ULL;
    u64 next_alias_va{FirstAliasVa};
    u32 active_aliases{};
    std::optional<VideoTrace> last_video_write;
    u32 next_memory{1};
    u32 next_image{1};

    // Takes a memory id, or none once ids would wrap onto a live memory. Call with `mutex` held.
    std::optional<u32> TakeMemoryId() {
        if (next_memory == ~u32{0}) {
            return std::nullopt;
        }
        return next_memory++;
    }

    // Takes `count` (at least 1) consecutive image ids, or none once ids would wrap (the client
    // names image i of a pool id + i, so a wrapped id would land on a live image). Call with
    // `mutex` held.
    std::optional<u32> TakeImageIds(u32 count) {
        if (count == 0 || count > ~u32{0} - next_image) {
            return std::nullopt;
        }
        const u32 first = next_image;
        next_image += count;
        return first;
    }

    enum class Backing { None, Identity, Other };
    struct ImageMapping {
        u64 address;
        bool map;
    };

    std::optional<ImageMapping> ReserveImageMapping(Image& image, u64 address, Backing backing) {
        const bool owns_backing = image.owns_backing || backing == Backing::None;
        if (image.primary == Image::Primary::None &&
            (owns_backing || backing == Backing::Identity)) {
            image.primary = owns_backing ? Image::Primary::Owned : Image::Primary::Borrowed;
            image.owns_backing = owns_backing;
            return ImageMapping{address, owns_backing};
        }
        const u64 aligned_size = Common::AlignUp(image.size, u64{0x10000});
        if (aligned_size > Tegra::Nx2GpuVaEnd - next_alias_va) {
            return std::nullopt;
        }
        const u64 alias = next_alias_va;
        next_alias_va += aligned_size;
        image.owns_backing = owns_backing;
        image.alias_gpu_vas.push_back(alias);
        ++active_aliases;
        return ImageMapping{alias, true};
    }

    void ReleaseAliases(u32 count) {
        active_aliases -= count;
        if (active_aliases == 0) {
            next_alias_va = FirstAliasVa;
        }
    }

    // Logs once that an image does not fit the memory backing it (WriteImage, 426/428).
    static void WarnOutsideMemory(const char* where, u32 image, u64 offset, u64 size,
                                  u64 memory_size) {
        static std::atomic<bool> warned{};
        if (!warned.exchange(true, std::memory_order_relaxed)) {
            LOG_WARNING(Service,
                        "nx2:gsv {} native image {} at {:#x}+{:#x} outside its memory of {:#x}: "
                        "skipped",
                        where, image, offset, size, memory_size);
        }
    }

    // The bytes `memory` holds: the size 111 declared (or 114/423's when 111 gave none) and, once
    // bound, no more than the range 114/423 bound.
    static u64 Limit(const Memory& memory) {
        return memory.bound ? std::min(memory.size, memory.bound_size) : memory.size;
    }
    // Whether `size` bytes at `offset` lie within Limit(memory), without wrapping.
    static bool Holds(const Memory& memory, u64 offset, u64 size) {
        const u64 limit = Limit(memory);
        return offset <= limit && size <= limit - offset;
    }

    // The image `id` names: its own entry, or the pool it belongs to. A pool made by one call (a
    // native image pool, 429) has one entry, at its first id, for `count` ids; decoder and
    // camera pools (911/1211) have one per image. Call with `mutex` held.
    const Image* FindImage(u32 id) const {
        auto it = images.upper_bound(id);
        if (it == images.begin()) {
            return nullptr;
        }
        --it;
        return id - it->first < it->second.count ? &it->second : nullptr;
    }

    // An image that exists and is not a decoder output image (911), the only kind a decoded
    // frame is written into. The images of a native pool other than its first count too (they
    // have no entry of their own). A missing id is not refused: a released id is never reused,
    // and one not yet made, which could become another kind, is checked again in WriteImage.
    bool IsOtherImage(u32 id) {
        std::scoped_lock lk{mutex};
        const Image* const image = FindImage(id);
        return image != nullptr && !(image->decoder && image->decoder_mutex);
    }

    std::shared_ptr<std::mutex> DecoderMutex(u32 id) {
        std::scoped_lock lk{mutex};
        const auto image = images.find(id);
        return image != images.end() ? image->second.decoder_mutex : nullptr;
    }
};

// GameChat's graphics side (nn::chat::gsv), handed out by gsv 1202. Read from the SDK's
// nn::chat::gsv::Initialize: TIPC 1() returns a u32 id at word 3 (it aborts with 2162-0001 if
// the id is over 0x3ff), then TIPC 11(u32 id) returns an event (copy handle at word 3, result at
// word 4) that it attaches as a system event. 103 (OpenVirtualDisplay: u64 name packed from up to
// 8 chars, u32 slot id) only reads the result. Everything else falls through to the nx2 auto stub.
class INx2ChatGsvSession final : public ServiceFramework<INx2ChatGsvSession> {
public:
    explicit INx2ChatGsvSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:chat:gsv"}, m_context{system_, "nx2:chat:gsv"} {
        RegisterHandlersTipc({
            {1, &INx2ChatGsvSession::GetEventId, "GetEventId (guessed)"},
            {11, &INx2ChatGsvSession::GetEvent, "GetEvent (guessed)"},
            {103, &INx2ChatGsvSession::OpenVirtualDisplay, "OpenVirtualDisplay"},
        });
    }

    ~INx2ChatGsvSession() override {
        for (auto& [id, event] : m_events) {
            m_context.CloseEvent(event);
        }
    }

private:
    void GetEventId(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:chat:gsv TIPC 1, returning id 0");
        TipcReplyWords(ctx, {0});
    }

    void GetEvent(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_WARNING(Service, "(STUBBED) nx2:chat:gsv TIPC 11 id={}, returning an event", id);
        auto*& event = m_events[id];
        if (event == nullptr) {
            event = m_context.CreateEvent(fmt::format("nx2:chat:gsv:Event{}", id));
        }
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    void OpenVirtualDisplay(HLERequestContext& ctx) {
        LOG_DEBUG(Service, "nx2:chat:gsv TIPC 103 [2]={:#x} [3]={:#x} [4]={:#x}",
                  ctx.CommandBuffer()[2], ctx.CommandBuffer()[3], ctx.CommandBuffer()[4]);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    KernelHelpers::ServiceContext m_context;
    std::map<u32, Kernel::KEvent*> m_events;
};

// nn::camera::sdk camera context (gsv 602). GameChat builds its local camera video storage from it
// and polls it every frame. The titles' statically linked camera client talks CMIF on it, not TIPC
// (Star Fox sends type 6 requests). 3(char name[16]) opens "Default" and returns a u64 camera id,
// 21(u64 id) returns a copy handle attached as the camera's system event, and 29 (an image
// preference and the id) reads only the result. The titles run on success and id 0, so this keeps
// those answers and adds the event 21 lacked; it is never signalled. Everything else falls through
// to the nx2 auto stub.
class INx2CameraSession final : public ServiceFramework<INx2CameraSession> {
public:
    explicit INx2CameraSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:camera"}, m_context{system_, "nx2:camera"} {
        static const FunctionInfo functions[] = {
            {3, &INx2CameraSession::OpenCamera, "OpenCamera"},
            {21, &INx2CameraSession::GetCameraEvent, "GetCameraEvent"},
            {29, &INx2CameraSession::CheckImagePreference, "CheckImagePreference"},
        };
        RegisterHandlers(functions);
        m_event = m_context.CreateEvent("nx2:camera:Event");
    }

    ~INx2CameraSession() override {
        m_context.CloseEvent(m_event);
    }

private:
    void OpenCamera(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto name = rp.PopRaw<std::array<char, 16>>();
        const std::string_view name_view{name.data(), name.size()};
        LOG_WARNING(Service, "(STUBBED) nx2:camera 3 name={}, returning camera id 0",
                    name_view.substr(0, name_view.find('\0')));
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<u64>(0);
    }

    void GetCameraEvent(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        LOG_WARNING(Service, "(STUBBED) nx2:camera 21 id={}, returning an event", rp.Pop<u64>());
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, m_event->GetReadableEvent());
    }

    void CheckImagePreference(HLERequestContext& ctx) {
        if (!m_logged_29) {
            m_logged_29 = true;
            LOG_WARNING(Service, "(STUBBED) nx2:camera 29 [8]={:#x}, returning success",
                        ctx.CommandBuffer()[8]);
        }
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    KernelHelpers::ServiceContext m_context;
    Kernel::KEvent* m_event;
    bool m_logged_29 = false;
};

// Video decoder output images (nn::codec image pools, gsv 991/911/961). The preference
// (MakeDecodeImagePreference) holds an output layout code at word 1 and (width - 1) |
// (height - 1) << 16 at word 2. Codes come in pairs, one per CodecMode: 1/4 NV12 (format 3, what
// the movie players use), 2/5 BGRA, 3/6 RGBA; the HDR codes (10-13) are written as RGBA. The
// server picks the layout and describes it to the client with gsv 961: here pitch-linear rows,
// NV12's half-height chroma plane below the luma plane, each plane padded to 128 rows.
struct Nx2DecoderImageLayout {
    u32 code;
    u32 width;
    u32 height;
    Tegra::Host1x::Nx2PictureFormat format;
    u64 pitch;
    u64 chroma_offset;
    u64 size;
};

inline Nx2DecoderImageLayout Nx2CalculateDecoderImageLayout(const u32* preference) {
    using Tegra::Host1x::Nx2PictureFormat;
    Nx2DecoderImageLayout layout{};
    layout.code = preference[1];
    layout.width = (preference[2] & 0xFFFF) + 1;
    layout.height = (preference[2] >> 16) + 1;
    switch (layout.code) {
    case 1:
    case 4:
        layout.format = Nx2PictureFormat::Nv12;
        break;
    case 2:
    case 5:
        layout.format = Nx2PictureFormat::Bgra8;
        break;
    default:
        layout.format = Nx2PictureFormat::Rgba8;
        break;
    }
    const bool nv12 = layout.format == Nx2PictureFormat::Nv12;
    constexpr u64 BlockRows = 128;
    layout.pitch = Common::AlignUp(u64{layout.width} * (nv12 ? 1 : 4), 64);
    layout.chroma_offset = layout.pitch * Common::AlignUp(u64{layout.height}, BlockRows);
    layout.size = layout.chroma_offset +
                  (nv12 ? layout.pitch * Common::AlignUp((u64{layout.height} + 1) / 2, BlockRows) : 0);
    return layout;
}

// Limits on a decoder image pool (991, 911), chosen far above any video's (no real service's are
// known): a frame of up to 8192 rows of 8192 pixels, so at most 256 MiB an image, 64 images, 2 GiB
// in all. Without them the guest's preference sizes an image's layout at up to 16 GiB (RGBA; 6 GiB
// NV12), which the decode thread's frame buffers and the relayout allocate, and any number of
// images.
inline constexpr u32 Nx2MaxDecoderImageDimension = 8192;
inline constexpr u32 Nx2MaxDecoderImages = 64;
inline constexpr u64 Nx2MaxDecoderPoolSize = u64{2} << 30;
// Native images one 429-family command reserves ids for, chosen: no real count is known, and this
// keeps one command from taking the id space.
inline constexpr u32 Nx2MaxNativeImages = 65536;

// `count` images of `size` bytes, or none if the product does not fit in 64 bits (435, 1291).
inline std::optional<u64> Nx2ImagesSize(u64 size, u32 count) {
    if (size != 0 && count > ~u64{0} / size) {
        return std::nullopt;
    }
    return size * count;
}

// The pool's layout if its preference and count are within the limits above.
inline std::optional<Nx2DecoderImageLayout> Nx2CheckedDecoderPool(const u32* preference,
                                                                  u32 count) {
    const auto layout = Nx2CalculateDecoderImageLayout(preference);
    if (layout.width > Nx2MaxDecoderImageDimension ||
        layout.height > Nx2MaxDecoderImageDimension || count > Nx2MaxDecoderImages ||
        layout.size * count > Nx2MaxDecoderPoolSize) {
        return std::nullopt;
    }
    return layout;
}

// The GOB order the GPU reads the application's block-linear surfaces in.
inline bool Nx2NativeGobOrder(Core::System& system) {
    const auto* const process = system.ApplicationProcess();
    return process == nullptr || !Tegra::Texture::UsesMaxwellGobOrder(process->GetProgramId());
}

// Rewrites a decoder image holding a pitch-linear frame in the layout GPU reads use (RGBA,
// native block-linear, 16-GOB blocks). For frames decoded before the client's first 428/426.
inline void Nx2RelayoutDecoderImage(Core::System& system, u64 address,
                                    const Nx2DecoderImageLayout& layout) {
    if (layout.format == Tegra::Host1x::Nx2PictureFormat::Nv12 ||
        system.ApplicationProcess() == nullptr) {
        return;
    }
    auto& memory = system.ApplicationMemory();
    std::vector<u8> linear(layout.size);
    memory.ReadBlock(address, linear.data(), linear.size());
    if (layout.format == Tegra::Host1x::Nx2PictureFormat::Bgra8) {
        for (size_t i = 0; i + 3 < linear.size(); i += 4) {
            std::swap(linear[i], linear[i + 2]);
        }
    }
    std::vector<u8> tiled(layout.size);
    Tegra::Texture::SwizzleTexture(tiled, linear, 4, static_cast<u32>(layout.pitch / 4),
                                   layout.height, 1, 4, 0, 1, Nx2NativeGobOrder(system));
    memory.WriteBlock(address, tiled.data(), tiled.size());
    if (const auto device = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(address)) {
        system.GPU().InvalidateRegion(*device, tiled.size());
    }
}

/// Fire Emblem: Fortune's Weave as the loader left it in a process (fixed once it is loaded).
struct Nx2FortuneWeave {
    bool target{};           ///< its target frame rate was found: the modes can run
    bool above_60_patched{}; ///< result list step and talk text patched: targets above 60 are safe

    static Nx2FortuneWeave Of(const Kernel::KProcess* process) {
        if (process == nullptr || process->GetProgramId() != Settings::FortuneWeaveProgramId ||
            process->GetFrameTargetAddress() == 0) {
            return {};
        }
        return {true, process->IsFrameTargetAbove60Patched()};
    }

    /// The mode in effect beyond the 60 FPS mode (top 0: none): fe_dynamic_fps or
    /// EDEN_NX2_FE_TARGET, at most 60 without the loader's patches and at most the FPS limit
    /// (Loader::FpsTarget::Limit). Off while the online speed lock holds the game at 60 Hz.
    /// Off with VTX-HLE too: its presents don't come through nx2:vi2, so nothing writes the target
    /// or holds the frames there. Asked at every call, as VTX-HLE can give up after the boot.
    [[nodiscard]] Loader::FpsTarget::Forced Mode(bool online_locked) const {
        if (!target || online_locked) {
            return {};
        }
#ifdef LICHII_ENABLE_VTX_HLE
        if (Core::NvnHle::HleRunning()) {
            return {};
        }
#endif
        return Loader::FpsTarget::Limit(
            Loader::FpsTarget::Mode(Settings::values.fe_dynamic_fps.GetValue()), above_60_patched,
            Nx2ConfiguredFpsLimit());
    }

    /// Nx2VsyncRateHz, raised to the mode's top rate: the game can't start frames faster than the
    /// vsync event, and the mode holds each present itself (nx2_fe_dynamic.h).
    [[nodiscard]] u32 VsyncRateHz(bool online_locked) const {
        return Nx2VsyncRateHz(online_locked, Mode(online_locked).top);
    }
};

// Placeholder for the Switch 2 display session (nn::vi2::sdk), handed out by gsv 305. Reply
// shapes read from the SDK: TIPC 1 -> u32 < 0x400, TIPC 3 -> u32 < 8, TIPC 11/31(u32) and
// 32(handle, u32) -> one handle at word 3 then the result. Handles returned here are events (a
// guess); everything else is auto-stubbed through the nx2: prefix.
constexpr Settings::HdrMode Nx2DisplayHdrMode(Settings::RendererBackend backend,
                                              Settings::HdrMode mode, bool vtx) {
    return backend == Settings::RendererBackend::Vulkan && !vtx ? mode : Settings::HdrMode::Off;
}

class INx2Vi2Session final : public ServiceFramework<INx2Vi2Session> {
public:
    explicit INx2Vi2Session(Core::System& system_, std::shared_ptr<Nx2NativeObjects> objects_)
        : ServiceFramework{system_, "nx2:vi2"}, m_context{system_, "nx2:vi2"},
          m_objects{std::move(objects_)} {
        RegisterHandlersTipc({
            {0, &INx2Vi2Session::Handshake, "Handshake"},
            {1, &INx2Vi2Session::ReturnOne, "Unknown1"},
            {3, &INx2Vi2Session::ReturnOne, "GetDisplayCount (guessed)"},
            {5, &INx2Vi2Session::GetTimestampRecorderCount, "GetTimestampRecorderCount (guessed)"},
            {53, &INx2Vi2Session::GetRecordedTimestamps, "GetRecordedTimestamps"},
            {11, &INx2Vi2Session::ReturnEvent, "Unknown11"},
            {31, &INx2Vi2Session::AcquireNativeEvent, "AcquireNativeEvent"},
            {32, &INx2Vi2Session::DuplicateNativeEvent, "DuplicateNativeEvent"},
            {261, &INx2Vi2Session::BindVsync, "BindDisplayVsyncEvent"},
            {262, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayVsyncEvent"},
            {263, &INx2Vi2Session::BindChange, "BindDisplayRefreshRateEvent"},
            {264, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayRefreshRateEvent"},
            {265, &INx2Vi2Session::BindChange, "BindDisplayHdrStatusEvent"},
            {266, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayHdrStatusEvent"},
            {267, &INx2Vi2Session::BindChange, "BindDisplayHdrPaperWhiteEvent"},
            {268, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayHdrPaperWhiteEvent"},
            {269, &INx2Vi2Session::BindChange, "BindDisplayBufferMaxResolutionEvent"},
            {270, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayBufferMaxResolutionEvent"},
            {271, &INx2Vi2Session::BindChange, "BindDisplayModeCapabilityEvent"},
            {272, &INx2Vi2Session::UnbindNativeEvent, "UnbindDisplayModeCapabilityEvent"},
            // Title 1 calls these ~75 times a second with the display name "default"; quiet
            // handlers (the auto stub logged two lines per call: a 50 MB log in an 18 minute
            // session).
            {103, &INx2Vi2Session::QueryDisplayRefreshRate, "QueryDisplayRefreshRate"},
            {104, &INx2Vi2Session::QueryDisplayHdrStatus, "QueryDisplayHdrStatus"},
            {105, &INx2Vi2Session::QueryDisplayHdrPaperWhite, "QueryDisplayHdrPaperWhite"},
            {212, &INx2Vi2Session::GetLayerBufferBits, "GetLayerBufferBits"},
            {106, &INx2Vi2Session::GetBufferMaxResolution, "GetBufferMaxResolution"},
            {228, &INx2Vi2Session::CancelClientBuffer, "CancelClientBuffer"},
            {229, &INx2Vi2Session::PresentClientBuffer, "PresentClientBuffer"},
            // Firmware commands without a known meaning: zeroed replies.
            {13, &INx2Vi2Session::StubReplyZeroed, "Unknown13"},
            {51, &INx2Vi2Session::StubReplyZeroed, "Unknown51"},
            {101, &INx2Vi2Session::StubReplyZeroed, "Unknown101"},
            {102, &INx2Vi2Session::StubReplyZeroed, "Unknown102"},
            {107, &INx2Vi2Session::StubReplyZeroed, "Unknown107"},
            {108, &INx2Vi2Session::StubReplyZeroed, "Unknown108"},
            {111, &INx2Vi2Session::StubReplyZeroed, "Unknown111"},
            {112, &INx2Vi2Session::StubReplyZeroed, "Unknown112"},
            {113, &INx2Vi2Session::StubReplyZeroed, "Unknown113"},
            {201, &INx2Vi2Session::StubReplyZeroed, "Unknown201"},
            {202, &INx2Vi2Session::StubReplyZeroed, "Unknown202"},
            {230, &INx2Vi2Session::StubReplyZeroed, "Unknown230"},
            {231, &INx2Vi2Session::StubReplyZeroed, "Unknown231"},
            {232, &INx2Vi2Session::StubReplyZeroed, "Unknown232"},
            {251, &INx2Vi2Session::AttachLayer, "AttachLayer"},
            {252, &INx2Vi2Session::StubReplyZeroed, "Unknown252"},
            {301, &INx2Vi2Session::SetDisplayModeCapability, "SetDisplayModeCapability"},
            {302, &INx2Vi2Session::StubReplyZeroed, "Unknown302"},
            {351, &INx2Vi2Session::StubReplyZeroed, "Unknown351"},
            {352, &INx2Vi2Session::StubReplyZeroed, "Unknown352"},
            {353, &INx2Vi2Session::StubReplyZeroed, "Unknown353"},
            {354, &INx2Vi2Session::StubReplyZeroed, "Unknown354"},
            {355, &INx2Vi2Session::StubReplyZeroed, "Unknown355"},
            {356, &INx2Vi2Session::StubReplyZeroed, "Unknown356"},
            {358, &INx2Vi2Session::StubReplyZeroed, "Unknown358"},
            {359, &INx2Vi2Session::StubReplyZeroed, "Unknown359"},
        });
    }

    ~INx2Vi2Session() override {
        // Wake waits on outstanding releases before their syncpoint returns to nvdrv.
        m_releases.reset();
        // The display stops starting frames for this session's events; other sessions keep
        // theirs.
        VideoCore::HostVsync::RemoveListener(m_vsync.get());
        // A service fiber can be discarded during shutdown without unwinding its stack.
        // Remove or join its callback before closing the session-owned event.
        m_frame_wait_action.reset();
        m_context.CloseEvent(m_frame_wait_event);
        // The vsync callback may be running on the HostTiming thread: empty its event list under
        // its lock first (it holds the state, not this session), then close the events.
        {
            std::scoped_lock lk{m_vsync->mutex};
            m_vsync->events.clear();
        }
        if (m_vsync_timer) {
            system.CoreTiming().UnscheduleEvent(m_vsync_timer);
        }
        for (auto* event : m_events) {
            m_context.CloseEvent(event);
        }
        // The interval belonged to this session's presents (PresentInterval).
        Tegra::g_nx2_guest_frame_interval_ns.store(0, std::memory_order_relaxed);
    }

private:
    void Handshake(HLERequestContext& ctx) {
        TipcHandshake(ctx, "nx2:vi2");
    }

    // 251(u64 layer token, u64 display name). The pictures nn::vi presents on its "cpyrght" display
    // are the game's copyright notice, which the console adds to screenshots and never shows.
    void AttachLayer(HLERequestContext& ctx) {
        constexpr u64 CopyrightDisplayName = 0x0074686772797063ULL; // "cpyrght"
        const auto* const w = ctx.CommandBuffer();
        const u64 layer = u64{w[2]} | (u64{w[3]} << 32);
        const u64 display = u64{w[4]} | (u64{w[5]} << 32);
        if (display == CopyrightDisplayName) {
            m_copyright_layers.insert(layer);
        } else {
            m_copyright_layers.erase(layer);
        }
        StubReplyZeroed(ctx);
    }

    std::set<u64> m_copyright_layers;

    // 229(u64 client token, u32 slot, u32 image, ...fences): result, u64 mask of buffer slots the
    // client may acquire next (changes.patch's default mask is 0x7fff), then the presented
    // buffer's release fence (~syncpoint, 0, value, 0), or four zero words when it is free now.
    void PresentClientBuffer(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        if (m_copyright_layers.contains(u64{w[2]} | (u64{w[3]} << 32))) {
            CancelClientBuffer(ctx);
            return;
        }
        ++m_presents;
        if (Kernel::Nx2ThreadStats::g_enabled) {
            Kernel::Nx2ThreadStats::OnPresent(&ctx.GetThread());
        }
        if (Common::DkbFrameTrace::Enabled()) {
            m_vsync->trace_present.store(m_presents, std::memory_order_relaxed);
        }
        Core::RecordGuestPresent();
        if (m_presents <= 4 || (m_presents % 600) == 0) {
            LOG_INFO(Service, "nx2:vi2 229 present #{} token={:#x} slot={} image={}", m_presents,
                     u64{w[2]} | (u64{w[3]} << 32), w[4], w[5]);
        }
        // Wait for this frame's fence, so the game doesn't write the next frame's data (constant
        // buffers holding texture handles, vertex data, Pokopia's glyph atlas) while the GPU
        // thread still reads this frame's. But title 1's GPU waits on semaphores its CPU releases
        // only after this present returns: while a channel stays suspended on one, wait for the
        // previous frame's fence instead and let the game prepare frame N+1 meanwhile (waiting
        // for this frame there cost 8-56 ms of every 34-105 ms frame, or never finished).
        // EDEN_NX2_FRAMES_AHEAD=1 always waits for the previous frame, =0 always for this one.
        static const int frames_ahead_setting = [] {
            const char* value = std::getenv("EDEN_NX2_FRAMES_AHEAD");
            return value == nullptr ? -1 : value[0] == '1' ? 1 : 0;
        }();
        // Per-title defaults (Nx2FramesAhead). Title 1 runs ahead without the problems listed
        // there.
        const u64 app_program_id = system.GetApplicationProcessProgramID();
        const bool release_paced = Nx2ReleasePaced(app_program_id);
        const int frames_ahead = frames_ahead_setting == -1 && release_paced
                                     ? 0
                                     : Nx2FramesAhead(frames_ahead_setting, app_program_id);
        const bool ahead_wait_yields = Nx2AheadWaitYields(frames_ahead_setting, app_program_id);
        m_patient_waits = Nx2PatientPresent(app_program_id);
        const auto entered = std::chrono::steady_clock::now();
        m_present_start = entered;
        static const bool fence_trace = [] {
            const char* value = std::getenv("EDEN_NX2_PRESENT_FENCE_TRACE");
            return value != nullptr && value[0] == '1';
        }();
        std::shared_ptr<TracedPresent> traced;
        if (fence_trace) {
            traced = TracePresentFence(~w[22], w[24], entered);
        }
        const bool auto_reached = frames_ahead == -1 && WaitForFrame(~w[22], w[24], true);
        if (frames_ahead == 1 || (frames_ahead == -1 && !auto_reached)) {
            LOG_DEBUG(Service, "nx2:vi2 present #{} fence ({}, {:#x}), waiting for ({}, {:#x}); now {:#x}",
                      m_presents, ~w[22], w[24], m_previous_fence_id, m_previous_fence_value,
                      ~w[22] < 192 ? system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(~w[22]) : 0U);
            // With EDEN_NX2_FRAMES_AHEAD=1, only run a frame ahead while the GPU keeps up. With
            // the previous frame still on the GPU here, the GPU is the limit and running ahead
            // gains nothing; and Splatoon Raiders, which reuses its command memory as if the GPU
            // were at most a frame behind, rewrote command lists Eden had not read yet (misread
            // commands, then crashes, with a slow GPU). Wait for this frame too then. Not when a
            // suspended channel brought us here: this frame can't finish before the present
            // returns.
            const bool gpu_behind = frames_ahead == 1 && m_previous_fence_id < 192 &&
                                    !system.Host1x().GetSyncpointManager().IsReadyGuest(
                                        m_previous_fence_id, m_previous_fence_value);
            WaitForFrame(m_previous_fence_id, m_previous_fence_value);
            if (gpu_behind) {
                WaitForFrame(~w[22], w[24], ahead_wait_yields);
            }
        } else if (frames_ahead == 0) {
            WaitForFrame(~w[22], w[24]);
        }
        m_previous_fence_id = ~w[22];
        m_previous_fence_value = w[24];
        const auto waited = std::chrono::steady_clock::now();
        const auto pacing = PresentInterval(w[12], ctx.GetThread().GetOwnerProcess());
        // With this frame's fence reached, return before its deadline and release the buffer
        // through a fence instead. Not on a wait that can return with the frame unfinished, and
        // not with timestamp recorders, which record after the pacing as before (a release-paced
        // title records the release's deadline instead). Single-core keeps the blocking path and
        // its tick-based speed limiter.
        const bool queueable =
            system.IsMulticore() && frames_ahead == 0 && (release_paced || (w[18] & 0xf) == 0) &&
            !(pacing && pacing->fe_dynamic) &&
            (~w[22] >= 192 ||
             system.Host1x().GetSyncpointManager().IsReadyGuest(~w[22], w[24]));
        std::optional<Nx2PresentReleases::Release> release;
        std::chrono::steady_clock::time_point hold_until{};
        if (queueable) {
            release = QueueRelease(pacing, !release_paced, hold_until);
        }
        if (!Composite(w[5], ~w[22], w[24], w[7], w[8],
                       release ? release->on_composited : std::function<void()>{}) &&
            release) {
            // Nothing will read the image.
            release->on_composited();
        }
        const auto composited = std::chrono::steady_clock::now();
        if (!release) {
            PaceToVblank(pacing);
        } else if (composited < hold_until) {
            SleepFor(std::chrono::duration_cast<std::chrono::nanoseconds>(hold_until - composited));
        }
        const auto paced = std::chrono::steady_clock::now();
        if (const u32 recorder = w[18] & 0xf; recorder != 0) {
            // A queued present is shown when its release is due, not when it returns.
            auto& timing = system.CoreTiming();
            const auto shown_in = release ? release->deadline - timing.GetGlobalTimeNs()
                                          : std::chrono::nanoseconds{0};
            m_recorded_ticks[recorder - 1] = timing.GetClockTicksIn(shown_in);
        }
        if (const auto* const process = system.ApplicationProcess(); process != nullptr) {
            UpdateFrameInterval(*process, entered);
        }
        if (traced) {
            FinishPresentFence(*traced, frames_ahead == -1 && !auto_reached, paced);
        }
        if (Common::DkbFrameTrace::Enabled()) {
            const auto ms = [](auto duration) {
                return std::chrono::duration<double, std::milli>(duration).count();
            };
            if (m_frame_trace.rate.Ready(paced)) {
                LOG_INFO(Service,
                         "DKB frame present={} word12={:#x} requested_interval={} "
                         "requested_hz={} effective_interval={} effective_hz={} forced_interval={} "
                         "speed_limit={} speed_percent={} switches={} last_switch={:#x}->{:#x} "
                         "cpu_frame_wall_ms={:.3f} cpu_present_wall_ms={:.3f} fence_wall_ms={:.3f} "
                         "composite_wall_ms={:.3f} target_ms={:.3f} sleep_requested_ms={:.3f} "
                         "sleep_actual_wall_ms={:.3f} pace_wall_ms={:.3f} deadline_reset={}",
                         m_presents, w[12], w[12] >> 16, w[12] & 0xffff,
                         m_frame_trace.interval, m_frame_trace.refresh, m_frame_trace.forced,
                         Settings::SpeedLimitEnabled(), Settings::SpeedLimit(),
                         m_frame_trace.switches, m_frame_trace.switch_from,
                         m_frame_trace.switch_to,
                         m_frame_trace.last_present == std::chrono::steady_clock::time_point{}
                             ? -1.0 : ms(entered - m_frame_trace.last_present),
                         ms(paced - entered), ms(waited - entered), ms(composited - waited),
                         m_frame_trace.target_ms, m_frame_trace.sleep_requested_ms,
                         m_frame_trace.sleep_actual_ms, ms(paced - composited),
                         m_frame_trace.deadline_reset);
                m_frame_trace.switches = 0;
            }
            m_frame_trace.last_present = entered;
        }
        // Where each frame's time goes on the present thread, averaged per 600 presents: the
        // game is blocked here while Eden's GPU thread catches up (fence) and composites.
        {
            using us = std::chrono::microseconds;
            // long long like the stats: microseconds::rep is long on Linux (std::max needs one type).
            const auto to_us = [](auto d) -> long long {
                return std::chrono::duration_cast<us>(d).count();
            };
            m_stats.fence_us += to_us(waited - entered);
            m_stats.composite_us += to_us(composited - waited);
            m_stats.pace_us += to_us(paced - composited);
            m_stats.max_fence_us = (std::max<long long>)(m_stats.max_fence_us, static_cast<long long>(to_us(waited - entered)));
            // Counted at the reply: the game gets its buffers back with this frame unfinished.
            if (const u32 fence_id = ~w[22]; fence_id < 192 &&
                !system.Host1x().GetSyncpointManager().IsReadyGuest(fence_id, w[24])) {
                ++m_stats.ran_ahead;
            }
            if (m_stats.last_present != std::chrono::steady_clock::time_point{}) {
                const auto elapsed = entered - m_stats.last_present;
                if (pacing && !pacing->capped) {
                    Common::ADPF::ReportFrameInterval(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed),
                        pacing->interval);
                }
                const long long frame = to_us(elapsed);
                m_stats.frame_us += frame;
                m_stats.max_frame_us = (std::max)(m_stats.max_frame_us, frame);
                m_stats.hitches += frame > 100'000 ? 1 : 0;
                // Requested guest duration per present (handling mixed-rate and mid-window
                // transitions): against actual frame time, its speed vs real time.
                const u32 asked_vblanks = std::clamp<u32>(w[12] >> 16, 1, 4);
                const u32 asked_refresh =
                    (w[12] & 0xffff) >= 30 && (w[12] & 0xffff) <= 240 ? (w[12] & 0xffff) : 60U;
                m_stats.vblanks += asked_vblanks;
                m_stats.requested_us += Nx2RequestedFrameDurationUs(asked_vblanks, asked_refresh);
            }
            m_stats.last_present = entered;
            if (++m_stats.presents == 600) {
                LOG_INFO(Service,
                         "nx2:vi2 last 600 presents: frame {} us (max {}, {} over 100 ms), "
                         "blocked on the GPU fence {} us (max {}), composite {} us, vblank "
                         "pacing {} us, {} ran a frame ahead, {} vblanks asked ({}% of real "
                         "time, display {} Hz)",
                         m_stats.frame_us / 599, m_stats.max_frame_us, m_stats.hitches,
                         m_stats.fence_us / 600, m_stats.max_fence_us, m_stats.composite_us / 600,
                         m_stats.pace_us / 600, m_stats.ran_ahead, m_stats.vblanks,
                         Nx2RealTimeSpeedPercent(m_stats.requested_us, m_stats.frame_us),
                         m_active_display_hz);
                m_stats = {.last_present = entered};
            }
        }
        constexpr u64 AvailableSlots = 0x7fff;
        TipcReplyWords(ctx, {static_cast<u32>(AvailableSlots),
                             static_cast<u32>(AvailableSlots >> 32),
                             release ? ~release->id : 0U, 0, release ? release->value : 0U, 0});
    }

    struct PresentPacing {
        std::chrono::nanoseconds interval;
        bool capped; ///< #2178's cap for an otherwise unpaced game
        bool fe_dynamic{}; ///< hold to m_fe_target.release (Fortune's Weave dynamic FPS)
    };

    /**
     * Queues this present's release fence in place of holding it until its deadline: the buffer is
     * released once the deadline has passed and the renderer composited it. With `hold`, a present
     * still holds until the previous release's deadline (`hold_until`), so a game cycling any number
     * of buffer slots stays at most one frame ahead of the pacing. Returns nothing to keep the
     * blocking path: under #2178's cap, which holds every present, or when no release can be
     * queued.
     */
    std::optional<Nx2PresentReleases::Release> QueueRelease(
        const std::optional<PresentPacing>& pacing, bool hold,
        std::chrono::steady_clock::time_point& hold_until) {
        if (pacing && pacing->capped) {
            return std::nullopt;
        }
        if (!m_releases) {
            m_releases.emplace(
                system.CoreTiming(), system.Host1x().GetSyncpointManager(),
                [this]() -> std::optional<u32> {
                    const auto service =
                        system.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv", false);
                    if (!service) {
                        return std::nullopt;
                    }
                    m_release_module = service->GetModule();
                    return m_release_module->GetContainer().GetSyncpointManager()
                        .TryAllocateSyncpoint(true);
                },
                [this](u32 id) {
                    m_release_module->GetContainer().GetSyncpointManager().FreeSyncpoint(id);
                });
        }
        hold_until = std::chrono::steady_clock::now() +
                     (hold ? m_releases->RunAhead() : std::chrono::nanoseconds{0});
        // Deadlines keep the pacer's interval and catch-up; CoreTiming has another epoch, so the
        // queue gets the time left.
        Nx2PresentPacer pacer{m_present_pacer};
        std::chrono::nanoseconds wait{};
        bool reset = false;
        if (pacing) {
            const auto now = std::chrono::steady_clock::now();
            const auto step = pacer.Advance(now, pacing->interval);
            wait = std::chrono::duration_cast<std::chrono::nanoseconds>(step.deadline - now);
            reset = step.reset;
        }
        auto release = m_releases->Queue(wait);
        if (release) {
            m_present_pacer = pacer;
            if (Common::DkbFrameTrace::Enabled()) {
                m_frame_trace.deadline_reset = reset;
            }
        }
        return release;
    }

    // Release fences of queued presents; m_release_module holds the nvdrv allocator of their
    // syncpoint.
    std::shared_ptr<Nvidia::Module> m_release_module;
    std::optional<Nx2PresentReleases> m_releases;

    // The console's compositor frees a buffer only once its frame's GPU fence has passed, which
    // is what keeps a game from running ahead of the GPU. This reply reports every buffer free or
    // releases it once composited, so pace the game here instead: wait (bounded, in case the GPU
    // waits on the CPU) until Eden's GPU thread has processed the frame. Otherwise the game laps
    // the GPU thread and rewrites command memory it hasn't read yet.
    u32 m_wait_timeouts{};
    u32 m_long_waits{};
    bool m_patient_waits{};
    std::chrono::steady_clock::time_point m_present_start{};
    struct PresentStats {
        long long frame_us{}, fence_us{}, composite_us{}, pace_us{}, max_fence_us{};
        long long max_frame_us{}, hitches{}, vblanks{}, requested_us{};
        u32 presents{}, ran_ahead{};
        std::chrono::steady_clock::time_point last_present{};
    } m_stats{};
    u32 m_previous_fence_id{~0U}; // none yet (WaitForFrame ignores ids >= 192)
    u32 m_previous_fence_value{};

    // The console flips one frame per 60 Hz vblank and keeps the rest queued, so a game can't
    // present faster than that. Every slot is reported free here: hold each present until the
    // next vblank instead (title 4 ran at up to 160 fps, its timing and audio with it).
    Nx2PresentPacer m_present_pacer;
    bool m_present_online_locked{};
    bool m_unpaced_cap_logged{};
    u64 m_swap_word{};

    Nx2FrameInterval::MkwFrameMode m_mkw;

    Nx2FrameInterval::Controller m_frame_interval;
    std::optional<u32> m_game_frame_interval; ///< The game's value while Eden owns the interval
    u32 m_frame_interval_presents{};
    u32 m_frame_interval_at_two{};
    u32 m_frame_interval_probes{};
    bool m_frame_interval_locked{};

    /// Hyrule Warriors with hyrule_dynamic_fps: 30 fps (the split-screen interval) while 60 can't
    /// be held, so slowdowns don't slow the game down; with hyrule_30fps: always 30 fps. Hands the
    /// game's own value back when both are off.
    void UpdateFrameInterval(const Kernel::KProcess& process,
                             std::chrono::steady_clock::time_point now) {
        const u64 address = process.GetFrameIntervalAddress();
        if (address == 0) {
            return;
        }
        auto& memory = system.ApplicationMemory();
        const u64 source = process.GetFrameIntervalSourceAddress();
        const bool locked = Settings::values.hyrule_30fps.GetValue();
        if (!locked && !Settings::values.hyrule_dynamic_fps.GetValue()) {
            if (m_game_frame_interval) {
                memory.Write32(source, *m_game_frame_interval);
                memory.Write32(address, *m_game_frame_interval);
                m_game_frame_interval.reset();
                m_frame_interval = {};
            }
            m_frame_interval_locked = false;
            return;
        }
        if (!m_game_frame_interval) {
            m_game_frame_interval = memory.Read32(source);
        }
        if (locked) {
            if (!std::exchange(m_frame_interval_locked, true)) {
                LOG_INFO(Service, "Hyrule Warriors: 30 FPS mode");
                m_frame_interval = {};
            }
            if (memory.Read32(address) != 2 || memory.Read32(source) != 2) {
                memory.Write32(source, 2);
                memory.Write32(address, 2);
            }
            return;
        }
        m_frame_interval_locked = false;
        const u32 speed = Settings::SpeedLimitEnabled() ? Settings::SpeedLimit() : 100;
        const Nx2FrameInterval::Controller::Duration nominal{1000.0 / 60.0 * 100.0 /
                                                             (speed == 0 ? 100 : speed)};
        const u32 previous = m_frame_interval.Interval();
        const u32 interval = m_frame_interval.Update(now, nominal);
        if (interval != previous) {
            LOG_DEBUG(Service, "nx2:vi2 present #{}: Hyrule Warriors frame interval {} -> {}",
                      m_presents, previous, interval);
            m_frame_interval_probes += previous == 2 ? 1 : 0;
        }
        m_frame_interval_at_two += interval == 2 ? 1 : 0;
        if (++m_frame_interval_presents == 600) {
            LOG_INFO(Service, "Hyrule Warriors dynamic FPS: {} of the last 600 presents at 30 fps, "
                              "{} tries at 60",
                     m_frame_interval_at_two, m_frame_interval_probes);
            m_frame_interval_presents = m_frame_interval_at_two = m_frame_interval_probes = 0;
        }
        if (memory.Read32(address) != interval || memory.Read32(source) != interval) {
            memory.Write32(source, interval);
            memory.Write32(address, interval);
        }
    }

    // Fire Emblem: Fortune's Weave's target frame rate (loader/nso.cpp). The game steps its logic
    // by 60 / target and presents at display / target, so 60 makes gameplay run at 60 fps with its
    // normal speed. The game sets 60 for the title and menus and 30 where gameplay starts. While
    // 60 can't be held, the fallback doubles the step to keep normal speed at 30 fps.
    // The game writes the field itself when it changes modes, so the value it wrote
    // is kept and put back when the mode is turned off.
    struct FortuneWeaveTarget {
        // Fortune's Weave's logic runs at the step the target gives it, so a frame rate that is
        // 10-17% short is a 10-17% slowdown. This turn-based game prefers normal speed, so the
        // controller drops at 1.12 (about 53.5 fps), the same line its probes must stay under,
        // rather than Hyrule's 1.2 (50 fps) band. At 30 the game presents every second vblank
        // and steps 2.0, so it keeps normal speed.
        Nx2FrameInterval::Controller controller{1.12};
        std::optional<u32> game_value;
        u32 last{};
        bool enabled{};
        u32 presents{};
        u32 at_thirty{};
        u32 probes{};
        // Dynamic FPS (fe_dynamic_fps, nx2_fe_dynamic.h)
        Loader::FpsTarget::Forced mode{}; ///< the mode the targets were chosen for
        bool restore_pending{}; ///< turned off; the game's value goes back once its object is valid
        std::optional<Nx2FeDynamic::Controller> dynamic;
        std::optional<std::chrono::steady_clock::time_point> release; ///< hold this present until
        std::chrono::nanoseconds hold{};
        u64 target_sum{};
        u32 target_min{}, target_max{};
        // The patched talk window's characters for the next frame (loader/fps_target.h)
        Loader::FpsTarget::TalkTextCarry talk;
    } m_fe_target;

    /// What the patched talk window's word (KProcess::GetTalkTextWordAddress) holds. Kept apart
    /// from m_fe_target, which turning the mode off resets. Unwritten: not known, since an earlier
    /// session of the same process can have left any value there, so the next write happens.
    static constexpr u32 TalkWordUnwritten = ~u32{0};
    struct {
        u64 address{};
        u32 chars{TalkWordUnwritten};
    } m_fe_talk_word;

    void WriteFortuneWeaveTalkText(const Kernel::KProcess& process, u32 chars) {
        const u64 address = process.GetTalkTextWordAddress();
        if (address == 0) {
            return;
        }
        if (address != m_fe_talk_word.address) {
            // A new process, or the first write of this session.
            m_fe_talk_word = {.address = address, .chars = TalkWordUnwritten};
        }
        if (chars == m_fe_talk_word.chars) {
            return;
        }
        auto& memory = system.ApplicationMemory();
        if (!memory.IsValidVirtualAddressRange(address, sizeof(u32))) {
            return;
        }
        memory.Write32(address, chars);
        m_fe_talk_word.chars = chars;
    }

    /// Beyond the 60 FPS mode: fe_dynamic_fps, or EDEN_NX2_FE_TARGET for testing, as far as the
    /// loader's patches, the FPS limit and the online speed lock allow (top 0: the 60 FPS mode).
    static Loader::FpsTarget::Forced FortuneWeaveMode(const Kernel::KProcess& process) {
        return Nx2FortuneWeave::Of(&process).Mode(Settings::OnlineSpeedLocked());
    }

    /// EDEN_NX2_FE_SWING=<period ms>:<fps>, a test of the dynamic mode (period 0: off).
    static std::pair<s64, u32> FortuneWeaveSwing() {
        static const std::pair<s64, u32> swing = [] {
            const char* text = std::getenv("EDEN_NX2_FE_SWING");
            if (text == nullptr) {
                return std::pair<s64, u32>{0, 0};
            }
            char* end = nullptr;
            const s64 period = std::strtoll(text, &end, 10);
            const u32 fps = end != nullptr && *end == ':'
                                ? static_cast<u32>(std::strtoul(end + 1, nullptr, 10))
                                : 0U;
            return period > 0 && fps >= 10 ? std::pair<s64, u32>{period, fps}
                                           : std::pair<s64, u32>{0, 0};
        }();
        return swing;
    }

    void UpdateFortuneWeaveFrameTarget(const Kernel::KProcess& process,
                                       Nx2FrameInterval::Controller::Clock::time_point now) {
        // Only a fresh dynamic step can pace this present. If the lookup fails, let the
        // ordinary limiter run and keep the saved game value for a later restore.
        m_fe_target.release.reset();
        const auto mode = FortuneWeaveMode(process);
        const bool enabled = Settings::values.fe_60fps.GetValue() || mode.top != 0;
        if (mode.top <= 60) {
            // Not above 60 (off, the 60 FPS mode, or capped by the loader, the FPS limit or the
            // online speed lock): the talk window back to the game's 3 characters a frame now,
            // before the game's object is looked up, which can be unavailable.
            m_fe_target.talk = {};
            WriteFortuneWeaveTalkText(process, Loader::FpsTarget::TalkText::PerFrame);
        }
        if (!enabled && m_fe_target.enabled) {
            // Off: stop pacing now, even while the game's object is unavailable. Putting the
            // game's value back waits for the object (restore_pending).
            FortuneWeaveTarget off{};
            off.game_value = m_fe_target.game_value;
            off.last = m_fe_target.last;
            off.restore_pending = true;
            m_fe_target = std::move(off);
            LOG_INFO(Service, "nx2:vi2 Fire Emblem: Fortune's Weave 60 FPS mode off");
        }
        if (!enabled && !m_fe_target.restore_pending) {
            return;
        }
        const u64 global = process.GetFrameTargetAddress();
        if (global == 0) {
            return;
        }
        auto& memory = system.ApplicationMemory();
        if (!memory.IsValidVirtualAddressRange(global, sizeof(u64))) {
            return;
        }
        const u64 object = memory.Read64(global);
        if (object == 0) {
            return;
        }
        const u64 address = object + process.GetFrameTargetField();
        if (address < object || !memory.IsValidVirtualAddressRange(address, sizeof(u32))) {
            return;
        }

        const u32 current = memory.Read32(address);
        const auto sane = [](u32 value) { return value != 0 && value <= 1000; };
        if (m_fe_target.last == 0) {
            if (sane(current)) {
                m_fe_target.game_value = current;
            }
        } else if (current != m_fe_target.last && sane(current)) {
            // The game wrote its own value since the last present (a mode change).
            m_fe_target.game_value = current;
        }

        if (!enabled) {
            // Put back the value the game last wrote: gameplay's 30, or a menu's 60 that the
            // fallback had replaced with 30. Leave a value the game did not use.
            const u32 restore = m_fe_target.game_value.value_or(0);
            if (restore != 0 && current != restore) {
                memory.Write32(address, restore);
            }
            m_fe_target = {};
            return;
        }
        const u32 top = mode.top != 0 ? mode.top : 60;
        const u32 low = mode.top != 0 ? mode.fallback : 30;
        // The mode can change while the game runs (the settings, the FPS limit, the online speed
        // lock). Start the new range without the previous fallback or its probe deadline.
        const bool changed = m_fe_target.enabled && m_fe_target.mode != mode;
        m_fe_target.restore_pending = false;
        if (!std::exchange(m_fe_target.enabled, true) || changed) {
            m_fe_target.mode = mode;
            m_fe_target.controller.Reset();
            m_fe_target.dynamic.reset();
            // A new 600-present statistics window for the new mode.
            m_fe_target.target_sum = 0;
            m_fe_target.target_min = m_fe_target.target_max = 0;
            m_fe_target.presents = m_fe_target.at_thirty = m_fe_target.probes = 0;
            if (mode.dynamic) {
                LOG_INFO(Service,
                         "nx2:vi2 Fire Emblem: Fortune's Weave dynamic FPS mode on ({} to {} fps)",
                         low, top);
            } else {
                LOG_INFO(Service, "nx2:vi2 Fire Emblem: Fortune's Weave {} FPS mode on", top);
            }
            const auto requested = Loader::FpsTarget::Mode(Settings::values.fe_dynamic_fps.GetValue());
            if (requested.top > top) {
                LOG_INFO(Service,
                         "nx2:vi2 Fire Emblem: Fortune's Weave: {} fps asked for, at most {}: {}",
                         requested.top, top,
                         Settings::OnlineSpeedLocked() ? "the online speed lock"
                         : requested.top > 60 && top <= 60 && !process.IsFrameTargetAbove60Patched()
                             ? "the loader did not apply its result list and talk text patches"
                             : "the FPS limit");
            }
            const u32 vsync_hz =
                Nx2FortuneWeave::Of(&process).VsyncRateHz(Settings::OnlineSpeedLocked());
            if (top > vsync_hz) {
                LOG_WARNING(Service,
                            "nx2:vi2 Fire Emblem: Fortune's Weave {} FPS needs a vsync rate of at "
                            "least {} Hz, it is {} Hz (EDEN_NX2_VSYNC_HZ): the game runs slow",
                            top, top, vsync_hz);
            }
        }

        u32 target = top;
        if (mode.dynamic) {
            // The target follows the paced rate, and each present is held to its release
            // (PaceToVblank).
            if (!m_fe_target.dynamic) {
                m_fe_target.dynamic.emplace(mode.fallback, mode.top);
            }
            const auto step = m_fe_target.dynamic->Update(
                std::chrono::duration<double, std::milli>(now.time_since_epoch()).count());
            target = step.target;
            m_fe_target.release = Nx2FrameInterval::Controller::Clock::time_point{
                std::chrono::duration_cast<Nx2FrameInterval::Controller::Clock::duration>(
                    std::chrono::duration<double, std::milli>(step.release_ms))};
            m_fe_target.hold = std::chrono::nanoseconds{static_cast<s64>(step.hold_ms * 1e6)};
            m_fe_target.target_sum += target;
            m_fe_target.target_min =
                m_fe_target.target_min == 0 ? target : (std::min)(m_fe_target.target_min, target);
            m_fe_target.target_max = (std::max)(m_fe_target.target_max, target);
        } else {
            const u32 speed =
                Settings::values.use_speed_limit.GetValue() ? Settings::SpeedLimit() : 100;
            // A frame at the top rate; at the fallback rate the game steps further per frame.
            const Nx2FrameInterval::Controller::Duration nominal{1000.0 / top * 100.0 /
                                                                 (speed == 0 ? 100 : speed)};
            const u32 previous = m_fe_target.controller.Interval();
            const u32 interval = m_fe_target.controller.Update(now, nominal);
            if (interval != previous) {
                LOG_DEBUG(Service,
                          "nx2:vi2 present #{}: Fire Emblem: Fortune's Weave target {} -> {} fps",
                          m_presents, previous == 1 ? top : low, interval == 1 ? top : low);
                m_fe_target.probes += previous == 2 ? 1 : 0;
            }
            // The controller's 1 is the top rate (60), its 2 the fallback rate (30).
            target = interval == 1 ? top : low;
        }
        // Never above the mode's top: above 60 only with the loader's result list patch, and
        // never above the FPS limit (Loader::FpsTarget::Limit).
        target = (std::min)(target, top);
        m_fe_target.at_thirty += target < top ? 1 : 0;
        if (++m_fe_target.presents == 600) {
            if (mode.dynamic) {
                LOG_INFO(Service,
                         "Fire Emblem: Fortune's Weave dynamic FPS: last 600 presents target mean "
                         "{:.1f} (min {}, max {}), paced at {:.1f} fps, carried error {:.2f} ms, "
                         "unpaid since start {:.1f} ms",
                         static_cast<double>(m_fe_target.target_sum) / 600.0,
                         m_fe_target.target_min, m_fe_target.target_max,
                         m_fe_target.dynamic->Rate(), m_fe_target.dynamic->ErrorMs(),
                         m_fe_target.dynamic->DroppedMs());
            } else {
                LOG_INFO(Service,
                         "Fire Emblem: Fortune's Weave {} FPS: {} of the last 600 presents at {} "
                         "fps, {} tries at {}",
                         top, m_fe_target.at_thirty, low, m_fe_target.probes, top);
            }
            m_fe_target.target_sum = 0;
            m_fe_target.target_min = m_fe_target.target_max = 0;
            m_fe_target.presents = m_fe_target.at_thirty = m_fe_target.probes = 0;
        }
        // The talk window's share of 180 characters a second for the frame this target is for
        // while the mode goes above 60, else the game's 3.
        WriteFortuneWeaveTalkText(process,
                                  Loader::FpsTarget::TalkTextFor(m_fe_target.talk, mode, target));
        if (current != target) {
            memory.Write32(address, target);
            LOG_DEBUG(Service,
                      "nx2:vi2 present #{}: Fire Emblem: Fortune's Weave target frame rate {} -> "
                      "{}",
                      m_presents, current, target);
        }
        m_fe_target.last = target;
    }

    struct FrameTrace {
        Common::DkbFrameTrace::RateLimit rate;
        std::chrono::steady_clock::time_point last_present{};
        std::optional<u32> previous_word;
        u64 switches{};
        u32 switch_from{}, switch_to{}, interval{}, refresh{}, forced{};
        double target_ms{}, sleep_requested_ms{}, sleep_actual_ms{};
        bool deadline_reset{};
    } m_frame_trace;

    /// EDEN_NX2_PRESENT_FENCE_TRACE: a present's fence from the present's entry until the GPU
    /// thread reaches it. The guest action that notes it keeps it alive.
    struct TracedPresent {
        u8 kind{};
        u32 fence_id{};
        Tegra::Host1x::SyncpointManager::ActionHandle action{};
        std::chrono::steady_clock::time_point entered{}, returned{};
        std::atomic<std::chrono::steady_clock::rep> reached{}; ///< 0 until reached
    };
    struct FenceTrace {
        /// At the present's entry: the fence is reached; the guest has submitted the increment
        /// that reaches it (nvdrv's syncpoint max is at or past it); it has not; nvdrv has no such
        /// syncpoint; the present has no fence.
        enum Kind : u8 { Reached, Submitted, Beyond, Unallocated, NoFence, Count };
        std::deque<std::shared_ptr<TracedPresent>> pending;
        std::array<u32, Kind::Count> presents{}, suspended{}, gave_up{}, timed{};
        std::array<double, Kind::Count> total_ms{}, max_ms{};
        double after_return_ms{};
        u32 after_return{};
        u32 window{};
        u32 last_id{}, last_value{}, last_guest{}, last_max{};
    } m_fence_trace;

    std::shared_ptr<TracedPresent> TracePresentFence(u32 fence_id, u32 fence_value,
                                                     std::chrono::steady_clock::time_point entered) {
        using Clock = std::chrono::steady_clock;
        using Kind = FenceTrace::Kind;
        auto& trace = m_fence_trace;
        const auto ms = [](Clock::duration duration) {
            return std::chrono::duration<double, std::milli>(duration).count();
        };
        // Earlier presents whose fence was reached since.
        std::erase_if(trace.pending, [&](const std::shared_ptr<TracedPresent>& present) {
            const auto reached = present->reached.load(std::memory_order_acquire);
            if (reached == 0) {
                return false;
            }
            const Clock::time_point reached_at{Clock::duration{reached}};
            const double wait_ms = ms(reached_at - present->entered);
            ++trace.timed[present->kind];
            trace.total_ms[present->kind] += wait_ms;
            trace.max_ms[present->kind] = (std::max)(trace.max_ms[present->kind], wait_ms);
            if (reached_at > present->returned) {
                trace.after_return_ms += ms(reached_at - present->returned);
                ++trace.after_return;
            }
            return true;
        });
        auto present = std::make_shared<TracedPresent>();
        present->entered = entered;
        Kind kind = Kind::NoFence;
        if (fence_id < 192) {
            auto& syncpoints = system.Host1x().GetSyncpointManager();
            auto& nvdrv = system.ServiceManager()
                              .GetService<Nvidia::NVDRV>("nvdrv", true)
                              ->GetModule()
                              ->GetContainer()
                              .GetSyncpointManager();
            const bool allocated = nvdrv.IsSyncpointAllocated(fence_id);
            const u32 submitted = allocated ? nvdrv.PeekSyncpointMaxValue(fence_id) : 0;
            if (syncpoints.IsReadyGuest(fence_id, fence_value)) {
                kind = Kind::Reached;
            } else if (!allocated) {
                kind = Kind::Unallocated;
            } else {
                kind = static_cast<s32>(fence_value - submitted) <= 0 ? Kind::Submitted
                                                                       : Kind::Beyond;
            }
            trace.last_id = fence_id;
            trace.last_value = fence_value;
            trace.last_guest = syncpoints.GetGuestSyncpointValue(fence_id);
            trace.last_max = submitted;
            if (kind != Kind::Reached) {
                present->fence_id = fence_id;
                present->action =
                    syncpoints.RegisterGuestAction(fence_id, fence_value, [present] {
                        present->reached.store(Clock::now().time_since_epoch().count(),
                                               std::memory_order_release);
                    });
                trace.pending.push_back(present);
                if (trace.pending.size() > 64) {
                    // A fence that is never reached keeps its action registered otherwise.
                    const auto& dropped = trace.pending.front();
                    syncpoints.DeregisterGuestAction(dropped->fence_id, dropped->action);
                    trace.pending.pop_front();
                }
            }
        }
        present->kind = kind;
        ++trace.presents[kind];
        trace.suspended[kind] += system.GPU().HasSuspendedChannels() ? 1 : 0;
        return present;
    }

    void FinishPresentFence(TracedPresent& present, bool gave_up,
                            std::chrono::steady_clock::time_point returned) {
        using Kind = FenceTrace::Kind;
        auto& trace = m_fence_trace;
        present.returned = returned;
        trace.gave_up[present.kind] += gave_up ? 1 : 0;
        if (++trace.window < 600) {
            return;
        }
        static constexpr std::array<const char*, Kind::Count> names{
            "reached at entry", "submitted", "beyond submitted", "not allocated in nvdrv",
            "no fence"};
        std::string kinds;
        for (size_t i = 0; i < Kind::Count; ++i) {
            kinds += fmt::format(
                "{} {} {} ({} with a suspended channel, {} auto waits gave up, reached in {:.2f} "
                "ms mean, {:.2f} max over {})",
                i == 0 ? "" : ",", names[i], trace.presents[i], trace.suspended[i],
                trace.gave_up[i], trace.timed[i] == 0 ? 0.0 : trace.total_ms[i] / trace.timed[i],
                trace.max_ms[i], trace.timed[i]);
        }
        LOG_INFO(Service,
                 "nx2:vi2 present fences, last 600 presents:{}; reached after the present "
                 "returned: {} presents, {:.2f} ms mean; last fence ({}, {:#x}) guest {:#x} nvdrv "
                 "max {:#x}",
                 kinds, trace.after_return,
                 trace.after_return == 0 ? 0.0 : trace.after_return_ms / trace.after_return,
                 trace.last_id, trace.last_value, trace.last_guest, trace.last_max);
        trace = {.pending = std::move(trace.pending)};
    }

    /**
     * Returns the interval to hold presents to: the vblank the present word asks for, or longer
     * when an FPS limit (the setting, or EDEN_NX2_FPS_LIMIT) is below that rate. Nothing when
     * presents are not paced.
     *
     * Fire Emblem: Fortune's Weave sends 0x1003c during its boot logos and 0x2003c (two vblanks
     * per frame, 30 fps) after; paced at every vblank it ran at double speed.
     * EDEN_NX2_SWAP_INTERVAL=<n> forces the interval.
     *
     * @param timing  Present word 12: (swap interval << 16) | refresh rate.
     * @param process Owning process, for the Mario Kart World dynamic FPS case; may be null.
     */
    std::optional<PresentPacing> PresentInterval(u32 timing, const Kernel::KProcess* process) {
        const bool trace = Common::DkbFrameTrace::Enabled();
        if (trace) {
            if (m_frame_trace.previous_word && *m_frame_trace.previous_word != timing) {
                ++m_frame_trace.switches;
                m_frame_trace.switch_from = *m_frame_trace.previous_word;
                m_frame_trace.switch_to = timing;
            }
            m_frame_trace.previous_word = timing;
            m_frame_trace.target_ms = 0;
            m_frame_trace.sleep_requested_ms = 0;
            m_frame_trace.sleep_actual_ms = 0;
            m_frame_trace.deadline_reset = false;
        }
        static const u32 forced_interval = [] {
            const char* value = std::getenv("EDEN_NX2_SWAP_INTERVAL");
            return value ? static_cast<u32>(std::strtoul(value, nullptr, 10)) : 0U;
        }();
        const bool mkw_dynamic =
            process != nullptr && process->GetProgramId() == Settings::MarioKartWorldProgramId &&
            process->IsMkwDynamicFpsPatchApplied();
        if (process != nullptr && process->GetProgramId() == Settings::MarioKartWorldProgramId) {
            if (const u64 address = process->GetMkwFrameModeAddress(); address != 0) {
                if (const auto mode = m_mkw.Update(std::chrono::steady_clock::now())) {
                    system.ApplicationMemory().Write32(address, *mode);
                    LOG_INFO(Service, "nx2:vi2 Mario Kart World frame mode {} FPS (present #{})",
                             *mode == 1 ? 60 : 30, m_presents);
                }
            }
        }
        if (process != nullptr && process->GetProgramId() == Settings::FortuneWeaveProgramId &&
            process->GetFrameTargetAddress() != 0) {
            // EDEN_NX2_FE_SWING=<period ms>:<fps> (test): every other period the frame takes at
            // least 1/<fps>, as if the game had that much more work, so the rate swings.
            if (const auto swing = FortuneWeaveSwing(); swing.first != 0 && m_fe_target.release) {
                const auto now = std::chrono::steady_clock::now();
                const s64 now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       now.time_since_epoch())
                                       .count();
                const auto until = *m_fe_target.release +
                                   std::chrono::nanoseconds{1'000'000'000LL / swing.second};
                if ((now_ms / swing.first) % 2 == 1 && now < until) {
                    SleepFor(std::chrono::duration_cast<std::chrono::nanoseconds>(until - now));
                }
            }
            UpdateFortuneWeaveFrameTarget(*process, std::chrono::steady_clock::now());
        }
        u32 swap_interval = std::clamp<u32>(timing >> 16, 1, 4);
        if (mkw_dynamic) {
            swap_interval = 1;
        }
        const bool online_locked = Settings::OnlineSpeedLocked();
        if (m_present_online_locked != online_locked) {
            m_present_online_locked = online_locked;
            m_present_pacer = {};
        }
        if (forced_interval != 0 && !online_locked) {
            swap_interval = forced_interval;
        }
        const u32 configured_fps_limit = Nx2ConfiguredFpsLimit();
        const u32 fps_limit = online_locked ? Settings::OnlineFrameRate : configured_fps_limit;
        UpdateDisplayRefreshRate(fps_limit, online_locked);
        const u32 requested_refresh =
            (timing & 0xffff) >= 30 && (timing & 0xffff) <= 240 ? timing & 0xffff : 60;
        const u32 effective_rate =
            (std::min)(requested_refresh / swap_interval, m_active_display_hz);
        if (trace) {
            m_frame_trace.interval = swap_interval;
            m_frame_trace.refresh = requested_refresh;
            m_frame_trace.forced = online_locked ? 0 : forced_interval;
        }
        // The display starts this session's frames (HostVsync) only for a game whose frame rate
        // is unlocked, no faster than the FPS limit. A locked game counts vsync events to time
        // itself, so it keeps the timer's fixed rate.
        const bool frame_rate_unlocked =
            !online_locked && process != nullptr && process->IsFrameRateUnlocked();
        VideoCore::HostVsync::SetPacing(m_vsync.get(), frame_rate_unlocked, fps_limit);
        // With a frame rate limit other than 60 Hz the vsync event already paces the game; holding
        // its swap interval here as well kept it at 60 fps (interval 2 of a 120 Hz event). Only an
        // explicit FPS limit still applies then.
        const auto fe = Nx2FortuneWeave::Of(process);
        const u32 vsync_hz = fe.VsyncRateHz(online_locked);
        const bool timer_paced = vsync_hz != 60;
        // A release-paced title doesn't start its frames on the event: hold it to the event's rate.
        const bool event_rate =
            timer_paced && Nx2ReleasePaced(system.GetApplicationProcessProgramID());
        // Fortune's Weave's modes. The dynamic mode's controller holds each present itself (to the
        // previous release plus its hold, nx2_fe_dynamic.h); PaceToVblank uses that deadline, and
        // its range already stops at the FPS limit (Loader::FpsTarget::Limit). With the vsync
        // event faster than the target written (the 60 FPS mode or a fixed rate on a 120 Hz
        // event, or their 30 fallback), the game's own interval (display 60 / target) can't ask
        // for fewer frames than vsyncs: presents are held to the target, or the game would step
        // that target's distance at every vsync and run fast.
        std::chrono::nanoseconds fe_interval{0};
        const bool fe_on = fe.target && m_fe_target.enabled;
        if (fe_on && m_fe_target.mode.dynamic && m_fe_target.release) {
            Tegra::g_nx2_guest_frame_interval_ns.store(
                static_cast<u64>(m_fe_target.hold.count()), std::memory_order_relaxed);
            return PresentPacing{m_fe_target.hold, false, true};
        }
        if (fe_on && timer_paced && m_fe_target.last != 0 && m_fe_target.last < vsync_hz) {
            fe_interval = std::chrono::nanoseconds{1'000'000'000LL / m_fe_target.last};
        }
        const bool limit_enabled = !timer_paced && Settings::SpeedLimitEnabled();
        const u32 speed = limit_enabled ? Settings::SpeedLimit() : 0;
        const bool speed_limited = speed != 0;
        const u32 unpaced_cap =
            UnpacedFpsCap(frame_rate_unlocked, speed_limited || timer_paced, fps_limit);
        if (unpaced_cap != 0 && !std::exchange(m_unpaced_cap_logged, true)) {
            LOG_INFO(Service,
                     "nx2:vi2 the frame rate is unlocked with neither the speed limit nor an FPS "
                     "limit: presents are held to {} fps, the most its frame step patch is made for",
                     unpaced_cap);
        }
        if (!speed_limited && fps_limit == 0 && unpaced_cap == 0 && !event_rate &&
            fe_interval.count() == 0) {
            Tegra::g_nx2_guest_frame_interval_ns.store(0, std::memory_order_relaxed);
            return std::nullopt;
        }
        const u64 swap_key = (u64{m_active_display_hz} << 32) | timing;
        if (swap_key != std::exchange(m_swap_word, swap_key)) {
            LOG_INFO(Service,
                     "nx2:vi2 present #{} swap interval {} at {} Hz (display {} Hz, target {} fps), "
                     "FPS limit {} (word 12 = {:#x})",
                     m_presents, swap_interval, requested_refresh, m_active_display_hz,
                     effective_rate, fps_limit, timing);
        }
        const auto vblank_interval =
            event_rate    ? std::chrono::nanoseconds{1'000'000'000LL / vsync_hz}
            : timer_paced ? fe_interval
                          : Nx2PacedVblankInterval(swap_interval, requested_refresh,
                                                   m_active_display_hz,
                                                   speed_limited ? speed : 100);
        const auto interval = unpaced_cap != 0
                                  ? std::chrono::nanoseconds{1'000'000'000LL / unpaced_cap}
                                  : PacedInterval(vblank_interval, fps_limit);
        Tegra::g_nx2_guest_frame_interval_ns.store(
            unpaced_cap == 0 ? static_cast<u64>(interval.count()) : 0,
            std::memory_order_relaxed);
        if (trace) {
            m_frame_trace.target_ms = std::chrono::duration<double, std::milli>(interval).count();
        }
        return PresentPacing{interval, unpaced_cap != 0, false};
    }

    /// Holds this present until its deadline from the pacer.
    void PaceToVblank(const std::optional<PresentPacing>& pacing) {
        if (!pacing) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (pacing->fe_dynamic && m_fe_target.release) {
            if (now < *m_fe_target.release) {
                SleepFor(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    *m_fe_target.release - now));
            }
            return;
        }
        const auto step = m_present_pacer.Advance(now, pacing->interval);
        if (Common::DkbFrameTrace::Enabled()) {
            m_frame_trace.deadline_reset = step.reset;
        }
        if (now < step.deadline) {
            SleepFor(std::chrono::duration_cast<std::chrono::nanoseconds>(step.deadline - now));
        }
    }

    // Sleeps this service thread in the guest kernel. It runs on guest core 3, and a host sleep
    // held that core for the whole wait: game threads scheduled there ran only between presents
    // (Fortune's Weave's loader read one RomFS block per frame).
    void SleepFor(std::chrono::nanoseconds wait) {
        const bool trace = Common::DkbFrameTrace::Enabled();
        const auto sleep_start = trace ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
        static_cast<void>(Kernel::GetCurrentThread(kernel).Sleep(
            kernel, kernel.HardwareTimer().GetTick() + wait.count() + 2));
        if (trace) {
            m_frame_trace.sleep_requested_ms =
                std::chrono::duration<double, std::milli>(wait).count();
            m_frame_trace.sleep_actual_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - sleep_start).count();
        }
    }

    /// Allocate one reusable session event; resource exhaustion retains the host wait.
    bool EnsureFrameWaitEvent() {
        if (!m_frame_wait_event && !m_frame_wait_event_attempted) {
            m_frame_wait_event_attempted = true;
            m_frame_wait_event = m_context.CreateEvent("nx2:vi2 frame fence wait");
            if (!m_frame_wait_event) {
                LOG_WARNING(Service, "nx2:vi2 frame wait event unavailable; retaining host wait");
            }
        }
        return m_frame_wait_event != nullptr;
    }

    Kernel::KEvent* m_frame_wait_event{};
    std::optional<Nx2ScopedGuestFenceAction> m_frame_wait_action;
    bool m_frame_wait_event_attempted{};

    /// Waits until the fence is reached. With `unless_gpu_waits`, gives up after a few ms once a
    /// GPU channel was seen suspended on a semaphore (it may be one this thread releases later).
    /// Returns whether the fence was reached.
    bool WaitForFrame(u32 fence_id, u32 fence_value, bool unless_gpu_waits = false) {
        if (fence_id >= 192) {
            return true;
        }
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        const auto start = std::chrono::steady_clock::now();
        // Long enough to cover shader/pipeline compile stalls: a game that gets more than a few
        // command buffers ahead misses the equal-value gates its other channels acquire. Where
        // that isn't long enough: Nx2PatientPresent.
        const auto activity = [this] { return Nx2GpuActivity(system); };
        const u64 built_before =
            VideoCommon::g_nx2_render_progress.built.load(std::memory_order_relaxed);
        Nx2FrameWaitLimit limit{m_patient_waits, m_present_start, start, activity()};
        if (!syncpoints.IsReadyGuest(fence_id, fence_value)) {
            // Fixed waits suspend the guest service thread so its core can run other work.
            // Adaptive waits retain their semaphore escape path below.
            if (!unless_gpu_waits && EnsureFrameWaitEvent()) {
                m_frame_wait_event->Clear(kernel);
                m_frame_wait_action.emplace(
                    syncpoints, fence_id, fence_value,
                    [event = m_frame_wait_event, kernel_ptr = &kernel] {
                        event->Signal(*kernel_ptr);
                    });
                Kernel::KSynchronizationObject* event = &m_frame_wait_event->GetReadableEvent();
                while (!syncpoints.IsReadyGuest(fence_id, fence_value) && system.IsPoweredOn() &&
                       !limit.Expired(std::chrono::steady_clock::now(), activity())) {
                    s32 index = -1;
                    // Retain bounded shutdown checks and the wait's time limit.
                    const auto timeout = kernel.HardwareTimer().GetTick() + 50'000'000;
                    const Result result =
                        Kernel::KSynchronizationObject::Wait(kernel, &index, &event, 1, timeout);
                    if (result == Kernel::ResultTerminationRequested) {
                        break;
                    }
                }
                // Join any in-progress signal before the next request clears the event.
                m_frame_wait_action.reset();
            } else {
                // Woken by the GPU thread as it reaches the fence. Polling with 200 us sleeps slept
                // about 1 ms per check on Windows, added to every frame. An action left registered
                // after a timeout fires later on a state nobody waits on.
                struct Wake {
                    std::mutex mutex;
                    std::condition_variable cv;
                    bool done{};
                };
                auto wake = std::make_shared<Wake>();
                syncpoints.RegisterGuestAction(fence_id, fence_value, [wake] {
                    {
                        std::scoped_lock lk{wake->mutex};
                        wake->done = true;
                    }
                    wake->cv.notify_all();
                });
                std::unique_lock lk{wake->mutex};
                // Title 1's channels resume and suspend again while they wait on this thread, so any
                // suspension counts, not only an unbroken one.
                bool gpu_waited = false;
                while (!wake->done && system.IsPoweredOn() &&
                       !limit.Expired(std::chrono::steady_clock::now(), activity())) {
                    if (unless_gpu_waits) {
                        gpu_waited |= system.GPU().HasSuspendedChannels();
                        if (gpu_waited &&
                            std::chrono::steady_clock::now() - start > std::chrono::milliseconds{3}) {
                            return false;
                        }
                    }
                    wake->cv.wait_for(lk, std::chrono::milliseconds{unless_gpu_waits ? 1 : 50});
                }
            }
        }
        if (unless_gpu_waits && !syncpoints.IsReadyGuest(fence_id, fence_value)) {
            return false;
        }
        const auto waited_s =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const u64 built_since =
            VideoCommon::g_nx2_render_progress.built.load(std::memory_order_relaxed) - built_before;
        if (!syncpoints.IsReadyGuest(fence_id, fence_value)) {
            if (m_wait_timeouts++ < 64) {
                LOG_WARNING(Service,
                            "nx2:vi2 present #{} fence ({}, {}) not reached in {:.0f} s (now {}), "
                            "{} pipelines built meanwhile",
                            m_presents, fence_id, fence_value, waited_s,
                            syncpoints.GetGuestSyncpointValue(fence_id), built_since);
            }
        } else if (waited_s >= 4.0 && m_long_waits++ < 256) {
            LOG_INFO(Service,
                     "nx2:vi2 present #{} fence ({}, {}) reached after a long wait of {:.1f} s, {} "
                     "pipelines built meanwhile",
                     m_presents, fence_id, fence_value, waited_s, built_since);
        }
        if (m_presents <= 8 || (m_presents % 600) == 0) {
            LOG_INFO(Service, "nx2:vi2 present #{} fence ({}, {}) now {}, waited {} us",
                     m_presents, fence_id, fence_value, syncpoints.GetGuestSyncpointValue(fence_id),
                     std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - start)
                         .count());
        }
        return syncpoints.IsReadyGuest(fence_id, fence_value);
    }

    // Shows a presented native image: word 5 is the image id, ~word 22 / word 24 the GPU fence
    // (syncpoint, value) to wait for (layout from changes.patch). The image is a block-linear
    // surface in the console's native GOB layout at GPU address == CPU address.
    // shown_size: the present's word 7, ((height - 1) << 16) | (width - 1) of the area the game drew
    // into from the image's top-left corner (0 when it gives none). flags: word 8.
    // on_composited runs once the renderer has composited the image. Returns whether a composite
    // was requested.
    bool Composite(u32 image_id, u32 fence_id, u32 fence_value, u32 shown_size, u32 flags,
                   std::function<void()> on_composited) {
        NotifyHdrChange();
        u64 address{};
        u32 parent{};
        u64 parent_offset{};
        std::optional<Nx2NativeObjects::VideoTrace> video_trace;
        Nx2ImageLayout layout{};
        Nx2NativeImageFormat image_format{};
        u32 image_word7{};
        {
            std::scoped_lock lk{m_objects->mutex};
            const auto image = m_objects->images.find(image_id);
            if (image == m_objects->images.end()) {
                return false;
            }
            const auto memory = m_objects->memories.find(image->second.memory);
            if (memory == m_objects->memories.end() || memory->second.address == 0) {
                return false;
            }
            address = memory->second.address + image->second.offset;
            parent = memory->second.parent;
            parent_offset = memory->second.parent_offset + image->second.offset;
            layout = Nx2CalculateImageLayout(image->second.preference.data());
            image_format = static_cast<Nx2NativeImageFormat>(image->second.preference[6]);
            image_word7 = image->second.preference[7];
            if (Nx2VideoTraceEnabled()) {
                video_trace = m_objects->last_video_write;
            }
        }
        auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
        auto gpu_address = registry.GpuAddressOf(parent, parent_offset);
        auto device = gpu_address ? registry.DeviceAddressOfGpu(*gpu_address) : std::nullopt;
        if (!device) {
            device = registry.DeviceAddressOf(address);
        }
        if (video_trace) {
            if (!gpu_address && device && registry.DeviceAddressOfGpu(address) == device) {
                gpu_address = address;
            }
            LOG_INFO(Service,
                     "nx2:vdec trace present={} image={} cpu={:#x} gpu={:#x} device={:#x} "
                     "gpu_known={} mapped={} latest_decode_syncpoint={} decoded_frames={} codec={} "
                     "decoded_image={} decoded_gpu={:#x} decoded_device={:#x} pts={} "
                     "same_image={} same_device={}",
                     m_presents, image_id, address, gpu_address.value_or(0),
                     device.value_or(0), gpu_address.has_value(), device.has_value(), video_trace->syncpoint,
                     video_trace->decoded_frames, video_trace->codec, video_trace->image,
                     video_trace->gpu_address, video_trace->device_address, video_trace->pts,
                     image_id == video_trace->image,
                     device && *device == video_trace->device_address);
        }
        if (!device) {
            LOG_WARNING(Service, "nx2:vi2 present: image {} at {:#x} has no device mapping",
                        image_id, address);
            return false;
        }
        u32 crop_width = layout.width;
        u32 crop_height = layout.height;
        // The present says how much of the image the game drew: Kirby Air Riders draws 1920x1080
        // into 2560x1440 images, Mario Kart World 2560x1440 into 3840x2160 ones. Showing the whole
        // image put the frame in the top-left corner.
        const u32 shown_width = (shown_size & 0xFFFF) + 1, shown_height = (shown_size >> 16) + 1;
        const bool has_shown_size = shown_size != 0 && shown_width <= layout.width &&
                                    shown_height <= layout.height;
        if (has_shown_size) {
            crop_width = shown_width;
            crop_height = shown_height;
        }
        // Handheld titles keep their docked present images (up to 3840x2160) and draw the frame
        // into the top-left 1920x1080, the handheld panel's resolution; the console's display
        // scans out only that region. Showing whole images put the frame in a corner inside black
        // margins that scaled with the window (seen on Mario Kart World and Splatoon Raiders).
        if (!Settings::IsDockedMode()) {
            crop_width = (std::min)(crop_width, 1920U);
            crop_height = (std::min)(crop_height, 1080U);
        } else if (!has_shown_size &&
                   system.GetApplicationProcessProgramID() == 0x0400C3F00006E000ULL &&
                   layout.width == 3840 && layout.height == 2160) {
            // Mario Kart World docked draws 2560x1440 into the top-left of its 4K images.
            crop_width = 2560;
            crop_height = 1440;
        }
        static const u32 env_crop_w = [] {
            const char* v = std::getenv("EDEN_NX2_CROP_WIDTH");
            return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0U;
        }();
        static const u32 env_crop_h = [] {
            const char* v = std::getenv("EDEN_NX2_CROP_HEIGHT");
            return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0U;
        }();
        if (env_crop_w != 0 && env_crop_h != 0) {
            crop_width = env_crop_w;
            crop_height = env_crop_h;
        }
        const u64 shown = (u64{layout.width} << 48) | (u64{layout.height} << 32) |
                          (u64{crop_width} << 16) | crop_height;
        if (shown != m_shown_layout) {
            m_shown_layout = shown;
            LOG_INFO(Service,
                     "nx2:vi2 composite image {} layout {}x{}, drawn area {:#x}, crop {}x{}, docked={}",
                     image_id, layout.width, layout.height, shown_size, crop_width, crop_height,
                     Settings::IsDockedMode());
        }
        std::vector<Tegra::FramebufferConfig> layers{Tegra::FramebufferConfig{
            .address = *device,
            .offset = 0,
            .width = layout.width,
            .height = layout.height,
            .stride = static_cast<u32>(
                layout.pitch / (image_format == Nx2NativeImageFormat::Rgba16Float ? 8 : 4)),
            .pixel_format = image_format == Nx2NativeImageFormat::Rgba16Float
                                ? android::PixelFormat::RgbaFp16
                            : image_format == Nx2NativeImageFormat::Rgb10A2
                                ? android::PixelFormat::Rgba1010102
                                : android::PixelFormat::Rgba8888,
            // Present flag bit 18 requests vertical inversion (Kirby's Switch 2 Edition program).
            .transform_flags = (flags & (1U << 18)) != 0 ? android::BufferTransformFlags::FlipV
                                                         : android::BufferTransformFlags::Unset,
            .crop_rect = {0, 0, static_cast<int>(crop_width), static_cast<int>(crop_height)},
            .blending = Tegra::BlendMode::Opaque,
            .native_tiling = Nx2NativeGobOrder(system),
            .color_space = Nx2NativeImageColorSpace(image_format, m_hdr_notifications.ToldHdr()),
            .linear_unit_luminance = image_format == Nx2NativeImageFormat::Rgba16Float
                                         ? static_cast<u16>((image_word7 >> 8) & 0xFFFF)
                                         : u16{},
        }};
        std::vector<Nvidia::NvFence> fences;
        if (fence_id < 192) {
            fences.push_back({static_cast<s32>(fence_id), fence_value});
        }
        system.GPU().RequestComposite(std::move(layers), std::move(fences),
                                      std::move(on_composited));
        CaptureFrame();
        DumpRanges();
        system.SpeedLimiter().DoSpeedLimiting(system.CoreTiming().GetGlobalTimeUs());
        system.GetPerfStats().EndSystemFrame();
        system.GetPerfStats().BeginSystemFrame();
        return true;
    }

    // EDEN_NX2_FRAME_CAPTURE=<dir>: every 120th present, save what the renderer shows as
    // nx2-frame-<n>.tga in <dir> (lets hidden test runs check the output; idea from changes.patch).
    void CaptureFrame() {
        static const char* const directory = std::getenv("EDEN_NX2_FRAME_CAPTURE");
        static const u64 every = [] {
            const char* value = std::getenv("EDEN_NX2_FRAME_CAPTURE_EVERY");
            return value != nullptr ? (std::max)(u64{1}, static_cast<u64>(std::strtoull(value, nullptr, 10))) : u64{120};
        }();
        if (directory == nullptr || (m_presents % every) != 1 % every || m_capture_pending->exchange(true)) {
            return;
        }
        const auto layout = Layout::DefaultFrameLayout(1280, 720);
        auto pixels = std::make_shared<std::vector<u8>>(layout.width * layout.height * 4);
        const std::string path =
            fmt::format("{}/nx2-frame-{:05}.tga", directory, m_presents);
        auto pending = m_capture_pending; // the screenshot callback can outlive the session
        system.GPU().Renderer().RequestScreenshot(
            pixels->data(),
            [pixels, layout, path, pending](bool invert_y) {
                std::array<u8, 18> header{};
                header[2] = 2; // uncompressed true colour
                header[12] = static_cast<u8>(layout.width);
                header[13] = static_cast<u8>(layout.width >> 8);
                header[14] = static_cast<u8>(layout.height);
                header[15] = static_cast<u8>(layout.height >> 8);
                header[16] = 32;
                // Descriptor bit 5: rows top to bottom. invert_y means the data is bottom-up.
                header[17] = invert_y ? 0x08 : 0x28;
                if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(header.data(), 1, header.size(), file);
                    std::fwrite(pixels->data(), 1, pixels->size(), file);
                    std::fclose(file);
                }
                pending->store(false);
            },
            layout);
    }

    // EDEN_NX2_DUMP=<present>:<hex address>:<hex size>[,<hex address>:<hex size>...]: at that
    // present, flush those GPU ranges back from the host GPU and save their bytes as
    // nx2-dump-<address>.bin in the EDEN_NX2_FRAME_CAPTURE directory (to inspect what a pass
    // rendered, e.g. a 3D volume, offline).
    void DumpRanges() {
        static const std::string spec = [] {
            const char* text = std::getenv("EDEN_NX2_DUMP");
            return text ? std::string{text} : std::string{};
        }();
        if (spec.empty() || m_presents != std::strtoull(spec.c_str(), nullptr, 10)) {
            return;
        }
        const char* const directory = std::getenv("EDEN_NX2_FRAME_CAPTURE");
        size_t position = spec.find(':');
        while (position != std::string::npos) {
            char* end{};
            const u64 address = std::strtoull(spec.c_str() + position + 1, &end, 16);
            const u64 size = *end == ':' ? std::strtoull(end + 1, &end, 16) : 0;
            position = spec.find(',', position + 1); // the next "address:size"
            const std::string path = fmt::format("{}/nx2-dump-{:x}.bin", directory ? directory : ".", address);
            // On the GPU thread: waiting for it here can deadlock with a GPU wait on this present.
            static_cast<void>(system.GPU().RunOnGpuThread([&system = system, address, size, path] {
                std::vector<u8> bytes(size);
                for (u64 current = address; current < address + size;) {
                    const u64 chunk = std::min((current | 0xfff) + 1, address + size) - current;
                    if (const auto device = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(current)) {
                        system.GPU().Renderer().ReadRasterizer()->FlushRegion(*device, chunk);
                        system.Host1x().MemoryManager().ReadBlock(*device, bytes.data() + (current - address), chunk);
                    }
                    current += chunk;
                }
                if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
                    std::fwrite(bytes.data(), 1, bytes.size(), file);
                    std::fclose(file);
                }
                LOG_INFO(Service, "nx2: dumped {:#x} bytes at {:#x} to {}", size, address, path);
            }));
        }
    }

    // 228(u64 token, u32 slot): return a buffer without presenting it.
    void CancelClientBuffer(HLERequestContext& ctx) {
        constexpr u64 AvailableSlots = 0x7fff;
        TipcReplyWords(ctx, {static_cast<u32>(AvailableSlots),
                             static_cast<u32>(AvailableSlots >> 32), 0, 0, 0, 0});
    }

    static constexpr u64 DefaultDisplayName = 0x00746c7561666564ULL; // "default"

    static bool Allow120HzDisplay() {
        static const bool allow = [] {
            const char* value = std::getenv("EDEN_NX2_DISPLAY_120");
            return value == nullptr || value[0] != '0';
        }();
        return allow;
    }

    u32 ComputeDisplayRefreshRateHz(u32 fps_limit, bool online_locked) const {
        const bool cap_120hz = (m_display_capabilities & Nx2DisplayCapability120Hz) != 0;
        return Nx2DisplayRefreshRateHz(cap_120hz, Allow120HzDisplay(), online_locked, fps_limit,
                                       Settings::HostFrameRateCap(true),
                                       Nx2VsyncRateHz(online_locked));
    }

    void UpdateDisplayRefreshRate(u32 fps_limit, bool online_locked) {
        const u32 hz = ComputeDisplayRefreshRateHz(fps_limit, online_locked);
        if (hz == m_active_display_hz) {
            return;
        }
        const u32 previous = std::exchange(m_active_display_hz, hz);
        m_vsync->display_refresh_hz.store(hz, std::memory_order_relaxed);
        LOG_INFO(Service, "nx2:vi2 display refresh rate {} -> {} Hz (120 Hz capability: {})",
                 previous, hz, (m_display_capabilities & Nx2DisplayCapability120Hz) != 0);
        for (u32 index = 0; index < m_native_events.size(); ++index) {
            if (((m_refresh_rate_slots >> index) & 1U) != 0 && m_native_events[index]) {
                m_native_events[index]->Signal(system.Kernel());
            }
        }
    }

    void UpdateDisplayRefreshRate() {
        const bool online_locked = Settings::OnlineSpeedLocked();
        const u32 fps_limit =
            online_locked ? Settings::OnlineFrameRate : Nx2ConfiguredFpsLimit();
        UpdateDisplayRefreshRate(fps_limit, online_locked);
    }

    // 301(u64 display name, u64 value, u64 mask): updates display mode capability bits (bit 1 =
    // 120 Hz capability, bit 63 = VRR). Signals bound refresh-rate events when the active rate
    // changes between 60 and 120 Hz.
    void SetDisplayModeCapability(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 name = u64{w[2]} | (u64{w[3]} << 32);
        const u64 value = u64{w[4]} | (u64{w[5]} << 32);
        const u64 mask = u64{w[6]} | (u64{w[7]} << 32);
        if (name == DefaultDisplayName) {
            m_display_capabilities = (m_display_capabilities & ~mask) | (value & mask);
            UpdateDisplayRefreshRate();
        }
        TipcReplyWords(ctx, {});
    }

    // nn::vi2::QueryDisplayRefreshRate(display name): u64 mode bit (1 = 60 Hz, 2 = 120 Hz,
    // 1ULL << 63 = VRR). The SDK decodes 1 -> 60 Hz, 2 -> 120 Hz, (1 << 63) -> -1.
    void QueryDisplayRefreshRate(HLERequestContext& ctx) {
        UpdateDisplayRefreshRate();
        TipcReplyWords(ctx, {Nx2DisplayRefreshRateWireMode(m_active_display_hz), 0});
    }

    // The HDR output the guest is told about: the HDR settings combined with the state of the
    // monitor showing the game (on Windows: Windows HDR on, the EDID peak, the SDR content
    // brightness), and HDR only while the host swapchain really presents HDR, so an SDR desktop
    // or surface gets an SDR frame and an HDR one the game's own HDR.
    Common::HdrOutput ResolveHostHdrOutput(std::optional<Common::DisplayHdrInfo>& display) {
        auto& monitor = Common::DisplayHdrMonitor::Instance();
        auto& renderer = system.GPU().Renderer();
        monitor.Watch(renderer.GetRenderWindow().GetWindowInfo().render_surface);
        display = monitor.Current();
#ifdef LICHII_ENABLE_VTX_HLE
        const bool vtx = renderer.NvnSink() != nullptr;
#else
        constexpr bool vtx = false;
#endif
        const auto mode = Nx2DisplayHdrMode(Settings::values.renderer_backend.GetValue(),
                                            Settings::values.hdr_mode.GetValue(), vtx);
        return Common::ResolveGuestHdrOutput(
            display, mode, Settings::values.hdr_peak_luminance.GetValue(),
            Settings::values.hdr_reference_white.GetValue(), monitor.PresentingHdr());
    }

    static u64 HdrOutputKey(const Common::HdrOutput& output) {
        return (u64{output.enabled} << 32) | (u64{output.peak_luminance} << 16) |
               output.reference_white;
    }

    Common::HdrOutput QueryHostHdrOutput() {
        std::optional<Common::DisplayHdrInfo> display;
        const auto output = ResolveHostHdrOutput(display);
        const u64 logged = HdrOutputKey(output);
        if (logged != m_logged_hdr_output) {
            m_logged_hdr_output = logged;
            LOG_INFO(Service,
                     "nx2:vi2 HDR status: {} peak {} nits, reference white {} nits (display: {}, "
                     "swapchain: {})",
                     output.enabled ? "HDR" : "SDR", output.peak_luminance, output.reference_white,
                     display ? fmt::format("hdr={} max {} nits, SDR white {} nits",
                                           display->hdr_enabled, display->max_luminance,
                                           display->sdr_white_level)
                             : std::string{"no host query"},
                     Common::DisplayHdrMonitor::Instance().PresentingHdr() ? "HDR" : "SDR");
        }
        return output;
    }

    // A monitor or swapchain change wakes the slots for the replies that are now stale.
    void NotifyHdrChange() {
        const u64 generation = Common::DisplayHdrMonitor::Instance().Generation();
        if (generation == m_hdr_generation) {
            return;
        }
        m_hdr_generation = generation;
        if ((m_hdr_status_slots | m_hdr_paper_white_slots) == 0) {
            return;
        }
        std::optional<Common::DisplayHdrInfo> display;
        const u32 slots = m_hdr_notifications.ChangedSlots(
            ResolveHostHdrOutput(display), m_hdr_status_slots, m_hdr_paper_white_slots);
        if (slots == 0) {
            return;
        }
        LOG_INFO(Service, "nx2:vi2 display HDR state changed, signalling the game");
        for (u32 index = 0; index < m_native_events.size(); ++index) {
            if ((slots >> index) & 1 && m_native_events[index]) {
                m_native_events[index]->Signal(system.Kernel());
            }
        }
    }

    // nn::vi2::QueryDisplayHdrPaperWhite(display name): u16 reference white in nits.
    void QueryDisplayHdrPaperWhite(HLERequestContext& ctx) {
        TipcReplyWords(ctx, {m_hdr_notifications.RecordPaperWhite(QueryHostHdrOutput())});
    }

    // Wire reply: u64 output format (1 = SDR, 2 = HDR), u16 peak luminance in nits.
    // MKW's SDK converts these to public formats 0/1 before DefaultDisplay tests for HDR.
    void QueryDisplayHdrStatus(HLERequestContext& ctx) {
        const auto status = m_hdr_notifications.RecordStatus(QueryHostHdrOutput());
        TipcReplyWords(ctx, {status.enabled ? 2U : 1U, 0, status.peak_luminance});
    }

    // 212(u64 layer): u64 bits of the layer's buffer slots that are ready. The client polls it once
    // a second until some are set; it only got going because the auto stub's reply happened to
    // hold non-zero leftovers. Report the same slots 228/229 hand back.
    void GetLayerBufferBits(HLERequestContext& ctx) {
        constexpr u64 AvailableSlots = 0x7fff;
        TipcReplyWords(ctx, {static_cast<u32>(AvailableSlots), static_cast<u32>(AvailableSlots >> 32)});
    }

    void ReturnOne(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:vi2 TIPC {}, returning 1", ctx.GetCommand());
        TipcReplyWords(ctx, {1});
    }

    // The highest buffer resolution mode of the "default" display. Fire Emblem: Fortune's Weave picks
    // its output from it: 1 -> 1280x720, 2 -> 1920x1080, 4 and 8 -> 2560x1440; 0 (the auto stub's
    // reply), 3 and 5 fall back to 720p. Docked reports 4, handheld 2 (the screen is 1080p);
    // EDEN_VI2_MAX_RESOLUTION_MODE=<n> overrides.
    void GetBufferMaxResolution(HLERequestContext& ctx) {
        const auto* packet = ctx.CommandBuffer();
        const u64 name = u64{packet[2]} | (u64{packet[3]} << 32);
        constexpr u64 DefaultDisplay = 0x00746c7561666564ULL; // "default"
        Result result = Kernel::ResultInvalidCombination;
        u64 mode{};
        if (packet[0] == 0x7a && packet[1] == 2) {
            result = Result{ErrorModule::VI, 7};
            if (name == DefaultDisplay) {
                static const char* forced = std::getenv("EDEN_VI2_MAX_RESOLUTION_MODE");
                mode = forced ? std::strtoull(forced, nullptr, 0) : Settings::IsDockedMode() ? 4 : 2;
                result = ResultSuccess;
            }
        }
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(result.raw);
        rb.Push(mode);
        LOG_DEBUG(Service_VI,
                  "nx2:vi2 max resolution: name={:#x} docked={} result={:#x} mode={}",
                  name, Settings::IsDockedMode(), result.raw, mode);
    }

    // Must be < 8; nn::vi::detail::LayerHistory creates 7 timestamp recorders per layer.
    void GetTimestampRecorderCount(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:vi2 TIPC 5, returning 7");
        TipcReplyWords(ctx, {7});
    }

    // 53(B buffer, u32 recorder, u64 checkpoint bits, u64 max count): one u64 tick per checkpoint
    // bit, in bit order, then the u64 byte count written and a u8 "still pending". A present names
    // its recorder in word 18 (bits 0-3, recorder + 1). nn::vi::ListFrameHistory reports a frame as
    // shown only once its recorder has a tick, and Unreal's frame flip tracking waits for that:
    // Orbitals froze after the Unreal logo and aborted on its 70 s render fence timeout while this
    // replied nothing.
    void GetRecordedTimestamps(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 recorder = w[5];
        const u64 checkpoints = (u64{w[6]} | (u64{w[7]} << 32)) & 0x1f;
        const u64 max_count = u64{w[8]} | (u64{w[9]} << 32);
        if (recorder >= m_recorded_ticks.size() || !m_recorded_ticks[recorder]) {
            TipcReplyWords(ctx, {0, 0, 1});
            return;
        }
        std::vector<u64> ticks(std::min<u64>(std::popcount(checkpoints), max_count),
                               *m_recorded_ticks[recorder]);
        const size_t size = std::min(ticks.size() * sizeof(u64), ctx.GetWriteBufferSize(0));
        if (size != 0) {
            ctx.WriteBufferB(ticks.data(), size, 0);
        }
        TipcReplyWords(ctx, {static_cast<u32>(size), 0, 0});
    }

    void ReturnEvent(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:vi2 TIPC {} [2]={:#x} [3]={:#x}, returning an event",
                    ctx.GetCommand(), ctx.CommandBuffer()[2], ctx.CommandBuffer()[3]);
        auto* event = m_context.CreateEvent(fmt::format("nx2:vi2:Event{}", m_events.size()));
        m_events.push_back(event);
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    // 31(u32 index < 8): the session's event for that slot (the sdk picks a free index). The
    // 261..272 commands bind a slot to a display event source and unbind it again. Until a slot
    // is bound it fires on every vblank, as all of them used to.
    void AcquireNativeEvent(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[2];
        if (index >= m_native_events.size()) {
            LOG_ERROR(Service, "nx2:vi2 31 index {} out of range", index);
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown);
            return;
        }
        LOG_INFO(Service, "nx2:vi2 31 native event {}", index);
        ReplyNativeEvent(ctx, index);
    }

    // 32(u32 index, copy handle): the client hands back its handle for an acquired slot and gets
    // the slot's event again; the handle descriptor and handle come before the index. Games call
    // it for slot 0 right after binding it to vsync. Title 1's main thread waits on this event
    // until it has fired twice before it submits any GPU work, and hung there while it never
    // fired.
    void DuplicateNativeEvent(HLERequestContext& ctx) {
        const u32* words = ctx.CommandBuffer();
        u32 data = 2;
        if (words[1] >> 31) {
            const u32 descriptor = words[2];
            data = 3 + ((descriptor >> 1) & 0xf) + ((descriptor >> 5) & 0xf) + (descriptor & 1 ? 2 : 0);
        }
        const u32 index = words[data];
        if (index >= m_native_events.size()) {
            LOG_ERROR(Service, "nx2:vi2 32 index {} out of range", index);
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown);
            return;
        }
        LOG_INFO(Service, "nx2:vi2 32 native event {}", index);
        ReplyNativeEvent(ctx, index);
    }

    // 261(u64 display name, u32 index): fire the slot on every vblank.
    void BindVsync(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[4];
        LOG_INFO(Service, "nx2:vi2 261 native event {} -> vsync", index);
        if (index < m_native_events.size() && m_native_events[index]) {
            SetVsyncSlot(index, true);
            m_refresh_rate_slots &= ~(1U << index);
            m_hdr_status_slots &= ~(1U << index);
            m_hdr_paper_white_slots &= ~(1U << index);
        }
        TipcReplyWords(ctx, {});
    }

    // 263/265/267/269/271(u64 display name, u32 index): fire the slot when the display's refresh
    // rate, HDR status, HDR paper white, buffer max resolution or mode capability changes, so the
    // game re-queries it. Fire once so the game reads the current state, then leave the slot
    // quiet; HDR status and paper white fire again when the host monitor changes
    // (NotifyHdrChange). Kirby Air Riders re-queried its HDR status on every present while this
    // slot fired with vsync.
    void BindChange(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[4];
        LOG_INFO(Service, "nx2:vi2 {} native event {} -> change notification", ctx.GetCommand(), index);
        if (index < m_native_events.size() && m_native_events[index]) {
            SetVsyncSlot(index, false);
            const u32 command = ctx.GetCommand();
            const u32 bit = 1U << index;
            m_refresh_rate_slots = (m_refresh_rate_slots & ~bit) | (command == 263 ? bit : 0);
            m_hdr_status_slots = (m_hdr_status_slots & ~bit) | (command == 265 ? bit : 0);
            m_hdr_paper_white_slots = (m_hdr_paper_white_slots & ~bit) | (command == 267 ? bit : 0);
            m_native_events[index]->Signal(system.Kernel());
        }
        TipcReplyWords(ctx, {});
    }

    // 262..272 even (u64 display name, u32 index): detach the slot from its source.
    void UnbindNativeEvent(HLERequestContext& ctx) {
        const u32 index = ctx.CommandBuffer()[4];
        LOG_INFO(Service, "nx2:vi2 {} native event {} unbound", ctx.GetCommand(), index);
        if (index < m_native_events.size() && m_native_events[index]) {
            SetVsyncSlot(index, false);
            m_refresh_rate_slots &= ~(1U << index);
            m_hdr_status_slots &= ~(1U << index);
            m_hdr_paper_white_slots &= ~(1U << index);
        }
        TipcReplyWords(ctx, {});
    }

    void ReplyNativeEvent(HLERequestContext& ctx, u32 index) {
        auto*& event = m_native_events[index];
        if (!event) {
            event = m_context.CreateEvent(fmt::format("nx2:vi2:Native{}", index));
            m_events.push_back(event);
            SetVsyncSlot(index, true);
            StartVsyncTimer();
        }
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, event->GetReadableEvent());
    }

    void SetVsyncSlot(u32 index, bool on) {
        auto* event = m_native_events[index];
        std::scoped_lock lk{m_vsync->mutex};
        auto& list = m_vsync->events;
        const auto it = std::find(list.begin(), list.end(), event);
        if (on && it == list.end()) {
            list.push_back(event);
        } else if (!on && it != list.end()) {
            list.erase(it);
        }
    }

    void StartVsyncTimer() {
        if (!m_vsync_timer) {
            // The game starts frames on this event, so its rate is the frame rate limit.
            // Fortune's Weave's mode raises it (Nx2FortuneWeave::VsyncRateHz), and the online speed
            // lock holds it at 60; both are read again at every tick.
            const auto fe = Nx2FortuneWeave::Of(system.ApplicationProcess());
            const bool online_locked = Settings::OnlineSpeedLocked();
            const u32 vsync_hz = Nx2EffectiveVsyncRateHz(
                fe.VsyncRateHz(online_locked),
                m_vsync->display_refresh_hz.load(std::memory_order_relaxed), online_locked);
            const std::chrono::nanoseconds VblankInterval{1'000'000'000LL / vsync_hz};
            LOG_INFO(Service, "nx2:vi2 vsync rate: {} Hz", vsync_hz);
            m_vsync_timer = Core::Timing::CreateEvent(
                "nx2:vi2 vsync",
                [vsync_state = m_vsync, &kernel = system.Kernel(), previous_interval = VblankInterval,
                 fe](
                    s64 scheduled,
                    std::chrono::nanoseconds late) mutable -> std::optional<std::chrono::nanoseconds> {
                    const bool locked = Settings::OnlineSpeedLocked();
                    const u32 rate_hz = Nx2EffectiveVsyncRateHz(
                        fe.VsyncRateHz(locked),
                        vsync_state->display_refresh_hz.load(std::memory_order_relaxed), locked);
                    const std::chrono::nanoseconds interval{1'000'000'000LL / rate_hz};
                    if (interval != std::exchange(previous_interval, interval)) {
                        return interval + late;
                    }
                    // While the display starts frames (HostVsync), this timer only steps in when
                    // it stops doing so. HostVsync decides and signals under its own lock, which
                    // it takes before this session's, as StartFrame does.
                    VideoCore::HostVsync::TimerTick(vsync_state.get(), interval, [&] {
                        std::scoped_lock lk{vsync_state->mutex};
                        for (auto* vsync : vsync_state->events) {
                            vsync->Signal(kernel);
                        }
                    });
                    std::scoped_lock lk{vsync_state->mutex};
                    if (Common::DkbFrameTrace::Enabled()) {
                        const s64 observed = scheduled + late.count();
                        ++vsync_state->trace_callbacks;
                        vsync_state->trace_late_callbacks +=
                            late >= interval;
                        vsync_state->trace_max_late =
                            (std::max)(vsync_state->trace_max_late, static_cast<s64>(late.count()));
                        if (vsync_state->trace_last_callback) {
                            const s64 gap = observed - *vsync_state->trace_last_callback;
                            vsync_state->trace_min_gap = vsync_state->trace_min_gap
                                ? (std::min)(*vsync_state->trace_min_gap, gap) : gap;
                        }
                        vsync_state->trace_last_callback = observed;
                        if (vsync_state->trace_rate.Ready(std::chrono::steady_clock::now())) {
                            LOG_INFO(Service,
                                     "DKB vsync present={} callbacks={} bound_events={} interval_ns={} "
                                     "late_callbacks={} max_late_ns={} min_gap_ns={} "
                                     "observed_global_ns={} guest_ticks={}",
                                     vsync_state->trace_present.load(std::memory_order_relaxed),
                                     vsync_state->trace_callbacks, vsync_state->events.size(),
                                     interval.count(), vsync_state->trace_late_callbacks,
                                     vsync_state->trace_max_late,
                                     vsync_state->trace_min_gap.value_or(-1), observed,
                                     kernel.System().CoreTiming().GetClockTicks());
                            vsync_state->trace_callbacks = 0;
                            vsync_state->trace_late_callbacks = 0;
                            vsync_state->trace_max_late = 0;
                            vsync_state->trace_min_gap.reset();
                        }
                    }
                    return interval;
                });
            system.CoreTiming().ScheduleLoopingEvent(VblankInterval, VblankInterval, m_vsync_timer);
            // The host's display can start this session's frames (PresentInterval says when):
            // each frame on screen then signals its vsync events, from the presenter's thread
            // as host1x syncpoint actions signal theirs from the GPU thread.
            VideoCore::HostVsync::AddListener(
                m_vsync.get(), [vsync_state = m_vsync, &kernel = system.Kernel()] {
                    std::scoped_lock lk{vsync_state->mutex};
                    for (auto* vsync : vsync_state->events) {
                        vsync->Signal(kernel);
                    }
                });
        }
    }

    KernelHelpers::ServiceContext m_context;
    std::shared_ptr<Nx2NativeObjects> m_objects;
    std::vector<Kernel::KEvent*> m_events;
    std::array<Kernel::KEvent*, 8> m_native_events{}; ///< 31's slots, also listed in m_events
    // Shared with the vsync timer callback, which can outlive the session by one call.
    struct VsyncState {
        std::mutex mutex;
        std::vector<Kernel::KEvent*> events;
        Common::DkbFrameTrace::RateLimit trace_rate;
        std::optional<s64> trace_last_callback, trace_min_gap;
        s64 trace_max_late{};
        u64 trace_callbacks{}, trace_late_callbacks{};
        std::atomic<u64> trace_present{};
        std::atomic<u32> display_refresh_hz{60};
    };
    std::shared_ptr<VsyncState> m_vsync = std::make_shared<VsyncState>();
    std::shared_ptr<Core::Timing::EventType> m_vsync_timer;
    u64 m_presents{};
    std::array<std::optional<u64>, 15> m_recorded_ticks{}; ///< 53's recorders, by present word 18
    u64 m_shown_layout{}; // image and crop size last logged
    u64 m_logged_hdr_output{~u64{}}; // HDR status last logged
    u64 m_hdr_generation{}; // DisplayHdrMonitor generation NotifyHdrChange last saw
    u64 m_display_capabilities{};
    u32 m_active_display_hz{60};
    u32 m_refresh_rate_slots{};
    u32 m_hdr_status_slots{};
    u32 m_hdr_paper_white_slots{};
    Nx2HdrNotifications m_hdr_notifications;
    std::shared_ptr<std::atomic<bool>> m_capture_pending = std::make_shared<std::atomic<bool>>(false);
};

// True the first time a Switch 2 video command is seen, so each one is logged once in full and new
// or unexpected commands stand out.
inline bool Nx2FirstVideoCommand(std::string_view service, u32 command) {
    static std::mutex mutex;
    static std::set<std::pair<std::string, u32>> seen;
    std::scoped_lock lk{mutex};
    return seen.emplace(std::string{service}, command).second;
}

// The Switch 2 video decoder (nn::codec::video::detail::ipc). gsv 902/906/1002 hand out a session
// whose TIPC 1 (CreateVideoDecoderService: handle at word 3, result at word 4) creates a decoder
// service, another session of this class. Layouts read from the SDK's nn::codec VP9 decoder:
// - 200(copy handle: work buffer transfer memory, u64 size, u32, u32, u32): initialize. 201 adds a
//   fourth u32 (a flag that 200 leaves at 1) and 202 that and a u64: the same initialization.
//   210(copy handle, u32 x4) replies only a result.
// - 101(A: codec name, "video/vp9\0"; u32 width, u32 height, u32 rate, u32): configure.
// - 3(): the submission-ready event (copy handle at word 3, result at word 4).
// - 6 / 207 / 8: start / stop / flush; 115: finalize.
// - 311(u32 image id): register an output image (gsv 911 creates it); reply its NativeSyncHandle,
//   signalled once a frame has been decoded into the image. The client acquires output images in
//   registration/release order from a ring of its own (no IPC), so frames fill them in that order.
// - 314(u32 image id, u32, NativeSyncHandle): give an output image back; the image may be
//   rewritten once that handle (the client's reads) has passed. Reply the image's next handle.
// - 212(u32 image id): unregister it.
// - 109(A: one compressed frame, u64 pts in us, u8 end of stream): submit input; reply a u64.
//   400 is the same with a second A buffer after the frame, a 0x838-byte block of frame
//   information; the decoder here only needs the frame.
// - 213(): the next finished frame (16 words): u32 image id, u32 width, u32 height, u32 width,
//   u32 height, u32 colour space, TimeSpan pts (ns), u8 end of stream.
// A NativeSyncHandle is {u32 SyncCounterId (~syncpoint), u32 mode, u64 value}; clients wait on it
// with nx2:syncpt 103/201. Each decoder service owns a syncpoint that counts its finished frames.
// FFmpeg decodes on a thread of the session's own (a 1440p VP9 frame takes milliseconds, and the
// service thread also serves presents and syncpoint waits) into the layout gsv 961 describes.
class INx2VideoSession final : public ServiceFramework<INx2VideoSession> {
public:
    explicit INx2VideoSession(Core::System& system_, std::shared_ptr<Nx2NativeObjects> objects_,
                              const char* name)
        : ServiceFramework{system_, name}, m_context{system_, name},
          m_objects{std::move(objects_)} {
        RegisterHandlersTipc({
            {1, &INx2VideoSession::CreateDecoderService, "CreateVideoDecoderService"},
            {3, &INx2VideoSession::GetEvent, "GetEvent"},
            {6, &INx2VideoSession::Start, "Start"},
            {8, &INx2VideoSession::Flush, "Flush"},
            {101, &INx2VideoSession::Configure, "Configure"},
            {109, &INx2VideoSession::SubmitInput, "SubmitInputBuffer"},
            {115, &INx2VideoSession::Finalize, "Finalize"},
            {200, &INx2VideoSession::Succeed, "Initialize"},
            {201, &INx2VideoSession::Succeed, "InitializeWithFlag"},
            {202, &INx2VideoSession::Succeed, "InitializeWithFlagAndValue"},
            {207, &INx2VideoSession::Flush, "Stop"},
            {210, &INx2VideoSession::Succeed, "Unknown210"},
            {212, &INx2VideoSession::UnregisterBuffer, "UnregisterBuffer"},
            {213, &INx2VideoSession::GetOutputInfo, "GetOutputInfo"},
            {311, &INx2VideoSession::RegisterBuffer, "RegisterBuffer"},
            {314, &INx2VideoSession::ReleaseBuffer, "ReleaseBuffer"},
            {400, &INx2VideoSession::SubmitInput, "SubmitInputBufferWithInfo"},
        });
    }

    ~INx2VideoSession() override {
        m_ready->SetRunning(system.Kernel(), false);
        if (m_worker.joinable()) {
            {
                std::scoped_lock lk{m_mutex};
                m_quit = true;
            }
            m_cv.notify_all();
            m_worker.join();
        }
        // The ready timer runs on the HostTiming thread: clear its event under its lock first.
        {
            std::scoped_lock lk{m_ready->mutex};
            m_ready->event = nullptr;
        }
        if (m_ready_timer) {
            system.CoreTiming().UnscheduleEvent(m_ready_timer);
        }
        if (m_event != nullptr) {
            m_context.CloseEvent(m_event);
        }
        if (m_late_fences) {
            CompleteHandedFences();
        }
        if (m_syncpoint != NoSyncpoint) {
            NvdrvSyncpoints().FreeSyncpoint(m_syncpoint);
        }
    }

private:
    using Input = Nx2VideoInputQueue::Input;
    struct Decoded {
        std::optional<Tegra::Host1x::Nx2Picture> picture; // none: an empty end-of-stream frame
        u64 pts;
        bool end;
        u64 frame_interval{};
    };
    struct Output {
        u32 image;
        u32 width;
        u32 height;
        u64 pts;
        bool end;
        u64 frame_interval{};
    };
    struct Fence {
        u32 syncpoint;
        u32 value;
    };

    static constexpr u32 NoSyncpoint = ~0U;
    static constexpr size_t MaxDecodedAhead = 2; // decoded frames held while no image is free
    static constexpr u32 HostSyncpoints = 192;   // Tegra::Host1x::SyncpointManager
    static constexpr u32 MaxDroppedInARow = 30; // see DropOvertakenFrames
    // A client holding more output images than this queues frames and shows each at its own
    // time (Hyrule Warriors holds all of them): it keeps pace itself, so nothing is dropped.
    static constexpr size_t MaxHeldForPacing = 2;

    void Log(HLERequestContext& ctx, std::string_view what) {
        const auto* w = ctx.CommandBuffer();
        if (Nx2FirstVideoCommand(GetServiceName(), ctx.GetCommand())) {
            LOG_INFO(Service, "{} TIPC {} {} (first use): words {:08x}", GetServiceName(),
                     ctx.GetCommand(), what, fmt::join(std::span<const u32>{w, 12}, " "));
        } else if (Nx2VideoTraceEnabled()) {
            // EDEN_NX2_VDEC_TRACE=1: every video decoder call at Info level.
            LOG_INFO(Service, "{} TIPC {} {}: [2]={:#x} [3]={:#x} [4]={:#x} [5]={:#x}",
                     GetServiceName(), ctx.GetCommand(), what, w[2], w[3], w[4], w[5]);
        } else {
            LOG_DEBUG(Service, "{} TIPC {} {}: [2]={:#x} [3]={:#x} [4]={:#x} [5]={:#x}",
                      GetServiceName(), ctx.GetCommand(), what, w[2], w[3], w[4], w[5]);
        }
    }

    Nvidia::NvCore::SyncpointManager& NvdrvSyncpoints() {
        return system.ServiceManager()
            .GetService<Nvidia::NVDRV>("nvdrv", true)
            ->GetModule()
            ->GetContainer()
            .GetSyncpointManager();
    }

    void CreateDecoderService(HLERequestContext& ctx) {
        Log(ctx, "create decoder service");
        ReturnRawSession(system, ctx,
                         std::make_shared<INx2VideoSession>(system, m_objects, "nx2:vdecsvc"));
    }

    void Succeed(HLERequestContext& ctx) {
        Log(ctx, "");
        TipcReplyWords(ctx, {});
    }

    void Start(HLERequestContext& ctx) {
        Log(ctx, "start");
        if (Nx2VideoTraceEnabled()) {
            LOG_INFO(Service, "nx2:vdec trace start syncpoint={}", m_syncpoint);
        }
        {
            std::scoped_lock lk{m_mutex};
            if (std::exchange(m_late_fences, false)) {
                CompleteHandedFences();
            }
            m_ready->SetRunning(system.Kernel(), true);
        }
        m_ready->Signal(system.Kernel());
        TipcReplyWords(ctx, {});
    }

    void Configure(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        std::string codec;
        std::vector<u8> config_data;
        std::span<const u8> name_buf;
        if (!ctx.BufferDescriptorA().empty()) {
            name_buf = ctx.ReadBufferA(0);
            codec.assign(reinterpret_cast<const char*>(name_buf.data()),
                         strnlen(reinterpret_cast<const char*>(name_buf.data()), name_buf.size()));
        }
        if (name_buf.empty() && !ctx.BufferDescriptorX().empty()) {
            name_buf = ctx.ReadBufferX(0);
            codec.assign(reinterpret_cast<const char*>(name_buf.data()),
                         strnlen(reinterpret_cast<const char*>(name_buf.data()), name_buf.size()));
        }
        if (!name_buf.empty()) {
            if (codec.empty()) {
                const std::string_view sv{reinterpret_cast<const char*>(name_buf.data()), name_buf.size()};
                for (const auto& candidate : {"video/avc", "video/vp9", "video/vp8", "video/hevc"}) {
                    if (sv.find(candidate) != std::string_view::npos) {
                        codec = candidate;
                        break;
                    }
                }
            }
            if (codec.empty() && Tegra::Host1x::IsH264Stream(name_buf)) {
                codec = "video/avc";
                const bool annex_b =
                    (name_buf.size() >= 4 && name_buf[0] == 0 && name_buf[1] == 0 &&
                     name_buf[2] == 1) ||
                    (name_buf.size() >= 5 && name_buf[0] == 0 && name_buf[1] == 0 &&
                     name_buf[2] == 0 && name_buf[3] == 1);
                if (annex_b) {
                    config_data.assign(name_buf.begin(), name_buf.end());
                }
            }
            if (codec.empty()) {
                LOG_INFO(Service, "{} configure: no codec name in {:02x}", GetServiceName(),
                         fmt::join(name_buf, " "));
            }
        }
        Log(ctx, "configure");
        LOG_INFO(Service, "{} configure codec \"{}\" {}x{} rate {} (config {} bytes)",
                 GetServiceName(), codec, w[5], w[6], w[7], config_data.size());
        {
            std::scoped_lock lk{m_mutex};
            m_codec = std::move(codec);
            m_config_data = std::move(config_data);
            m_config_sent = false;
            m_width = w[5];
            m_height = w[6];
            m_clock.Reset();
            m_stream_start.reset();
            m_last_decoded_pts.reset();
        }
        if (!m_worker.joinable()) {
            m_worker = std::thread{[this] { DecodeLoop(); }};
        }
        TipcReplyWords(ctx, {});
    }

    void GetEvent(HLERequestContext& ctx) {
        Log(ctx, "event");
        if (m_event == nullptr) {
            m_event = m_context.CreateEvent(fmt::format("{}:Ready", GetServiceName()));
            // The client attaches it auto-clearing, so one signal is consumed by the first wait:
            // while the input queue has room, re-signal every 4 ms; a spurious wake only makes it
            // check again.
            {
                std::scoped_lock lk{m_ready->mutex};
                m_ready->event = m_event;
            }
            m_ready_timer = Core::Timing::CreateEvent(
                "nx2:vdec ready",
                [ready = m_ready, &kernel = system.Kernel()](
                    s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                    ready->Signal(kernel);
                    return std::nullopt;
                });
            constexpr std::chrono::nanoseconds ReadyInterval{std::chrono::milliseconds{4}};
            system.CoreTiming().ScheduleLoopingEvent(ReadyInterval, ReadyInterval, m_ready_timer);
        }
        m_ready->Signal(system.Kernel());
        IPC::ResponseBuilder rb{ctx, 2, 1, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, m_event->GetReadableEvent());
    }

    // Queues an output image for the next decoded frame; returns the NativeSyncHandle words that
    // signal once that frame is in it.
    std::array<u32, 4> HandOut(u32 image, std::optional<Fence> release_fence) {
        if (m_syncpoint == NoSyncpoint) {
            m_syncpoint = NvdrvSyncpoints().AllocateSyncpoint(false);
            m_sync_base = system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(m_syncpoint);
            LOG_INFO(Service, "{} counts decoded frames on syncpoint {} from {}",
                     GetServiceName(), m_syncpoint, m_sync_base);
        }
        u32 value;
        {
            std::scoped_lock lk{m_mutex};
            const bool stopped = release_fence && !m_ready->IsRunning();
            const bool repeated = stopped && std::ranges::find(m_free, image) != m_free.end();
            if (!repeated) {
                m_free.push_back(image);
            }
            m_registered.insert(image);
            if (release_fence) {
                m_release_fences[image] = *release_fence;
            }
            // Mario Kart World waits for returned images after a movie and acquires a frame for
            // each completed fence, so its released images need synthetic end-of-stream frames.
            static const bool release_now = [] {
                const char* env_value = std::getenv("EDEN_NX2_VDEC_EOS_RELEASE_NOW");
                return env_value != nullptr && env_value[0] != '0';
            }();
            const bool drain_eos =
                system.GetApplicationProcessProgramID() == Settings::MarioKartWorldProgramId;
            if ((drain_eos || release_now) && release_fence && m_stream_ended && m_inputs.Empty() &&
                m_decoded.empty()) {
                const u32 reached =
                    drain_eos ? DrainFreeAsEndOfStream()
                              : static_cast<u32>(system.Host1x().GetSyncpointManager()
                                                     .GetGuestSyncpointValue(m_syncpoint));
                m_sync_base = reached;
                m_handed = 0;
                value = reached;
            } else {
                value = m_sync_base + ++m_handed;
                // Kirby Air Riders keeps releasing images after Stop, and its GPU work waits on
                // their fences before it calls Finalize: no frame will fill them, so complete
                // them now as Stop does for the images already out (else the GPU deadlocks).
                // It gives the same images back again as soon as their fences complete, until it
                // calls Finalize seconds later: DecodeLoop completes those a little later.
                if (repeated) {
                    m_late_fences = true;
                } else if (stopped) {
                    CompleteHandedFences();
                }
            }
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service,
                         "nx2:vdec trace handout syncpoint={} image={} release={} fence={} "
                         "current={} eos={} inputs={} decoded={} outputs={}",
                         m_syncpoint, image, release_fence.has_value(), value,
                         system.Host1x().GetSyncpointManager().GetGuestSyncpointValue(m_syncpoint),
                         m_stream_ended, m_inputs.Size(), m_decoded.size(), m_outputs.size());
            }
        }
        m_cv.notify_one();
        return {~m_syncpoint, 0, value, 0};
    }

    // 311 and 314 queue the image the guest names for decoded frames. An image of another kind
    // is refused. A missing one (a release after 912, say) is queued as before, and WriteImage
    // skips it.
    bool RefuseNonDecoderImage(HLERequestContext& ctx, u32 image) {
        if (!m_objects->IsOtherImage(image)) {
            return false;
        }
        LOG_WARNING(Service, "{} {} refused: image {} is not a decoder image", GetServiceName(),
                    ctx.GetCommand(), image);
        TipcReplyResult(ctx, Kernel::ResultInvalidHandle);
        return true;
    }

    void RegisterBuffer(HLERequestContext& ctx) {
        Log(ctx, "register output");
        if (RefuseNonDecoderImage(ctx, ctx.CommandBuffer()[2])) {
            return;
        }
        const auto handle = HandOut(ctx.CommandBuffer()[2], std::nullopt);
        TipcReplyWords(ctx, {handle[0], handle[1], handle[2], handle[3]});
    }

    void ReleaseBuffer(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        Log(ctx, "release output");
        if (RefuseNonDecoderImage(ctx, w[2])) {
            return;
        }
        {
            std::scoped_lock lk{m_mutex};
            // The image given back may be that frame's own: Xenoblade Chronicles 3's movie player
            // (nn::movie) has one image and holds each frame until its audio clock reaches it,
            // which started ~0.4 s after the first acquire (a 2 fps movie while not followed).
            if (const auto own_image = Nx2MovieClock::HeldRelease(
                    m_acquired_image, w[2], m_registered, m_free, m_outputs)) {
                m_clock.Released(HostTimeUs(),
                                 Core::g_nx2_present_count.load(std::memory_order_relaxed),
                                 *own_image, static_cast<s64>(m_frame_interval));
            }
        }
        const auto handle = HandOut(w[2], Fence{~w[4], w[6]});
        TipcReplyWords(ctx, {handle[0], handle[1], handle[2], handle[3]});
    }

    void UnregisterBuffer(HLERequestContext& ctx) {
        Log(ctx, "unregister output");
        const u32 image = ctx.CommandBuffer()[2];
        {
            std::scoped_lock lk{m_mutex};
            std::erase(m_free, image);
            m_registered.erase(image);
            m_release_fences.erase(image);
            m_completed_free.erase(image);
        }
        TipcReplyWords(ctx, {});
    }

    void SubmitInput(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        // Words 2-4 are the A descriptor of the compressed frame (400: 5-7 that of its information
        // block), the data words follow.
        const size_t words = 2 + 3 * ctx.BufferDescriptorA().size();
        const u64 pts = u64{w[words]} | (u64{w[words + 1]} << 32);
        const bool end = (w[words + 2] & 0xFF) != 0;
        Log(ctx, "submit");
        Input input{{}, pts, end};
        if (!ctx.BufferDescriptorA().empty()) {
            const auto data = ctx.ReadBufferA(0);
            input.data.assign(data.begin(), data.end());
        }
        const auto input_size = input.data.size();
        {
            std::scoped_lock lk{m_mutex};
            // The SDK answers busy when the decoder cannot take a packet, and the client retries
            // after the submission-ready event. Taking every packet let a player queue a whole
            // movie: Ocarina of Time's title movie went in at ~330 packets a second (2,600
            // queued), and until the last was in, its pictures came at 20-28 fps, so the video
            // started ~11 s behind its audio. End of stream is never refused.
            if (!m_inputs.Submit(std::move(input))) {
                m_ready->room.store(false, std::memory_order_relaxed);
                if (Nx2VideoTraceEnabled()) {
                    LOG_INFO(Service, "nx2:vdec trace refuse syncpoint={} pts={} queued={}",
                             m_syncpoint, pts, m_inputs.Size());
                }
                // nn::codec's module (111) is HwOpus in ErrorModule
                constexpr Result ResultDecoderBusy{ErrorModule::HwOpus, 3603};
                IPC::ResponseBuilder rb{ctx, 2};
                rb.PushRaw<u32>(ResultDecoderBusy.raw);
                return;
            }
            m_stream_ended = false;
            m_end_queued |= end;
            m_ready->room.store(!m_end_queued && m_inputs.HasRoom(), std::memory_order_relaxed);
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service,
                         "nx2:vdec trace submit syncpoint={} input={} bytes={} pts={} eos={} queued={}",
                         m_syncpoint, m_submitted + 1, input_size, pts, end,
                         m_inputs.Size());
            }
        }
        m_cv.notify_one();
        const u64 id = ++m_submitted;
        TipcReplyWords(ctx, {static_cast<u32>(id), static_cast<u32>(id >> 32)});
    }

    // Flush (8) and Stop (207): drop queued input and frames not yet in an image. Images already
    // handed out keep their place, so the sync values stay in step with the client's ring.
    void Flush(HLERequestContext& ctx) {
        Log(ctx, ctx.GetCommand() == 8 ? "flush" : "stop");
        if (ctx.GetCommand() == 207) {
            m_ready->SetRunning(system.Kernel(), false);
        }
        {
            std::scoped_lock lk{m_mutex};
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service,
                         "nx2:vdec trace {} syncpoint={} inputs={} decoded={} outputs={} "
                         "decoded_frames={} frames_out={} eos={} eos_queued={}",
                         ctx.GetCommand() == 8 ? "flush" : "stop", m_syncpoint, m_inputs.Size(),
                         m_decoded.size(), m_outputs.size(), m_decoded_frames, m_frames_out,
                         m_stream_ended, m_end_queued);
            }
            m_inputs.Clear();
            m_flush = true;
            m_stream_ended = false;
            m_end_queued = false;
            m_clock.Reset();
            m_stream_start.reset();
            m_last_decoded_pts.reset();
            m_ready->room.store(true, std::memory_order_relaxed);
            // Only Stop: Bananza flushes (8) after its movies end and treats every completed
            // fence as a frame to acquire.
            if (ctx.GetCommand() == 207) {
                CompleteHandedFences();
            }
        }
        m_cv.notify_one();
        TipcReplyWords(ctx, {});
    }

    void Finalize(HLERequestContext& ctx) {
        Log(ctx, "finalize");
        m_ready->SetRunning(system.Kernel(), false);
        {
            std::scoped_lock lk{m_mutex};
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service,
                         "nx2:vdec trace finalize syncpoint={} inputs={} decoded={} outputs={} "
                         "decoded_frames={} frames_out={} eos={} eos_queued={}",
                         m_syncpoint, m_inputs.Size(), m_decoded.size(), m_outputs.size(),
                         m_decoded_frames, m_frames_out, m_stream_ended, m_end_queued);
            }
            CompleteHandedFences();
            m_clock.Reset();
            m_stream_start.reset();
            m_last_decoded_pts.reset();
        }
        TipcReplyWords(ctx, {});
    }

    s64 HostTimeUs() const {
        return system.CoreTiming().GetGlobalTimeUs().count();
    }

    // When emulation last resumed from a pause: the movie's audio stopped meanwhile.
    s64 PauseEndUs() const {
        return system.CoreTiming().GetPauseEndTime().count() / 1000;
    }

    // Games such as Ocarina of Time show one decoded frame per frame they draw and never skip
    // one, while the movie's audio plays in real time: below the movie's frame rate the picture
    // falls further behind the sound. Drop decoded frames a later frame has already overtaken
    // (m_mutex held). Returns true when the only frame left is late and more input is queued:
    // decode on before filling an image.
    bool DropOvertakenFrames() {
        if (m_decoded.empty()) {
            return false;
        }
        const auto due = m_clock.Due(HostTimeUs(), PauseEndUs());
        // A frame before the last one the client took: the movie looped or jumped back. The
        // clock restarts when the client takes it; until then every frame would look late.
        if (!due || m_decoded.front().pts < m_clock.LastAcquiredPts() ||
            ClientHeldImages() > MaxHeldForPacing) {
            m_dropped_in_a_row = 0;
            return false;
        }
        while (m_decoded.size() >= 2 && m_dropped_in_a_row < MaxDroppedInARow) {
            const Decoded& front = m_decoded[0];
            const Decoded& next = m_decoded[1];
            if (front.end || !front.picture || next.pts <= front.pts || next.pts > *due) {
                break;
            }
            m_decoded.pop_front();
            ++m_frames_dropped;
            ++m_dropped_in_a_row;
        }
        const Decoded& front = m_decoded.front();
        return m_decoded.size() == 1 && !m_inputs.Empty() && !front.end &&
               m_dropped_in_a_row < MaxDroppedInARow && front.pts + m_frame_interval < *due;
    }

    // Output images the client has acquired and not given back yet (m_mutex held).
    size_t ClientHeldImages() const {
        const size_t ours = m_free.size() + m_outputs.size();
        return m_registered.size() > ours ? m_registered.size() - ours : 0;
    }

    // Advances the decoder's syncpoint to the last value handed out (m_mutex held). The free
    // images keep their place, and the image being written finishes, but their fences are
    // passed, so writing them must not advance the syncpoint again.
    void CompleteHandedFences() {
        if (m_syncpoint == NoSyncpoint) {
            return;
        }
        m_completed_free.insert(m_free.begin(), m_free.end());
        m_writing_completed |= m_writing;
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        const u32 target = m_sync_base + m_handed;
        u32 current = static_cast<u32>(syncpoints.GetGuestSyncpointValue(m_syncpoint));
        if (Nx2VideoTraceEnabled()) {
            LOG_INFO(Service, "nx2:vdec trace complete fences syncpoint={} current={} target={}",
                     m_syncpoint, current, target);
        }
        while (static_cast<s32>(target - current) > 0) {
            syncpoints.IncrementGuest(m_syncpoint);
            ++current;
        }
    }

    void GetOutputInfo(HLERequestContext& ctx) {
        Log(ctx, "output info");
        std::optional<Output> output;
        {
            std::scoped_lock lk{m_mutex};
            if (!m_outputs.empty()) {
                output = m_outputs.front();
                m_outputs.pop_front();
                m_clock.Acquired(HostTimeUs(), output->pts, PauseEndUs(),
                                 Core::g_nx2_present_count.load(std::memory_order_relaxed),
                                 static_cast<s64>(output->frame_interval));
                m_acquired_image = output->image;
            }
        }
        if (!output) {
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service, "nx2:vdec trace output empty syncpoint={} result=0x1c286f",
                         m_syncpoint);
            }
            // Nothing finished: the code the client's own Acquire uses for an empty ring.
            IPC::ResponseBuilder rb{ctx, 2};
            rb.PushRaw<u32>(0x1c286f);
            return;
        }
        const u64 pts_ns = output->pts * 1000;
        if (Nx2VideoTraceEnabled()) {
            LOG_INFO(Service, "nx2:vdec trace output syncpoint={} image={} size={}x{} pts={} eos={}",
                     m_syncpoint, output->image, output->width, output->height, output->pts,
                     output->end);
        }
        TipcReplyWords(ctx, {output->image, output->width, output->height, output->width,
                             output->height, 0, static_cast<u32>(pts_ns),
                             static_cast<u32>(pts_ns >> 32), output->end ? 1U : 0U, 0, 0, 0, 0,
                             0, 0, 0});
    }

    // The decode thread: turns queued input into decoded frames and decoded frames into output
    // images, in order.
    void DecodeLoop() {
        Common::SetCurrentThreadName("nx2:vdec");
        Common::Nx2Activity::Meter activity{
            "video decoder", "nx2:vdec",
            {"inputs", "pictures decoded", "frames out", "frames dropped", "images held by the game",
             "streams ended"}};
        std::unique_ptr<Tegra::Host1x::Nx2VideoDecoder> decoder;
        std::vector<Tegra::Host1x::Nx2Picture> pictures;
        std::vector<u8> bytes;
        std::unique_lock lk{m_mutex};
        while (true) {
            m_cv.wait(lk, [&] {
                return m_quit || m_flush || m_late_fences ||
                       (!m_decoded.empty() && !m_free.empty()) ||
                       (!m_inputs.Empty() && m_decoded.size() < MaxDecodedAhead);
            });
            if (m_quit) {
                return;
            }
            if (m_flush) {
                m_flush = false;
                m_config_sent = false;
                m_decoded.clear();
                m_last_decoded_pts.reset();
                m_dropped_in_a_row = 0;
                if (decoder) {
                    lk.unlock();
                    decoder->Reset();
                    lk.lock();
                }
                continue;
            }
            if (m_late_fences) {
                m_cv.wait_for(lk, std::chrono::milliseconds{4},
                              [&] { return m_quit || !m_late_fences; });
                if (std::exchange(m_late_fences, false)) {
                    CompleteHandedFences();
                }
                continue;
            }
            if (!m_decoded.empty() && !m_free.empty() && !DropOvertakenFrames()) {
                m_dropped_in_a_row = 0;
                Decoded frame = std::move(m_decoded.front());
                m_decoded.pop_front();
                const u32 image = m_free.front();
                m_free.pop_front();
                bool fence_passed = m_completed_free.erase(image) != 0;
                m_writing = true;
                m_writing_completed = false;
                std::optional<Fence> fence;
                if (const auto it = m_release_fences.find(image); it != m_release_fences.end()) {
                    fence = it->second;
                    m_release_fences.erase(it);
                }
                lk.unlock();
                if (fence) {
                    WaitForRelease(*fence);
                }
                const auto [width, height] = WriteImage(decoder.get(), image, frame, bytes);
                lk.lock();
                // Even an image written during a flush counts: the client waits for its value.
                m_outputs.push_back(
                    {image, width, height, frame.pts, frame.end, frame.frame_interval});
                if (frame.end) {
                    m_stream_ended = true;
                    m_end_queued = false;
                    m_ready->room.store(false, std::memory_order_relaxed);
                }
                m_writing = false;
                fence_passed |= m_writing_completed;
                if (!fence_passed) {
                    system.Host1x().GetSyncpointManager().IncrementGuest(m_syncpoint);
                }
                m_last_output = m_outputs.back();
                if (frame.end && m_inputs.Empty() && m_decoded.empty() &&
                    system.GetApplicationProcessProgramID() == Settings::MarioKartWorldProgramId) {
                    DrainFreeAsEndOfStream();
                }
                ++m_frames_out;
                activity.Set(2, m_frames_out);
                activity.Set(3, m_frames_dropped);
                activity.Set(4, ClientHeldImages());
                activity.Add(5, frame.end ? 1 : 0);
                activity.Touch();
                const s64 written_us = HostTimeUs();
                if (!m_stream_start) {
                    m_stream_start = {written_us, frame.pts};
                }
                if (m_frames_out == 1 || (m_frames_out % 600) == 0 || frame.end) {
                    // How far the frames written lag their timestamps since the stream's first.
                    const s64 behind_us =
                        (written_us - m_stream_start->first) -
                        (static_cast<s64>(frame.pts) - static_cast<s64>(m_stream_start->second));
                    LOG_INFO(Service,
                             "{} frame {} ({}x{}, pts {} us{}) in image {}, {} late dropped, "
                             "{} ms behind, client holds {} of {} images",
                             GetServiceName(), m_frames_out, width, height, frame.pts,
                             frame.end ? ", end of stream" : "", image, m_frames_dropped,
                             behind_us / 1000, ClientHeldImages(), m_registered.size());
                }
                if (frame.end) {
                    m_stream_start.reset();
                }
                continue;
            }
            Input input = m_inputs.Pop();
            if (!m_stream_ended && !m_end_queued) {
                m_ready->room.store(m_inputs.HasRoom(), std::memory_order_relaxed);
            }
            std::string codec = m_codec;
            if (codec.empty() && Tegra::Host1x::IsH264Stream(input.data)) {
                codec = "video/avc";
                m_codec = codec;
                LOG_INFO(Service, "{} empty codec, detected H.264 stream: using \"{}\"",
                         GetServiceName(), codec);
            }
            std::vector<u8> config_prefix;
            if (!m_config_sent && !m_config_data.empty() && !input.data.empty()) {
                config_prefix = m_config_data;
                m_config_sent = true;
            }
            if (input.end) {
                m_config_sent = false;
            }
            lk.unlock();
            if (!decoder || decoder->Name() != codec) {
                if (codec.empty()) {
                    LOG_WARNING(Service,
                                "{} input without codec: size {}, pts {}, end {}, first bytes {:02x}",
                                GetServiceName(), input.data.size(), input.pts, input.end,
                                fmt::join(std::span<const u8>{input.data}.first(
                                              std::min(input.data.size(), size_t{16})),
                                          " "));
                }
                decoder = std::make_unique<Tegra::Host1x::Nx2VideoDecoder>(codec);
                activity.Rename("nx2:vdec " + codec);
            }
            pictures.clear();
            activity.Add(0);
            const auto decode_start = std::chrono::steady_clock::now();
            {
                const Common::Nx2Activity::WorkScope decoding{
                    Common::Nx2Activity::Work::VideoDecode, input.pts};
                decoder->Decode(input.data, input.pts, pictures, config_prefix);
                if (input.end) {
                    decoder->Drain(pictures);
                }
            }
            activity.Add(1, pictures.size());
            activity.Touch();
            const auto decode_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - decode_start)
                                       .count();
            lk.lock();
            m_decoded_frames += pictures.size();
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service,
                         "nx2:vdec trace decode syncpoint={} codec={} open={} pts={} eos={} "
                         "pictures={} decoded_frames={} discarded_by_flush={} decode_us={}",
                         m_syncpoint, decoder->Name(), decoder->IsOpen(), input.pts, input.end,
                         pictures.size(), m_decoded_frames, m_flush, decode_us);
            }
            if (m_flush) {
                continue;
            }
            for (auto& picture : pictures) {
                const u64 pts = picture.pts;
                if (m_last_decoded_pts && pts > *m_last_decoded_pts &&
                    pts - *m_last_decoded_pts <= 100'000) {
                    const u64 interval = pts - *m_last_decoded_pts;
                    m_frame_interval = interval;
                    if (!m_decoded.empty() && m_decoded.back().pts == *m_last_decoded_pts) {
                        m_decoded.back().frame_interval = interval;
                    } else if (!m_outputs.empty() && m_outputs.back().pts == *m_last_decoded_pts) {
                        m_outputs.back().frame_interval = interval;
                    } else {
                        m_clock.SetFrameInterval(*m_last_decoded_pts, static_cast<s64>(interval));
                    }
                }
                m_last_decoded_pts = pts;
                m_decoded.push_back({std::move(picture), pts, false, 0});
            }
            if (input.end) {
                // The client stops at the frame marked end of stream; give it one even when the
                // last input held no picture. Kirby Air Riders never shows the marked frame, and
                // when it comes ahead of its time the movie never finishes, so it always gets an
                // empty one after the last picture.
                if (system.GetApplicationProcessProgramID() == Settings::KirbyAirRidersProgramId) {
                    m_decoded.push_back(
                        {std::nullopt, m_last_decoded_pts.value_or(input.pts), true});
                } else if (m_decoded.empty()) {
                    m_decoded.push_back({std::nullopt, input.pts, true});
                } else {
                    m_decoded.back().end = true;
                }
            }
        }
    }

    u32 DrainFreeAsEndOfStream() {
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        if (Nx2VideoTraceEnabled()) {
            LOG_INFO(Service, "nx2:vdec trace synthetic EOS syncpoint={} images={}",
                     m_syncpoint, m_free.size());
        }
        while (!m_free.empty()) {
            const u32 image = m_free.front();
            m_free.pop_front();
            m_release_fences.erase(image);
            m_outputs.push_back({image, m_last_output.width, m_last_output.height, m_last_output.pts, true});
            if (m_completed_free.erase(image) == 0) {
                syncpoints.IncrementGuest(m_syncpoint);
            }
        }
        return static_cast<u32>(syncpoints.GetGuestSyncpointValue(m_syncpoint));
    }

    // Waits (bounded) until the client's reads of an image it gave back have passed.
    void WaitForRelease(const Fence& fence) {
        if (fence.syncpoint >= HostSyncpoints) {
            return;
        }
        auto& syncpoints = system.Host1x().GetSyncpointManager();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{100};
        while (!syncpoints.IsReadyGuest(fence.syncpoint, fence.value) &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        if (Nx2VideoTraceEnabled()) {
            LOG_INFO(Service, "nx2:vdec trace release wait syncpoint={} value={} reached={}",
                     fence.syncpoint, fence.value,
                     syncpoints.IsReadyGuest(fence.syncpoint, fence.value));
        }
    }

    // Writes a decoded frame into an output image; returns the size the frame reports.
    std::pair<u32, u32> WriteImage(Tegra::Host1x::Nx2VideoDecoder* decoder, u32 image_id,
                                   const Decoded& frame, std::vector<u8>& bytes) {
        // Only a decoder image (911) takes a frame. The guest names the image (311/314), and a
        // missing image, a window or native image (429, 1211, 1611) or one
        // replaced since the mutex was read is skipped, never written unlocked.
        const auto image_mutex = m_objects->DecoderMutex(image_id);
        const auto skip = [&](const char* why) -> std::pair<u32, u32> {
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service, "nx2:vdec trace write skipped syncpoint={} image={} {}",
                         m_syncpoint, image_id, why);
            }
            return {m_width, m_height};
        };
        if (!image_mutex) {
            // A missing image (released after 912) is skipped quietly, as a destroyed one is.
            if (!m_objects->IsOtherImage(image_id)) {
                return skip("destroyed");
            }
            static std::atomic<bool> warned{};
            if (!warned.exchange(true, std::memory_order_relaxed)) {
                LOG_WARNING(Service, "nx2:vdec frame for image {}, not a decoder image: skipped",
                            image_id);
            }
            return skip("not a decoder image");
        }
        std::unique_lock image_lock{*image_mutex};
        u64 address{};
        u32 parent{};
        u64 parent_offset{};
        Nx2DecoderImageLayout layout{};
        bool block_linear{};
        {
            std::scoped_lock lk{m_objects->mutex};
            const auto image = m_objects->images.find(image_id);
            if (image == m_objects->images.end() || !image->second.decoder ||
                image->second.decoder_mutex != image_mutex) {
                return skip("destroyed");
            }
            layout = Nx2CalculateDecoderImageLayout(image->second.preference.data());
            block_linear = image->second.gpu_read &&
                           layout.format != Tegra::Host1x::Nx2PictureFormat::Nv12;
            const auto memory = m_objects->memories.find(image->second.memory);
            if (memory != m_objects->memories.end() && memory->second.address != 0 &&
                !Nx2NativeObjects::Holds(memory->second, image->second.offset, layout.size)) {
                Nx2NativeObjects::WarnOutsideMemory("write", image_id, image->second.offset,
                                                    layout.size,
                                                    Nx2NativeObjects::Limit(memory->second));
            } else if (memory != m_objects->memories.end() && memory->second.address != 0) {
                address = memory->second.address + image->second.offset;
                parent = memory->second.parent;
                parent_offset = memory->second.parent_offset + image->second.offset;
            }
        }
        if (!frame.picture || decoder == nullptr || address == 0 ||
            system.ApplicationProcess() == nullptr) {
            if (Nx2VideoTraceEnabled()) {
                LOG_INFO(Service,
                         "nx2:vdec trace write skipped syncpoint={} image={} cpu={:#x} picture={} eos={}",
                         m_syncpoint, image_id, address, frame.picture.has_value(), frame.end);
            }
            return {std::min(m_width, layout.width), std::min(m_height, layout.height)};
        }
        const auto trace_write = [&] {
            if (!Nx2VideoTraceEnabled()) {
                return;
            }
            auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
            auto gpu_address = registry.GpuAddressOf(parent, parent_offset);
            const auto device = registry.DeviceAddressOf(address);
            if (!gpu_address && device && registry.DeviceAddressOfGpu(address) == device) {
                gpu_address = address;
            }
            LOG_INFO(Service,
                     "nx2:vdec trace write syncpoint={} decoded_frames={} output={} codec={} "
                     "image={} cpu={:#x} gpu={:#x} gpu_known={} device={:#x} mapped={} "
                     "format={} block_linear={} pitch={} chroma={:#x} pts={} eos={}",
                     m_syncpoint, m_decoded_frames, m_frames_out + 1, decoder->Name(), image_id,
                     address, gpu_address.value_or(0), gpu_address.has_value(),
                     device.value_or(0), device.has_value(), static_cast<u32>(layout.format),
                     block_linear, layout.pitch, layout.chroma_offset, frame.pts, frame.end);
            std::scoped_lock lk{m_objects->mutex};
            m_objects->last_video_write = Nx2NativeObjects::VideoTrace{
                m_syncpoint, m_decoded_frames, image_id, gpu_address.value_or(0),
                device.value_or(0), frame.pts, decoder->Name()};
        };
        // A frame larger than the image is scaled down to it.
        const u32 width = std::min(frame.picture->width, layout.width);
        const u32 height = std::min(frame.picture->height, layout.height);
        bytes.resize(layout.size);
        auto& memory = system.ApplicationMemory();
        if (block_linear) {
            // Read on the GPU: RGBA (the blit's format 0xd5) in the native block-linear layout,
            // 16-GOB blocks, as our Eden tree writes these images.
            decoder->Render(*frame.picture, Tegra::Host1x::Nx2PictureFormat::Rgba8, width, height,
                            layout.pitch, 0, bytes);
            DumpFrame(image_id, bytes, layout, width, height);
            m_tiled.resize(layout.size);
            Tegra::Texture::SwizzleTexture(m_tiled, bytes, 4, static_cast<u32>(layout.pitch / 4),
                                           layout.height, 1, 4, 0, 1, Nx2NativeGobOrder(system));
            memory.WriteBlock(address, m_tiled.data(), m_tiled.size());
            if (const auto device =
                    Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(address)) {
                system.GPU().InvalidateRegion(*device, m_tiled.size());
            }
#ifdef LICHII_ENABLE_VTX_HLE
            if (Core::NvnHle::HleRunning()) {
                Core::NvnHle::Hle::Runtime::Instance().NotifyHostWrite(address, m_tiled.size());
            }
#endif
            trace_write();
            return {width, height};
        }
        decoder->Render(*frame.picture, layout.format, width, height, layout.pitch,
                        layout.chroma_offset, bytes);
        DumpFrame(image_id, bytes, layout, width, height);
        memory.WriteBlock(address, bytes.data(), layout.pitch * height);
        if (layout.format == Tegra::Host1x::Nx2PictureFormat::Nv12) {
            memory.WriteBlock(address + layout.chroma_offset, bytes.data() + layout.chroma_offset,
                              layout.pitch * ((height + 1) / 2));
        }
        // The game samples the image on the GPU: drop the texture cache's copy of the old frame.
        if (const auto device = Nvidia::Devices::Nx2GpuMemoryRegistry::Get().DeviceAddressOf(address)) {
            system.GPU().InvalidateRegion(*device, layout.size);
        }
        trace_write();
        // A 428/426 that came in while this frame was written didn't see it: relayout it here.
        bool relayout = false;
        if (layout.format != Tegra::Host1x::Nx2PictureFormat::Nv12) {
            std::scoped_lock lk{m_objects->mutex};
            if (const auto image = m_objects->images.find(image_id);
                image != m_objects->images.end()) {
                relayout = image->second.gpu_read;
                image->second.pitch_frame = !relayout;
            }
        }
        if (relayout) {
            Nx2RelayoutDecoderImage(system, address, layout);
        }
#ifdef LICHII_ENABLE_VTX_HLE
        if (Core::NvnHle::HleRunning()) {
            Core::NvnHle::Hle::Runtime::Instance().NotifyHostWrite(address, layout.size);
        }
#endif
        return {width, height};
    }

    // EDEN_NX2_VDEC_DUMP=<dir>: save the luma of every 120th decoded frame, a quarter of its size,
    // as nx2-vdec-image-<id>-<frame>.pgm (apart from how the game shows it).
    void DumpFrame(u32 image_id, const std::vector<u8>& bytes, const Nx2DecoderImageLayout& layout,
                   u32 width, u32 height) {
        static const char* const directory = std::getenv("EDEN_NX2_VDEC_DUMP");
        if (directory == nullptr || (m_frames_out % 120) != 0) {
            return;
        }
        const u32 bpp = layout.format == Tegra::Host1x::Nx2PictureFormat::Nv12 ? 1 : 4;
        const u32 w = width / 4;
        const u32 h = height / 4;
        const std::string path =
            fmt::format("{}/nx2-vdec-image-{}-{:05}.pgm", directory, image_id, m_frames_out + 1);
        if (std::FILE* file = std::fopen(path.c_str(), "wb")) {
            std::fprintf(file, "P5 %u %u 255\n", w, h);
            for (u32 y = 0; y < h; ++y) {
                for (u32 x = 0; x < w; ++x) {
                    std::fputc(bytes[y * 4 * layout.pitch + x * 4 * bpp], file);
                }
            }
            std::fclose(file);
        }
    }

    KernelHelpers::ServiceContext m_context;
    std::shared_ptr<Nx2NativeObjects> m_objects;
    Kernel::KEvent* m_event{};
    std::shared_ptr<Nx2VideoReadyState> m_ready = std::make_shared<Nx2VideoReadyState>();
    std::shared_ptr<Core::Timing::EventType> m_ready_timer;
    u64 m_submitted{};
    u32 m_syncpoint{NoSyncpoint}; ///< Counts finished frames (allocated at the first register)
    u32 m_sync_base{};            ///< Its value before the first frame
    std::vector<u8> m_tiled;      ///< Decode thread: block-linear copy of a frame (WriteImage)

    // Shared with the decode thread.
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::string m_codec;
    std::vector<u8> m_config_data;
    bool m_config_sent{};
    u32 m_width{};
    u32 m_height{};
    u32 m_handed{}; ///< Output images handed out (registered or released) so far
    u64 m_frames_out{};
    u64 m_decoded_frames{};
    u64 m_frames_dropped{};
    Nx2MovieClock m_clock;
    u64 m_frame_interval{16667}; ///< us, from consecutive decoded frames
    std::optional<u64> m_last_decoded_pts;
    u32 m_dropped_in_a_row{};
    std::optional<std::pair<s64, u64>> m_stream_start; ///< Host time (us) and pts of its first frame
    Nx2VideoInputQueue m_inputs;
    std::deque<Decoded> m_decoded;     ///< Waiting for a free output image
    std::deque<u32> m_free;            ///< Output images, in the order the client acquires them
    std::map<u32, Fence> m_release_fences;
    std::set<u32> m_completed_free;    ///< Free images whose fences CompleteHandedFences passed
    bool m_late_fences{};              ///< DecodeLoop completes the fences handed out, after a wait
    bool m_writing{};                  ///< DecodeLoop is writing an image it took from m_free
    bool m_writing_completed{};        ///< CompleteHandedFences passed that image's fence
    std::deque<Output> m_outputs;      ///< Finished, for 213
    std::optional<u32> m_acquired_image; ///< The output image the client acquired last
    std::set<u32> m_registered;        ///< Output images the client has registered
    Output m_last_output{};
    bool m_stream_ended{};             ///< End-of-stream frame handed out, nothing submitted since
    bool m_end_queued{};
    bool m_flush{};
    bool m_quit{};
    std::thread m_worker;
};

#ifdef LICHII_ENABLE_VTX_HLE
inline std::optional<Nx2NativeImageInfo> Nx2DescribeNativeImage(Nx2NativeObjects& objects,
                                                                u32 handle) {
    std::scoped_lock lk{objects.mutex};
    if (const auto decoder = objects.images.find(handle);
        decoder != objects.images.end() && decoder->second.decoder) {
        auto& image = decoder->second;
        const auto memory = objects.memories.find(image.memory);
        if (memory == objects.memories.end() || memory->second.address == 0 ||
            !Nx2NativeObjects::Holds(memory->second, image.offset, image.size)) {
            LOG_WARNING(Service, "nx2:gsv decoder image {}: memory {} is not bound or too small",
                        handle, image.memory);
            return std::nullopt;
        }
        image.gpu_read = true;
        Nx2NativeImageInfo info;
        info.address = memory->second.address;
        info.size = image.size;
        info.descriptor[0] = 1;
        info.descriptor[2] = image.preference[2];
        info.descriptor[8] = 0x01000001;
        info.descriptor[9] = 1;
        info.descriptor[10] = static_cast<u32>(image.offset);
        info.descriptor[11] = static_cast<u32>(image.size);
        return info;
    }
    auto it = objects.images.upper_bound(handle);
    if (it == objects.images.begin()) {
        LOG_WARNING(Service, "nx2:gsv native image {} is not in the table", handle);
        return std::nullopt;
    }
    --it;
    const auto& image = it->second;
    const u64 index = handle - it->first;
    if (index >= image.count || image.size == 0 || image.decoder ||
        index > (std::numeric_limits<u64>::max() - image.offset) / image.size) {
        LOG_WARNING(Service, "nx2:gsv native image {} is not a user image of pool {} (count {})",
                    handle, it->first, image.count);
        return std::nullopt;
    }
    const u64 image_offset = image.offset + index * image.size;
    const auto layout = Nx2CalculateImageLayout(image.preference.data());
    const auto memory_it = objects.memories.find(image.memory);
    if (memory_it == objects.memories.end() || memory_it->second.address == 0) {
        LOG_WARNING(Service, "nx2:gsv native image {}: memory {} is not bound", handle, image.memory);
        return std::nullopt;
    }
    if (layout.size != image.size ||
        !Nx2NativeObjects::Holds(memory_it->second, image_offset, layout.size)) {
        LOG_WARNING(Service, "nx2:gsv native image {} ({:#x}+{:#x}) does not fit memory {} ({:#x})",
                    handle, image_offset, layout.size, image.memory, memory_it->second.size);
        return std::nullopt;
    }
    Nx2NativeImageInfo info;
    info.address = memory_it->second.address + image_offset;
    info.size = layout.size;
    info.descriptor[0] = 1;
    info.descriptor[1] = image.preference[1];
    info.descriptor[2] = image.preference[2];
    info.descriptor[4] = layout.block_height_log2;
    info.descriptor[5] = static_cast<u32>(layout.pitch / 64);
    info.descriptor[8] = 1;
    info.descriptor[9] = 1;
    info.descriptor[11] = static_cast<u32>(layout.size);
    return info;
}

#endif

// Placeholder for the Switch 2 graphics-system server that nn::gsv::BootWithRemoteMemory talks
// to over TIPC. Nothing behind it is emulated: commands succeed and are logged, so boot can show
// what comes next. Commands 202 and 1402 hand out the syncpt and nvsrv sessions the SDK uses.
class INx2GraphicsSystemSession final : public ServiceFramework<INx2GraphicsSystemSession> {
public:
    explicit INx2GraphicsSystemSession(Core::System& system_)
        : ServiceFramework{system_, "nx2:gsv"}, m_context{system_, "nx2:gsv"} {
        RegisterHandlersTipc({
            {4, &INx2GraphicsSystemSession::Stub, "Boot (Switch 2, guessed)"},
            {5, &INx2GraphicsSystemSession::Stub, "Unknown5"},
            {101, &INx2GraphicsSystemSession::Stub, "Unknown101"},
            {202, &INx2GraphicsSystemSession::OpenSyncptSession, "OpenSyncptSession (guessed)"},
            {204, &INx2GraphicsSystemSession::AttachSyncptMemory, "AttachSyncptMemory (guessed)"},
            {305, &INx2GraphicsSystemSession::OpenViSession, "OpenViSession (guessed)"},
            {497, &INx2GraphicsSystemSession::OpenGpuSession, "OpenGpuSession (guessed)"},
            {111, &INx2GraphicsSystemSession::CreateNativeMemory, "CreateNativeMemory"},
            {112, &INx2GraphicsSystemSession::DestroyNativeMemory, "DestroyNativeMemory"},
            {114, &INx2GraphicsSystemSession::BindNativeMemory, "BindNativeMemory"},
            {314, &INx2GraphicsSystemSession::ConfigureWindowImagePool, "DestroyNativeWindowAliasImagePool"},
            {315, &INx2GraphicsSystemSession::ConfigureWindowImagePool, "CreateNativeWindowAliasImagePool"},
            {423, &INx2GraphicsSystemSession::BindNativeGpuMemory, "BindNativeGpuMemory"},
            {429, &INx2GraphicsSystemSession::CreateNativeImage, "CreateNativeImage"},
            {430, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyNativeImage"},
            {426, &INx2GraphicsSystemSession::QueryNativeImage, "MapNativeImage"},
            {427, &INx2GraphicsSystemSession::UnmapNativeImage, "UnmapNativeImage"},
            {428, &INx2GraphicsSystemSession::QueryNativeImage, "QueryNativeImage"},
            {435, &INx2GraphicsSystemSession::CalculateNativeImageSize, "CalculateNativeImageSize"},
            {1402, &INx2GraphicsSystemSession::OpenNvsrvSession, "OpenNvsrvSession (guessed)"},
            {1510, &INx2GraphicsSystemSession::CalculateRequirements, "CalculateRequirements"},
            {991, &INx2GraphicsSystemSession::CalculateDecoderImagePoolBuffer,
             "CalculateDecoderImagePoolBuffer"},
            {901, &INx2GraphicsSystemSession::Stub, "VideoInitialize (guessed)"},
            {902, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSession (guessed)"},
            // Sent after a movie's decoder session finalizes (Ocarina of Time's intro played to
            // its end): the close of the 901 initialize.
            {903, &INx2GraphicsSystemSession::Stub, "VideoFinalize (guessed)"},
            {905, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSessionWithFlag"},
            {906, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSessionWithVersion"},
            {1001, &INx2GraphicsSystemSession::Stub, "VideoInitialize2 (guessed)"},
            {1002, &INx2GraphicsSystemSession::OpenVideoSession, "OpenVideoDecoderSession2 (guessed)"},
            {601, &INx2GraphicsSystemSession::Stub, "CameraInitialize (guessed)"},
            {602, &INx2GraphicsSystemSession::OpenCameraSession, "OpenCameraContext (guessed)"},
            {1201, &INx2GraphicsSystemSession::Stub, "ChatInitialize (guessed)"},
            {1202, &INx2GraphicsSystemSession::OpenChatSession, "OpenChatSession (guessed)"},
            // Same request as 429: nn::chat::gsv::CreateImagePool (GameChat camera images).
            {1211, &INx2GraphicsSystemSession::CreateNativeImage, "CreateChatImagePool (guessed)"},
            {1291, &INx2GraphicsSystemSession::CalculateChatImagePoolSize,
             "CalculateChatImagePoolSize (guessed)"},
            {911, &INx2GraphicsSystemSession::CreateDecoderImage, "CreateDecoderImage"},
            // 912(u32 image id): the video group's x12, freeing one decoder output image (Switch
            // Sports frees its four when its movie ends). Unlisting it stops the decode thread
            // writing frames into memory the game reuses.
            {912, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyDecoderImage"},
            {961, &INx2GraphicsSystemSession::GetCpuImageDescriptor, "GetCpuUserImageDescriptor"},
            // Firmware commands without a known meaning: zeroed replies.
            {11, &INx2GraphicsSystemSession::RegisterClientHandle, "RegisterClientHandle"},
            {113, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown113"},
            {115, &INx2GraphicsSystemSession::QueryGrantedFeatures, "QueryGrantedFeatures"},
            {120, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown120"},
            {121, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown121"},
            {122, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown122"},
            {123, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown123"},
            {124, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown124"},
            {125, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown125"},
            {126, &INx2GraphicsSystemSession::GetSessionFlag, "GetSessionFlag"},
            {131, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown131"},
            {133, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown133"},
            {187, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown187"},
            {201, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission201"},
            {211, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown211"},
            {212, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown212"},
            {213, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown213"},
            {214, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown214"},
            {215, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown215"},
            {301, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission301"},
            {303, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown303"},
            {311, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool311"},
            {312, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool312"},
            {321, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool321"},
            {361, &INx2GraphicsSystemSession::GetCpuImageDescriptor, "GetFeatureCpuImageDescriptor361"},
            {391, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize391"},
            {401, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission401"},
            {402, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission402"},
            {403, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission403"},
            {424, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown424"},
            {425, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown425"},
            {434, &INx2GraphicsSystemSession::AttachGpuAddressSpace, "AttachGpuAddressSpace"},
            {436, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown436"},
            {461, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown461"},
            {462, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown462"},
            {463, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown463"},
            {464, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown464"},
            {465, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown465"},
            {466, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown466"},
            {467, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown467"},
            {468, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown468"},
            {493, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown493"},
            {494, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission494"},
            {603, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown603"},
            {612, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool612"},
            {613, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown613"},
            {614, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown614"},
            {615, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool615"},
            {691, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize691"},
            {801, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission801"},
            {802, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown802"},
            {803, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown803"},
            {811, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool811"},
            {812, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool812"},
            {813, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown813"},
            {814, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown814"},
            {861, &INx2GraphicsSystemSession::GetCpuImageDescriptor, "GetFeatureCpuImageDescriptor861"},
            {891, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize891"},
            {1003, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1003"},
            {1011, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1011"},
            {1012, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1012"},
            {1091, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1091"},
            {1101, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1101"},
            {1102, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1102"},
            {1111, &INx2GraphicsSystemSession::SetFeatureVersion, "SetFeatureVersion"},
            {1112, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1112"},
            {1113, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1113"},
            {1121, &INx2GraphicsSystemSession::OpenGpuTimeSession, "OpenGpuTimeSession"},
            {1203, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1203"},
            {1212, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool1212"},
            {1501, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1501"},
            {1502, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1502"},
            {1503, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1503"},
            {1601, &INx2GraphicsSystemSession::CheckPermission, "CheckPermission1601"},
            {1602, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1602"},
            {1603, &INx2GraphicsSystemSession::StubReplyZeroed, "Unknown1603"},
            {1611, &INx2GraphicsSystemSession::CreateNativeImage, "CreateFeatureImagePool1611"},
            {1612, &INx2GraphicsSystemSession::DestroyNativeImage, "DestroyFeatureImagePool1612"},
            {1691, &INx2GraphicsSystemSession::CalculateChatImagePoolSize, "CalculateFeatureImagePoolSize1691"},
        });
#ifdef LICHII_ENABLE_VTX_HLE
        if (m_nvn_registered) {
            Nx2NativeImageDirectory::Get().Add(
                this, [objects = std::weak_ptr<Nx2NativeObjects>{m_objects}](u32 handle) {
                    const auto locked = objects.lock();
                    return locked ? Nx2DescribeNativeImage(*locked, handle) : std::nullopt;
                });
        }
#endif
    }

    ~INx2GraphicsSystemSession() override {
#ifdef LICHII_ENABLE_VTX_HLE
        if (m_nvn_registered) {
            Nx2NativeImageDirectory::Get().Remove(this);
        }
#endif
        if (m_syncpt_memory != nullptr) {
            system.Host1x().GetSyncpointManager().SetGuestMirror({});
        }
        if (m_syncpt_poll) {
            system.CoreTiming().UnscheduleEvent(m_syncpt_poll);
        }
        for (auto* event : m_syncpt_events) {
            if (event != nullptr) {
                m_context.CloseEvent(event);
            }
        }
    }

private:
    // Feature permission checks (201, 301, 401-403, 1101, 1102, 1501-1503): each tests one bit of
    // the permissions the session was opened with and fails when it is clear. Games only ask for
    // features they are granted.
    void CheckPermission(HLERequestContext& ctx) {
        LOG_DEBUG(Service, "nx2:gsv TIPC {} permission check", ctx.GetCommand());
        TipcReplyWords(ctx, {});
    }

    // 115(u64 requested feature flags): the subset that is granted, which is all of them here.
    // A zeroed reply would deny every feature.
    void QueryGrantedFeatures(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        LOG_INFO(Service, "nx2:gsv TIPC 115 features {:#x}", u64{w[2]} | (u64{w[3]} << 32));
        TipcReplyWords(ctx, {w[2], w[3]});
    }

    // 126: one bit of the session's state (meaning unknown); clear.
    void GetSessionFlag(HLERequestContext& ctx) {
        TipcReplyWords(ctx, {0});
    }

    // 434(u32 id from nx2:gpu 33): the session takes a reference on that GPU address space.
    void AttachGpuAddressSpace(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        LOG_INFO(Service, "nx2:gsv TIPC 434 address space {:#x}", id);
        m_address_spaces.insert(id);
        TipcReplyWords(ctx, {});
    }

    // 11(copy handle): handed over once per session and kept; a second call fails.
    void RegisterClientHandle(HLERequestContext& ctx) {
        if (m_client_handle_registered) {
            LOG_WARNING(Service, "nx2:gsv TIPC 11 called twice");
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(ResultUnknown);
            return;
        }
        m_client_handle_registered = true;
        TipcReplyWords(ctx, {});
    }

    // 1111(u32): a version or mode number the server checks and records.
    void SetFeatureVersion(HLERequestContext& ctx) {
        LOG_INFO(Service, "nx2:gsv TIPC 1111 value {:#x}", ctx.CommandBuffer()[2]);
        TipcReplyWords(ctx, {});
    }

    std::set<u32> m_address_spaces;        ///< Ids attached with 434
    bool m_client_handle_registered = false; ///< Set by 11

    // Index of the first raw data word of a TIPC request: header (2 words), then an optional
    // special header with pid and copy/move handle words.
    static size_t TipcDataOffset(const u32* cmd_buf) {
        if ((cmd_buf[1] & 0x80000000) == 0) {
            return 2;
        }
        const u32 desc = cmd_buf[2];
        return 3 + ((desc & 1) ? 2 : 0) + ((desc >> 1) & 0xF) + ((desc >> 5) & 0xF);
    }

    void Stub(HLERequestContext& ctx) {
        const auto* cmd_buf = ctx.CommandBuffer();
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC {} [2]={:#x} [3]={:#x} [4]={:#x} [5]={:#x}",
                    ctx.GetCommand(), cmd_buf[2], cmd_buf[3], cmd_buf[4], cmd_buf[5]);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // nn::codec::video::detail::ipc::Initialize sends 901, 902, 1001, 1002. 902 and 1002 return
    // a session handle at word 3 and the result at word 4; left to the auto stub, the handle was 0
    // and InitializeVp9Decoder failed with 2001-0114 (title 1 aborts when a movie starts).
    // Newer SDKs (nn::codec::video::detail::InitializeServerContext) send 906(u8, u64 decoder
    // library version) instead of 902; title 4 sends version 0x3'00030000 and aborted with
    // InvalidHandle at its first movie while 906 was auto-stubbed. The SDK of later titles
    // (ipc::Initialize(bool)) sends 905(u8) instead of 902 when its flag is set; the reply is the
    // same. 1001/1002 open the encoder's creator session (CreateVideoEncoderService uses it).
    void OpenVideoSession(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const bool second = ctx.GetCommand() == 1002;
        LOG_INFO(Service, "nx2:gsv TIPC {} [2]={:#x} [3]={:#x} [4]={:#x}, returning a video decoder session",
                 ctx.GetCommand(), w[2], w[3], w[4]);
        ReturnRawSession(system, ctx,
                         std::make_shared<INx2VideoSession>(system, m_objects,
                                                            second ? "nx2:vdec2" : "nx2:vdec"));
    }

    // nn::camera::sdk::CreateCameraContext sends 601() then 602(u64 1), which returns the camera
    // context session (handle at word 3, result at word 4). Auto-stubbed, 602 had no handle, the
    // SDK sent 603 (destroy) and title 1 (1.8.0) aborted with 2034-0000. Its commands are
    // answered by INx2CameraSession.
    void OpenCameraSession(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 602, returning a nx2:camera session");
        ReturnRawSession(system, ctx, std::make_shared<INx2CameraSession>(system));
    }

    // nn::chat::gsv::Initialize sends 1201 then 1202, the same pair as 901/902 and 1001/1002.
    // Left to the auto stub it aborted with 2162-0001 (GameChat), so 1202 gets a session too.
    void OpenChatSession(HLERequestContext& ctx) {
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 1202, returning a nx2:chat session");
        ReturnRawSession(system, ctx, std::make_shared<INx2ChatGsvSession>(system));
    }

    void OpenSyncptSession(HLERequestContext& ctx) {
        // Used by nn::syncpt::sdk::InitializeEx; handle at word 3, result at word 4.
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 202, returning a nx2:syncpt session");
        ReturnRawSession(system, ctx, std::make_shared<INx2SyncptSession>(system));
    }

    void OpenGpuTimeSession(HLERequestContext& ctx) {
        LOG_INFO(Service, "nx2:gsv TIPC 1121, returning a nx2:gpu_time session");
        ReturnRawSession(system, ctx, std::make_shared<INx2GpuTimeSession>(system));
    }

    // nn::syncpt::sdk::InitializeEx sends two transfer memories (0x1000 bytes RW, then 0x2000
    // bytes the client maps read-only) and expects the server to have written a header into the
    // second one: u32 version (must be 1) at +0, u32 base id at +4, u32 count at +8 (the client
    // requires ((count + 0x40) >> 6) - 1 < 0x40), then offsets of: the u64 syncpoint values (RO,
    // +0xc), the RW "armed" summary word (+0x10), the RO summary word (+0x14), the RW armed bits
    // (+0x18) and the RO acknowledge bits (+0x1c).
    // To wait, the client makes its RW bit differ from the RO bit, signals the first returned
    // event (it attaches that handle as writable), and waits on the second until the server makes
    // the bits equal again; it then rereads the value and rearms if the threshold isn't reached.
    // Reply: the two handles (words 3 and 4), then the result.
    static constexpr u32 SyncptValuesOffset = 0x40;   // RO, u64 per syncpoint
    static constexpr u32 SyncptRoSummaryOffset = 0x1040;
    static constexpr u32 SyncptRoBitsOffset = 0x1100; // RO, up to 0x40 u64 words
    static constexpr u32 SyncptRwSummaryOffset = 0x0;
    static constexpr u32 SyncptRwBitsOffset = 0x100;  // RW, up to 0x40 u64 words
    static constexpr u32 HostSyncpoints = 192;        // Tegra::Host1x::SyncpointManager

    void AttachSyncptMemory(HLERequestContext& ctx) {
        // RequestParser doesn't skip TIPC handle words, so read the raw data words.
        const auto* cmd_buf = ctx.CommandBuffer();
        const size_t data = TipcDataOffset(cmd_buf);
        const u32 version_requested = cmd_buf[data];
        const u32 max_syncpoints = std::min<u32>(cmd_buf[data + 1], (0x1000 - 0x40) / 8);
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 204, version={} max_syncpoints={:#x}",
                    version_requested, max_syncpoints);

        auto rw = ctx.GetObjectFromHandle<Kernel::KTransferMemory>(ctx.GetCopyHandle(0));
        auto ro = ctx.GetObjectFromHandle<Kernel::KTransferMemory>(ctx.GetCopyHandle(1));
        if (rw.IsNotNull() && ro.IsNotNull() && ro->GetSize() >= 0x2000) {
            m_syncpt_memory = &ro->GetOwner()->GetMemory();
            m_syncpt_rw = GetInteger(rw->GetSourceAddress());
            m_syncpt_ro = GetInteger(ro->GetSourceAddress());
            m_syncpt_count = max_syncpoints;
            auto& memory = *m_syncpt_memory;
            memory.Write32(m_syncpt_ro + 0x00, 1); // version
            memory.Write32(m_syncpt_ro + 0x04, 0); // base id (guess)
            memory.Write32(m_syncpt_ro + 0x08, max_syncpoints);
            memory.Write32(m_syncpt_ro + 0x0c, SyncptValuesOffset);
            memory.Write32(m_syncpt_ro + 0x10, SyncptRwSummaryOffset);
            memory.Write32(m_syncpt_ro + 0x14, SyncptRoSummaryOffset);
            memory.Write32(m_syncpt_ro + 0x18, SyncptRwBitsOffset);
            memory.Write32(m_syncpt_ro + 0x1c, SyncptRoBitsOffset);
            UpdateSyncptValues();
            // Mirror each guest increment as it happens, before the waits it meets are answered:
            // the client's TryWaitNativeSync reads this page, and a client woken by an answered
            // wait (nx2:syncpt 201) before the next poll read the old value. Yoshi and the
            // Mysterious Book's movie player then aborted on purpose (2162-0001) a few minutes in.
            system.Host1x().GetSyncpointManager().SetGuestMirror(
                [memory = m_syncpt_memory, values = m_syncpt_ro + SyncptValuesOffset,
                 count = std::min(m_syncpt_count, HostSyncpoints)](u32 id, u32 value) {
                    if (id < count) {
                        memory->Write64(values + u64{id} * 8, value);
                    }
                });
            if (!m_syncpt_poll) {
                m_syncpt_poll = Core::Timing::CreateEvent(
                    "nx2:gsv:SyncptPoll",
                    [this](s64, std::chrono::nanoseconds) -> std::optional<std::chrono::nanoseconds> {
                        PollSyncpts();
                        return std::nullopt;
                    });
                system.CoreTiming().ScheduleLoopingEvent(SyncptPollInterval, SyncptPollInterval,
                                                         m_syncpt_poll);
            }
        } else {
            LOG_ERROR(Service, "nx2:gsv TIPC 204: missing syncpt transfer memory");
        }

        if (m_syncpt_events[0] == nullptr) {
            m_syncpt_events[0] = m_context.CreateEvent("nx2:gsv:SyncptRequest");
            m_syncpt_events[1] = m_context.CreateEvent("nx2:gsv:SyncptNotify");
        }
        IPC::ResponseBuilder rb{ctx, 2, 2, 0};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, *m_syncpt_events[0]); // signalled by the client
        rb.PushCopyObjects(ctx, m_syncpt_events[1]->GetReadableEvent());
    }

    // Mirrors Eden's guest syncpoint values into the shared RO page. Returns true if any changed.
    bool UpdateSyncptValues(std::array<u64, 0x40>* changed_ids = nullptr) {
        auto& manager = system.Host1x().GetSyncpointManager();
        bool changed = false;
        manager.WithGuestValuesStable([&] {
            for (u32 id = 0; id < std::min(m_syncpt_count, HostSyncpoints); ++id) {
                const u32 value = manager.GetGuestSyncpointValue(id);
                const u64 address = m_syncpt_ro + SyncptValuesOffset + id * 8;
                if (m_syncpt_memory->Read64(address) != value) {
                    m_syncpt_memory->Write64(address, value);
                    changed = true;
                }
                if (changed_ids != nullptr && id / 64 < changed_ids->size() &&
                    m_syncpt_polled_values[id] != value) {
                    (*changed_ids)[id / 64] |= u64{1} << (id % 64);
                }
                m_syncpt_polled_values[id] = value;
            }
        });
        return changed;
    }

    // Answers every armed wait: the value page is current, so the client rechecks its threshold
    // and rearms if it still has to wait. Acknowledging without a value change costs the client a
    // wakeup per poll, which keeps waits whose syncpoint we never see from hanging.
    void PollSyncpts() {
        if (m_syncpt_memory == nullptr) {
            return;
        }
        const u32 words = (m_syncpt_count + 63) / 64;
        std::array<u64, 0x40> armed{};
        for (u32 w = 0; w < words; ++w) {
            armed[w] = m_syncpt_memory->Read64(m_syncpt_rw + SyncptRwBitsOffset + w * 8);
        }
        std::array<u64, 0x40> changed_ids{};
        UpdateSyncptValues(&changed_ids);
        bool acked = false;
        for (u32 w = 0; w < words; ++w) {
            const u64 ro_address = m_syncpt_ro + SyncptRoBitsOffset + w * 8;
            if (m_syncpt_memory->Read64(ro_address) != armed[w]) {
                m_syncpt_memory->Write64(ro_address, armed[w]);
                acked = true;
            }
            if (w < changed_ids.size() && (armed[w] & changed_ids[w]) != 0) {
                acked = true;
            }
        }
        m_syncpt_memory->Write64(m_syncpt_ro + SyncptRoSummaryOffset,
                                 m_syncpt_memory->Read64(m_syncpt_rw + SyncptRwSummaryOffset));
        if (acked) {
            m_syncpt_events[1]->Signal(system.Kernel());
        }
    }

    // nn::gsv::shim::CalculateRequirements(u64* size, u64* alignment, preference, u32): the 0x40-byte
    // InterModuleUserImagePreference (words 2..17) and a u32 (word 18). A block-linear preference
    // (MakeInterModuleBlockUserImagePreference) holds kind 2 at word 3, (width - 1) | (height - 1)
    // << 16 at word 4, two u32s at words 6-7 and the pixel format at word 8. Reply: result, u64
    // size, u64 alignment; the client raises the alignment to at least 4 KiB and rounds the size.
    void CalculateRequirements(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const auto layout = Nx2CalculateNativeImageRequirements(
            std::span<const u32, 16>{w + 2, 16}, w[18]);
        const auto trace = Core::WindowTrace::Enabled()
                               ? Core::WindowTrace::sessions.Find(ctx.GetThread().GetOwnerProcess())
                               : nullptr;
        if (trace && trace->TakeGsvLog()) {
            LOG_INFO(Service, "Star Fox gsv 1510: session={} tls={:#x} kind={} {}x{} raw_block={} raw_pitch_gobs={} format={} block_format_and_luminance={:#x} count={} -> pitch={:#x} block_rows_log2={} size={:#x} alignment={:#x}",
                     trace->id, GetInteger(ctx.GetThread().GetTlsAddress()), w[3], layout.width, layout.height,
                     w[6], w[7], w[8], w[9], w[18],
                     layout.pitch, layout.block_height_log2, layout.size, layout.alignment);
        }
        LOG_DEBUG(Service, "nx2:gsv 1510 kind={} {}x{} block={} pitch={:#x} format={} -> size={:#x} align={:#x}",
                  w[3], layout.width, layout.height, layout.block_height_log2, layout.pitch, w[8],
                  layout.size, layout.alignment);
        TipcReplyWords(ctx, {static_cast<u32>(layout.size), static_cast<u32>(layout.size >> 32),
                             static_cast<u32>(layout.alignment),
                             static_cast<u32>(layout.alignment >> 32)});
    }

    // nn::codec::CalculateDecoderImagePoolBuffer(size*, alignment*, VideoDecoderImagePreference,
    // u32 count) sends 991(preference[16], u32 count) and reads result, u64 size, u64 alignment;
    // the client raises the alignment to at least 4 KiB and rounds the size up to it. The
    // preference (MakeDecodeImagePreference) holds an output layout code at word 1 (1/4 for
    // format 3, which the movie player uses, read here as NV12) and (width - 1) | (height - 1) << 16
    // at word 2. Left to the auto stub, the reply words keep the request's, so the size became
    // 0x167027f'00000001 and title 1's movie player aborted (main+0x19e5b58) when its first movie
    // started. Sizes are block-linear NV12 (luma, then half-height chroma, 128-row blocks) or 4
    // bytes per pixel for the other codes; nothing is decoded into them yet.
    void CalculateDecoderImagePoolBuffer(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 count = std::max<u32>(w[18], 1);
        const auto checked = Nx2CheckedDecoderPool(w + 2, count);
        if (!checked) {
            const auto asked = Nx2CalculateDecoderImageLayout(w + 2);
            LOG_WARNING(Service, "nx2:gsv 991 decoder image pool refused: code={} {}x{} count={}",
                        asked.code, asked.width, asked.height, count);
            TipcReplyResult(ctx, Kernel::ResultOutOfMemory);
            return;
        }
        const auto& layout = *checked;
        const u64 size = layout.size * count;
        const u64 alignment = 64 * 128;
        LOG_INFO(Service, "nx2:gsv 991 decoder image pool code={} {}x{} count={} -> size={:#x}",
                 layout.code, layout.width, layout.height, count, size);
        TipcReplyWords(ctx, {static_cast<u32>(size), static_cast<u32>(size >> 32),
                             static_cast<u32>(alignment), static_cast<u32>(alignment >> 32)});
    }

    // 435(preference[16], u32 count): result, u64 size of a GPU native image.
    void CalculateNativeImageSize(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const auto total =
            Nx2ImagesSize(Nx2CalculateImageLayout(w + 2).size, std::max<u32>(w[18], 1));
        if (!total) {
            LOG_WARNING(Service, "nx2:gsv 435 refused: count={} overflows the size", w[18]);
            TipcReplyResult(ctx, Kernel::ResultInvalidSize);
            return;
        }
        const u64 size = *total;
        LOG_DEBUG(Service, "nx2:gsv 435 count={} -> size={:#x}", w[18], size);
        TipcReplyWords(ctx, {static_cast<u32>(size), static_cast<u32>(size >> 32)});
    }

    static u64 Pair(const u32* w, size_t i) {
        return u64{w[i]} | (u64{w[i + 1]} << 32);
    }

    // 111(u8 mode at word 2, u64 size): result, u32 native memory id.
    void CreateNativeMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u64 size = Pair(w, 3);
        std::scoped_lock lk{m_objects->mutex};
        const auto taken = m_objects->TakeMemoryId();
        if (!taken) {
            LOG_WARNING(Service, "nx2:gsv 111 CreateNativeMemory refused: no memory ids left");
            TipcReplyResult(ctx, Kernel::ResultOutOfResource);
            return;
        }
        const u32 id = *taken;
        m_objects->memories[id] = {size, 0};
        LOG_INFO(Service, "nx2:gsv 111 CreateNativeMemory mode={} size={:#x} -> id {}", w[2] & 0xFF,
                 size, id);
        TipcReplyWords(ctx, {id});
    }

    void DestroyNativeMemory(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        // The decode thread writes a frame into a decoder image holding only that image's mutex,
        // after it read the image's memory address under m_objects->mutex. Hold the mutexes of
        // the images this memory backs before it goes, taken before m_objects->mutex as
        // WriteImage, 426/428 and 912 take them: a write in flight finishes first, and a later
        // one finds the memory gone and skips its frame.
        std::vector<std::shared_ptr<std::mutex>> image_mutexes;
        {
            std::scoped_lock lk{m_objects->mutex};
            for (const auto& [image_id, image] : m_objects->images) {
                if (image.memory == id && image.decoder_mutex) {
                    image_mutexes.push_back(image.decoder_mutex);
                }
            }
        }
        std::vector<std::unique_lock<std::mutex>> image_locks;
        image_locks.reserve(image_mutexes.size());
        for (const auto& image_mutex : image_mutexes) {
            image_locks.emplace_back(*image_mutex);
        }
        std::vector<DecoderMappingDrop> drops;
        {
            std::scoped_lock lk{m_objects->mutex};
            for (auto& [image_id, image] : m_objects->images) {
                if (image.memory == id &&
                    (image.primary != Nx2NativeObjects::Image::Primary::None ||
                     !image.alias_gpu_vas.empty())) {
                    drops.push_back(TakeDecoderMapping(image));
                }
            }
            m_objects->memories.erase(id);
        }
        // A write that comes now finds the memory gone. Unmapping can wait for the GPU thread,
        // and the decode threads need not wait for it.
        image_locks.clear();
        for (const auto& drop : drops) {
            DropDecoderMapping(drop);
        }
        LOG_DEBUG(Service, "nx2:gsv 112 DestroyNativeMemory id {}", id);
        TipcReplyWords(ctx, {});
    }

    // 114(u32 id, u64 address, u64 size, u64 flags, u64 offset): back native memory with process
    // memory.
    void BindNativeMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        if (!BindMemory(w[2], Pair(w, 3), Pair(w, 5), "114")) {
            TipcReplyResult(ctx, Kernel::ResultInvalidHandle);
            return;
        }
        TipcReplyWords(ctx, {});
    }

    // 423(u32 id, u64 address, u64 size, u32 parent GpuMemoryHandle, u64 offset, ...): back
    // native memory with part of GPU-accessible memory.
    void BindNativeGpuMemory(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        LOG_DEBUG(Service, "nx2:gsv 423 parent={} offset={:#x}", w[7], Pair(w, 8));
        if (!BindMemory(w[2], Pair(w, 3), Pair(w, 5), "423", w[7], Pair(w, 8))) {
            TipcReplyResult(ctx, Kernel::ResultInvalidHandle);
            return;
        }
        TipcReplyWords(ctx, {});
    }

    // Binds a memory 111 created; an id 111 never returned is refused, not created.
    bool BindMemory(u32 id, u64 address, u64 size, const char* command, u32 parent = 0,
                    u64 parent_offset = 0) {
        std::scoped_lock lk{m_objects->mutex};
        const auto found = m_objects->memories.find(id);
        if (found == m_objects->memories.end()) {
            LOG_WARNING(Service, "nx2:gsv {} refused: no native memory {}", command, id);
            return false;
        }
        auto& memory = found->second;
        memory.address = address;
        memory.parent = parent;
        memory.parent_offset = parent_offset;
        memory.bound_size = size;
        memory.bound = true;
        if (memory.size == 0) {
            memory.size = size;
        }
        LOG_INFO(Service, "nx2:gsv {} bind native memory {} at {:#x}+{:#x}", command, id, address,
                 size);
        return true;
    }

    // 429(preference[16], u32 count, u32 memory id): result, u32 native image id.
    void CreateNativeImage(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        std::scoped_lock lk{m_objects->mutex};
        const u32 count = std::max<u32>(w[18], 1);
        const bool chat = ctx.GetCommand() == 1211;
        const auto layout = Nx2CalculateImageLayout(w + 2);
        if (chat && (layout.size > ~u32{0} || layout.size * (count - 1) > ~u32{0})) {
            TipcReplyResult(ctx, Kernel::ResultInvalidSize);
            return;
        }
        // nn::gs::sdk::CalculateNativeImageHandle(pool, i) is pool + i, so keep those free.
        const auto taken =
            count <= Nx2MaxNativeImages ? m_objects->TakeImageIds(count) : std::nullopt;
        if (!taken) {
            LOG_WARNING(Service, "nx2:gsv {} native image refused: count={}", ctx.GetCommand(),
                        count);
            TipcReplyResult(ctx, Kernel::ResultOutOfResource);
            return;
        }
        const u32 id = *taken;
        for (u32 i = 0; i < (chat ? count : 1); ++i) {
            auto& member = m_objects->images[id + i];
            member.memory = w[19];
            std::copy_n(w + 2, member.preference.size(), member.preference.begin());
            member.size = layout.size;
            member.offset = layout.size * i;
            if (chat) {
                member.decoder_mutex = std::make_shared<std::mutex>();
            }
        }
        auto& image = m_objects->images[id];
        image.count = count;
        LOG_INFO(Service,
                 "nx2:gsv {} CreateNativeImage memory={} count={} size={:#x} format={} "
                 "word7={:#x} -> id {}",
                 ctx.GetCommand(), w[19], w[18], image.size, image.preference[6],
                 image.preference[7], id);
        TipcReplyWords(ctx, {id});
    }

    // Pool size of a feature's images (1291 here; 391, 691, 891 and 1691 for the other feature
    // groups, which share the server template).
    // nn::chat::gsv::CalculateRequiredBufferMemory: 1291(preference[16], u32 count), the request
    // of 1510, replies result, u64 size, u64 alignment. Auto-stubbed, the size became 0x1000 and
    // the camera pool (1211) got memory for none of its images.
    void CalculateChatImagePoolSize(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const auto layout = Nx2CalculateImageLayout(w + 2);
        const auto total = Nx2ImagesSize(layout.size, std::max<u32>(w[18], 1));
        if (!total) {
            LOG_WARNING(Service, "nx2:gsv {} refused: {}x{} count={} overflows the size",
                        ctx.GetCommand(), layout.width, layout.height, w[18]);
            TipcReplyResult(ctx, Kernel::ResultInvalidSize);
            return;
        }
        const u64 size = *total;
        LOG_DEBUG(Service, "nx2:gsv 1291 {}x{} count={} -> size={:#x}", layout.width,
                  layout.height, w[18], size);
        TipcReplyWords(ctx, {static_cast<u32>(size), static_cast<u32>(size >> 32),
                             static_cast<u32>(layout.alignment),
                             static_cast<u32>(layout.alignment >> 32)});
    }

    // 428(u32 native image handle) nn::gpu::sdk::QueryNativeImage and 426(u32 handle, u32, u32
    // address space, u8 permission) nn::gpu::sdk::MapNativeImage, used by NVN for images another
    // server created. For pools other than 911 and 1211, reply words 3-4 the GPU address of the
    // image (426 only; GPU == CPU address, see Nx2NativeObjects::Memory), 5-6 the u64 offset of
    // the image in its memory, 7-38 a GpuOunceUserImageDescriptor and 39 the flags. The SDK
    // requires descriptor byte 0x00 == 1, byte 0x20 == 1 and a non-zero size at 0x2c (offset at
    // 0x28); NVN reads (width - 1) | (height - 1) << 16 at 0x08 and the layout kind at 0x24 (1
    // takes RGBA formats 0x25/0x37/0x38, 2 the 0x99-0x9c formats). Block height and pitch use
    // the 429 preference words (0x10, 0x14), a guess.
    void QueryNativeImage(HLERequestContext& ctx) {
        const u32 handle = ctx.CommandBuffer()[2];
        if (QueryMappedImage(ctx, handle)) {
            return;
        }
        std::array<u32, 16> preference{};
        u64 image_offset = 0;
        u64 memory_address = 0;
        {
            std::scoped_lock lk{m_objects->mutex};
            auto it = m_objects->images.upper_bound(handle);
            if (it != m_objects->images.begin()) {
                --it;
                if (handle - it->first < it->second.count) {
                    preference = it->second.preference;
                    image_offset = (handle - it->first) * it->second.size;
                    if (const auto memory = m_objects->memories.find(it->second.memory);
                        memory != m_objects->memories.end()) {
                        memory_address = memory->second.address;
                    }
                }
            }
        }
        const auto layout = Nx2CalculateImageLayout(preference.data());
        const u64 gpu_address = ctx.GetCommand() == 426 ? memory_address + image_offset : 0;
        std::array<u32, 37> words{};
        words[0] = static_cast<u32>(gpu_address);
        words[1] = static_cast<u32>(gpu_address >> 32);
        words[2] = static_cast<u32>(image_offset);
        words[3] = static_cast<u32>(image_offset >> 32);
        u32* const desc = words.data() + 4;
        desc[0] = 1;
        desc[1] = preference[1];
        desc[2] = preference[2];
        desc[4] = layout.block_height_log2;
        desc[5] = static_cast<u32>(layout.pitch / 64);
        desc[8] = 1;
        desc[9] = 1;
        desc[11] = static_cast<u32>(layout.size);
        LOG_WARNING(Service, "(STUBBED) nx2:gsv {} handle={} {}x{} size={:#x} gpu={:#x}",
                    ctx.GetCommand(), handle, layout.width, layout.height, layout.size,
                    gpu_address);
        IPC::ResponseBuilder rb{ctx, static_cast<u32>(2 + words.size())};
        rb.PushRaw<u32>(ResultSuccess.raw);
        for (const u32 w : words) {
            rb.Push<u32>(w);
        }
    }

    // 428 returns the camera pool's base and the image offset in the descriptor. 426 returns
    // the image's GPU address and inclusive last byte, with the offset already applied.
    bool QueryMappedImage(HLERequestContext& ctx, u32 handle) {
        const auto image_mutex = m_objects->DecoderMutex(handle);
        if (!image_mutex) {
            return false;
        }
        std::scoped_lock image_lock{*image_mutex};
        const bool map = ctx.GetCommand() == 426;
        u64 cpu_address{};
        u64 gpu_address{};
        u64 query_base{};
        u64 size{};
        u64 offset{};
        u32 dimensions{};
        bool register_mapping = false;
        bool image_alias = false;
        u64 relayout_address{};
        Nx2DecoderImageLayout relayout_layout{};
        {
            std::unique_lock lk{m_objects->mutex};
            const auto image = m_objects->images.find(handle);
            if (image == m_objects->images.end() || image->second.decoder_mutex != image_mutex) {
                return false;
            }
            const auto memory = m_objects->memories.find(image->second.memory);
            if (memory == m_objects->memories.end() || memory->second.address == 0) {
                if (!image->second.decoder) {
                    lk.unlock();
                    TipcReplyResult(ctx, Kernel::ResultInvalidHandle);
                    return true;
                }
                return false;
            }
            if (!Nx2NativeObjects::Holds(memory->second, image->second.offset,
                                         image->second.size)) {
                Nx2NativeObjects::WarnOutsideMemory("query", handle, image->second.offset,
                                                    image->second.size,
                                                    Nx2NativeObjects::Limit(memory->second));
                // An error, not the native-image reply, which would answer success with the
                // memory's address and a layout past the bound.
                lk.unlock();
                TipcReplyResult(ctx, Kernel::ResultInvalidSize);
                return true;
            }
            if (image->second.decoder) {
                image->second.gpu_read = true;
                if (std::exchange(image->second.pitch_frame, false)) {
                    relayout_address = memory->second.address + image->second.offset;
                    relayout_layout =
                        Nx2CalculateDecoderImageLayout(image->second.preference.data());
                }
            } else {
                query_base = memory->second.address;
            }
            offset = image->second.offset;
            size = image->second.size;
            dimensions = image->second.preference[2];
            if (map) {
                cpu_address = memory->second.address + offset;
                auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
                const auto device = registry.DeviceAddressOf(cpu_address);
                using Backing = Nx2NativeObjects::Backing;
                Backing backing = Backing::None;
                if (device) {
                    const bool identity =
                        image->second.decoder || registry.HasImageIdentity(cpu_address, size);
                    backing = identity ? Backing::Identity : Backing::Other;
                }
                const auto mapping =
                    m_objects->ReserveImageMapping(image->second, cpu_address, backing);
                if (!mapping) {
                    lk.unlock();
                    TipcReplyResult(ctx, Kernel::ResultOutOfResource);
                    return true;
                }
                gpu_address = mapping->address;
                register_mapping = mapping->map;
                image_alias = !image->second.decoder && !image->second.owns_backing;
            }
        }
        if (register_mapping) {
            Nvidia::Devices::Nx2GpuMemoryRegistry::Get().MapAt(gpu_address, cpu_address, size,
                                                               image_alias);
        }
        // Frames decoded before the first 428/426 were written pitch-linear.
        if (relayout_address != 0) {
            Nx2RelayoutDecoderImage(system, relayout_address, relayout_layout);
        }
        LOG_INFO(Service, "nx2:gsv {} native image {} at {:#x}+{:#x}{}", ctx.GetCommand(), handle,
                 gpu_address, size, register_mapping ? ", mapped for the GPU" : "");
        std::array<u32, 37> words{};
        if (map) {
            const u64 last = gpu_address + size - 1;
            words[0] = static_cast<u32>(gpu_address);
            words[1] = static_cast<u32>(gpu_address >> 32);
            words[2] = static_cast<u32>(last);
            words[3] = static_cast<u32>(last >> 32);
        } else {
            words[2] = static_cast<u32>(query_base);
            words[3] = static_cast<u32>(query_base >> 32);
        }
        u32* const desc = words.data() + 4;
        desc[0] = 1;
        desc[2] = dimensions;
        desc[8] = 0x01000001;
        desc[9] = 1;
        desc[10] = map ? 0 : static_cast<u32>(offset);
        desc[11] = static_cast<u32>(size);
        TipcReplyWords(ctx, words);
        return true;
    }

    struct DecoderMappingDrop {
        std::vector<std::pair<u64, u64>> unmaps;
        std::optional<std::pair<u64, u64>> release;
        u32 aliases{};
    };

    // 427(u32 handle, u32 address space, u64 address, u64 last address): undoes a 426. The last
    // unmap of a decoder image drops the GPU mapping 426 made.
    void UnmapNativeImage(HLERequestContext& ctx) {
        using Primary = Nx2NativeObjects::Image::Primary;
        const auto* w = ctx.CommandBuffer();
        const u32 handle = w[2];
        const u64 unmap_va = Pair(w, 4);
        const auto image_mutex = m_objects->DecoderMutex(handle);
        std::unique_lock<std::mutex> image_lock;
        if (image_mutex) {
            image_lock = std::unique_lock{*image_mutex};
        }
        DecoderMappingDrop drop;
        {
            std::scoped_lock lk{m_objects->mutex};
            if (const auto image = m_objects->images.find(handle);
                image != m_objects->images.end()) {
                auto& img = image->second;
                auto alias_it = std::ranges::find(img.alias_gpu_vas, unmap_va);
                if (alias_it != img.alias_gpu_vas.end()) {
                    img.alias_gpu_vas.erase(alias_it);
                    drop.aliases = 1;
                    drop.unmaps.emplace_back(unmap_va, img.size);
                } else if (img.primary != Primary::None) {
                    const auto memory = m_objects->memories.find(img.memory);
                    const u64 cpu_addr = memory != m_objects->memories.end() && memory->second.address != 0
                                             ? memory->second.address + img.offset
                                             : 0;
                    if (unmap_va == 0 || unmap_va == cpu_addr) {
                        if (img.primary == Primary::Owned && cpu_addr != 0) {
                            drop.unmaps.emplace_back(cpu_addr, img.size);
                        }
                        img.primary = Primary::None;
                    }
                }
                if (img.primary == Primary::None && img.alias_gpu_vas.empty() && img.owns_backing) {
                    drop.release = TakeDecoderMapping(img).release;
                }
            }
        }
        LOG_DEBUG(Service, "nx2:gsv 427 image {} [{:#x}, {:#x}]", handle, unmap_va, Pair(w, 6));
        DropDecoderMapping(drop);
        TipcReplyWords(ctx, {});
    }

    // The ranges 426 mapped for an image, if it did; called with m_objects->mutex held.
    DecoderMappingDrop TakeDecoderMapping(Nx2NativeObjects::Image& image) {
        DecoderMappingDrop drop;
        using Primary = Nx2NativeObjects::Image::Primary;
        const auto primary = std::exchange(image.primary, Primary::None);
        drop.aliases = static_cast<u32>(image.alias_gpu_vas.size());
        for (const u64 alias_va : image.alias_gpu_vas) {
            drop.unmaps.emplace_back(alias_va, image.size);
        }
        image.alias_gpu_vas.clear();
        const bool had_backing = std::exchange(image.owns_backing, false);
        const auto memory = m_objects->memories.find(image.memory);
        if (had_backing && memory != m_objects->memories.end() && memory->second.address != 0) {
            const u64 cpu_address = memory->second.address + image.offset;
            if (primary == Primary::Owned) {
                drop.unmaps.emplace_back(cpu_address, image.size);
            }
            drop.release = std::pair{cpu_address, image.size};
        }
        return drop;
    }

    void DropDecoderMapping(const DecoderMappingDrop& drop) {
        if (drop.unmaps.empty() && !drop.release) {
            return;
        }
        auto& registry = Nvidia::Devices::Nx2GpuMemoryRegistry::Get();
        for (const auto& [gpu_va, size] : drop.unmaps) {
            registry.Unmap(gpu_va, size);
        }
        if (drop.release) {
            registry.ReleaseBacking(drop.release->first, drop.release->second);
        }
        if (drop.aliases != 0) {
            std::scoped_lock lk{m_objects->mutex};
            m_objects->ReleaseAliases(drop.aliases);
        }
    }

    // 911(preference[16], u32 count, u32 memory id) (nn::codec::InitializeDecoderImagePool):
    // result, the id of the first of `count` decoder output images; the client names image i of
    // the pool id + i. They share the pool's memory, one image size apart.
    void CreateDecoderImage(HLERequestContext& ctx) {
        const auto* w = ctx.CommandBuffer();
        const u32 count = std::max<u32>(w[18], 1);
        const auto checked = Nx2CheckedDecoderPool(w + 2, count);
        if (!checked) {
            const auto asked = Nx2CalculateDecoderImageLayout(w + 2);
            LOG_WARNING(Service, "nx2:gsv 911 decoder images refused: code={} {}x{} count={}",
                        asked.code, asked.width, asked.height, count);
            TipcReplyResult(ctx, Kernel::ResultOutOfMemory);
            return;
        }
        const auto& layout = *checked;
        std::scoped_lock lk{m_objects->mutex};
        // The client sizes the pool's memory from 991's answer, so the pool must fit in it.
        const auto memory = m_objects->memories.find(w[19]);
        if (memory == m_objects->memories.end() ||
            !Nx2NativeObjects::Holds(memory->second, 0, layout.size * count)) {
            LOG_WARNING(Service,
                        "nx2:gsv 911 decoder images refused: code={} {}x{} count={} do not fit "
                        "memory {}",
                        layout.code, layout.width, layout.height, count, w[19]);
            TipcReplyResult(ctx, Kernel::ResultInvalidSize);
            return;
        }
        const auto taken = m_objects->TakeImageIds(count);
        if (!taken) {
            LOG_WARNING(Service, "nx2:gsv 911 decoder images refused: no image ids left");
            TipcReplyResult(ctx, Kernel::ResultOutOfResource);
            return;
        }
        const u32 first = *taken;
        for (u32 i = 0; i < count; ++i) {
            auto& image = m_objects->images[first + i];
            image.memory = w[19];
            std::copy_n(w + 2, image.preference.size(), image.preference.begin());
            image.size = layout.size;
            image.offset = layout.size * i;
            image.decoder = true;
            image.decoder_mutex = std::make_shared<std::mutex>();
        }
        LOG_INFO(Service, "nx2:gsv 911 decoder images {}..{} code={} {}x{} in memory {}", first,
                 first + count - 1, layout.code, layout.width, layout.height, w[19]);
        TipcReplyWords(ctx, {first});
    }

    // 961(u32 image id): result, the 128-byte nn::gsv::CpuUserImageDescriptor that
    // nn::gs::sdk::ReadUserImage* (behind nn::codec::ReadDecoderOutputImage*) copy an image out
    // with: u8 kind at +0; for the pitch-linear kinds (8 RGBA, 9 BGRA, 10 NV12) the plane's
    // offset into the pool memory (u32 +0x8) and row pitch (u64 +0x10), NV12's chroma plane at
    // +0x18/+0x20. 361 and 861 (u32 pool id, u32 index) are the same for the images of a native
    // pool, block-linear here: kind 11 (RGBA8), the plane's offset and size (u32 +0x8, +0xc), its
    // width in blocks (u32 +0x10) and a block's width and height in pixels (u16 +0x14, +0x16).
    // The SDK gives up on an image of a kind it doesn't know (2243-0128).
    void GetCpuImageDescriptor(HLERequestContext& ctx) {
        using Tegra::Host1x::Nx2PictureFormat;
        const u32 id = ctx.CommandBuffer()[2];
        const u32 index = ctx.GetCommand() == 961 ? 0 : ctx.CommandBuffer()[3];
        std::array<u32, 32> words{};
        {
            std::scoped_lock lk{m_objects->mutex};
            const auto image = m_objects->images.find(id);
            if (image != m_objects->images.end() && image->second.decoder) {
                const auto layout = Nx2CalculateDecoderImageLayout(image->second.preference.data());
                const u64 offset = image->second.offset;
                words[0] = layout.format == Nx2PictureFormat::Nv12    ? 0xa
                           : layout.format == Nx2PictureFormat::Bgra8 ? 0x9
                                                                      : 0x8;
                words[2] = static_cast<u32>(offset);
                words[4] = static_cast<u32>(layout.pitch);
                if (layout.format == Nx2PictureFormat::Nv12) {
                    words[6] = static_cast<u32>(offset + layout.chroma_offset);
                    words[8] = static_cast<u32>(layout.pitch);
                }
            } else if (image != m_objects->images.end() && index < image->second.count &&
                       Nx2IsRgba8Image(image->second.preference)) {
                const auto layout = Nx2CalculateImageLayout(image->second.preference.data());
                constexpr u32 BlockWidth = 64 / 4;
                constexpr u32 GobHeightLog2 = 3;
                // The SDK writes whole GOBs, which a lower block has no room for.
                if (layout.block_height_log2 >= GobHeightLog2) {
                    words[0] = 0xb;
                    words[2] = static_cast<u32>(image->second.offset + index * layout.size);
                    words[3] = static_cast<u32>(layout.size);
                    words[4] = static_cast<u32>(layout.pitch / 64);
                    words[5] = BlockWidth | (1U << (layout.block_height_log2 + 16));
                }
            }
        }
        if (Nx2FirstVideoCommand("nx2:gsv", 961) || words[0] == 0) {
            LOG_INFO(Service, "nx2:gsv {} image {} index {} -> kind {:#x} offset {:#x} pitch {:#x}",
                     ctx.GetCommand(), id, index, words[0], words[2], words[4]);
        }
        TipcReplyWords(ctx, words);
    }

    void DestroyNativeImage(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        if (Nx2VideoTraceEnabled()) {
            LOG_INFO(Service, "nx2:vdec trace destroy image={} command={}", id, ctx.GetCommand());
        }
        u32 count = 1;
        if (ctx.GetCommand() == 1212) {
            std::scoped_lock lk{m_objects->mutex};
            const auto pool = m_objects->images.find(id);
            if (pool != m_objects->images.end() && !pool->second.decoder &&
                pool->second.decoder_mutex) {
                count = pool->second.count;
            }
        }
        for (u32 i = 0; i < count; ++i) {
            DestroyImage(id + i);
        }
        TipcReplyWords(ctx, {});
    }

    void DestroyImage(u32 id) {
        const auto image_mutex = m_objects->DecoderMutex(id);
        std::unique_lock<std::mutex> image_lock;
        if (image_mutex) {
            image_lock = std::unique_lock{*image_mutex};
        }
        DecoderMappingDrop drop;
        {
            std::scoped_lock lk{m_objects->mutex};
            if (const auto image = m_objects->images.find(id); image != m_objects->images.end()) {
                drop = TakeDecoderMapping(image->second);
                m_objects->images.erase(image);
            }
        }
        DropDecoderMapping(drop);
    }

    // 315(u32 image, u32 count) / 314(u32 image): add/remove a window alias image pool.
    void ConfigureWindowImagePool(HLERequestContext& ctx) {
        const u32 id = ctx.CommandBuffer()[2];
        const bool create = ctx.GetCommand() == 315;
        std::scoped_lock lk{m_objects->mutex};
        if (auto it = m_objects->images.find(id); it != m_objects->images.end()) {
            it->second.window_pool = create;
        }
        LOG_INFO(Service, "nx2:gsv {} window image pool image {}", ctx.GetCommand(), id);
        TipcReplyWords(ctx, {});
    }

    void OpenViSession(HLERequestContext& ctx) {
        // Used by nn::vi2::sdk::Initialize; takes one u64, returns a session (handle at word 3,
        // result at word 4).
        const auto* cmd_buf = ctx.CommandBuffer();
        const size_t data = TipcDataOffset(cmd_buf);
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 305 arg={:#x}, returning a nx2:vi2 session",
                    u64{cmd_buf[data]} | (u64{cmd_buf[data + 1]} << 32));
        ReturnRawSession(system, ctx, std::make_shared<INx2Vi2Session>(system, m_objects));
    }

    void OpenGpuSession(HLERequestContext& ctx) {
        // Used by nn::gpu::sdk::BootWithRemoteMemory; takes one u64, returns a session (handle at
        // word 3, result at word 4) that the GPU SDK keeps.
        const auto* cmd_buf = ctx.CommandBuffer();
        const size_t data = TipcDataOffset(cmd_buf);
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 497 arg={:#x}, returning a nx2:gpu session",
                    u64{cmd_buf[data]} | (u64{cmd_buf[data + 1]} << 32));
        ReturnRawSession(system, ctx, std::make_shared<INx2GpuSession>(system));
    }

    void OpenNvsrvSession(HLERequestContext& ctx) {
        // The SDK reads the handle at word 3 and the result at word 4.
        // nvsrv speaks the nvdrv INvDrvServices protocol (Open/Ioctl/Close/...,
        // 13 = SetGraphicsFirmwareMemoryMarginEnabled), so serve it with Eden's nvdrv on the shared
        // module. The nx2: name keeps unknown commands auto-stubbed and logged.
        LOG_WARNING(Service, "(STUBBED) nx2:gsv TIPC 1402, returning an nvdrv-backed nx2:nvsrv session");
        auto module = system.ServiceManager().GetService<Nvidia::NVDRV>("nvdrv", true)->GetModule();
        auto nvsrv = std::make_shared<Nvidia::NVDRV>(system, module, "nx2:nvsrv");
        nvsrv->InitializeForProcess(ctx.GetThread().GetOwnerProcess());
        ReturnRawSession(system, ctx, std::move(nvsrv));
    }

    static constexpr std::chrono::nanoseconds SyncptPollInterval{std::chrono::microseconds{500}};

    std::shared_ptr<Nx2NativeObjects> m_objects{std::make_shared<Nx2NativeObjects>()};
#ifdef LICHII_ENABLE_VTX_HLE
    const bool m_nvn_registered{Core::NvnHle::HleRunning()};
#endif
    KernelHelpers::ServiceContext m_context;
    std::array<Kernel::KEvent*, 2> m_syncpt_events{};
    Core::Memory::Memory* m_syncpt_memory{};
    u64 m_syncpt_rw{};
    u64 m_syncpt_ro{};
    u32 m_syncpt_count{};
    std::array<u32, HostSyncpoints> m_syncpt_polled_values{};
    std::shared_ptr<Core::Timing::EventType> m_syncpt_poll;
};

} // namespace Service
