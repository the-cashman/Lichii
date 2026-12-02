// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>

#include "common/common_types.h"
#include "common/nx2_ab.h"

// Forced fence waits (FenceManager::WaitPendingFences(true)) with fences that run their operation
// at once (fence Immediate, or Default below High GPU accuracy).
//
// EDEN_NX2_FENCE_FORCED_WAIT selects what such a wait does:
//   0 (default): the old behaviour. The wait's own fence ran its callback inside SignalFence, so
//      the wait returned at once, before earlier fences' downloads landed (Lichii #2812/#2818:
//      Fire Emblem: Fortune's Weave drew its lit scene black for a frame when the GPU ran behind).
//   1: Lichii #2818. The wait's fence is always delayed: it returns once every earlier fence has
//      retired and its downloads have landed.
//   2: 1, but the Switch 2 semaphore trigger acquire's wait (most of them in that title) only waits
//      for the host GPU to pass the last compute release that ran at once (#2812's
//      EDEN_NX2_FORCED_WAIT_NARROW), and only while no download is in flight (the guard #2812's
//      review asked for); with downloads in flight it takes 1's full wait.
//   arms:<m0>,<m1>,...: in-session A/B (EDEN_NX2_AB_PERIOD): mode m<k> in A/B arm k.
// Every mode is safe to change between two frames: each wait decides on its own.
namespace VideoCore::ForcedWait {

enum class Mode : u8 { Off = 0, Full = 1, Narrow = 2 };

/// Which caller asked for a forced wait (per-site counters, and the narrow wait's site).
enum class Site : u8 {
    Unknown = 0,
    TriggerWait,      ///< Puller::ProcessSemaphoreTriggerMethod, Switch 2 path, waited for
    TriggerQueued,    ///< the same, queued on the back (not waited for by the channel)
    TriggerLegacy,    ///< ProcessSemaphoreTriggerMethod, older loop
    SemaphoreAcquire, ///< Puller::ProcessSemaphoreAcquire
    ResumeAcquire,    ///< Puller::CanResumeAcquire (delayed fences only)
    SyncpointAcquire, ///< Puller::ProcessFenceActionMethod (Acquire)
    Execute,          ///< Puller::ProcessSemaphoreExecute
    QuerySync,        ///< QueryCacheBase::RequestGuestHostSync
    Count,
};

inline thread_local Site t_site = Site::Unknown;
/// Set by KeplerCompute around the SignalFence of a compute semaphore/QMD release.
inline thread_local bool t_compute_release = false;

struct SiteScope {
    explicit SiteScope(Site site) : previous{t_site} {
        t_site = site;
    }
    ~SiteScope() {
        t_site = previous;
    }
    SiteScope(const SiteScope&) = delete;
    SiteScope& operator=(const SiteScope&) = delete;

private:
    Site previous;
};

struct ComputeReleaseScope {
    ComputeReleaseScope() : previous{t_compute_release} {
        t_compute_release = true;
    }
    ~ComputeReleaseScope() {
        t_compute_release = previous;
    }
    ComputeReleaseScope(const ComputeReleaseScope&) = delete;
    ComputeReleaseScope& operator=(const ComputeReleaseScope&) = delete;

private:
    bool previous;
};

struct Config {
    static constexpr size_t MaxArms = 8;
    std::array<Mode, MaxArms> arm_modes{};
    Mode fixed{Mode::Off};
    bool per_arm{};
};

inline Mode ParseMode(const char* text) {
    switch (text[0]) {
    case '1':
        return Mode::Full;
    case '2':
        return Mode::Narrow;
    default:
        return Mode::Off;
    }
}

inline const Config& GetConfig() {
    static const Config config = [] {
        Config c;
        const char* value = std::getenv("EDEN_NX2_FENCE_FORCED_WAIT");
        if (value == nullptr || value[0] == '\0') {
            return c;
        }
        if (std::strncmp(value, "arms:", 5) == 0) {
            c.per_arm = true;
            const char* p = value + 5;
            for (size_t arm = 0; arm < Config::MaxArms && *p != '\0'; ++arm) {
                c.arm_modes[arm] = ParseMode(p);
                while (*p != '\0' && *p != ',') {
                    ++p;
                }
                if (*p == ',') {
                    ++p;
                }
            }
            return c;
        }
        c.fixed = ParseMode(value);
        return c;
    }();
    return config;
}

/// Test hook: a mode that overrides the environment (-1: none).
inline std::atomic<int> g_test_mode{-1};

inline Mode CurrentMode() {
    if (const int test = g_test_mode.load(std::memory_order_relaxed); test >= 0) [[unlikely]] {
        return static_cast<Mode>(test);
    }
    const Config& c = GetConfig();
    if (!c.per_arm) {
        return c.fixed;
    }
    const u32 arm = Common::Nx2Ab::Arm();
    return arm < Config::MaxArms ? c.arm_modes[arm] : Mode::Off;
}

} // namespace VideoCore::ForcedWait
