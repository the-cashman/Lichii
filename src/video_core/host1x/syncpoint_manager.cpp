// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>

#include "common/logging.h"
#include "common/scope_exit.h"
#include "video_core/host1x/syncpoint_manager.h"

namespace Tegra {

namespace Host1x {

SyncpointManager::ActionHandle SyncpointManager::RegisterAction(
    std::atomic<u32>& syncpoint, std::list<RegisteredAction>& action_storage, u32 expected_value,
    std::function<void()>&& action) {
    if (syncpoint.load(std::memory_order_acquire) >= expected_value) {
        action();
        return {};
    }

    {
        std::scoped_lock lk(guard);
        if (syncpoint.load(std::memory_order_relaxed) < expected_value) {
            auto it = action_storage.begin();
            while (it != action_storage.end()) {
                if (it->expected_value >= expected_value) {
                    break;
                }
                ++it;
            }
            return action_storage.emplace(it, expected_value, ++last_action_id, std::move(action))
                ->id;
        }
    }
    // Reached while this waited for the guard: run it without the guard, as Increment does.
    action();
    return {};
}

void SyncpointManager::DeregisterAction(std::list<RegisteredAction>& action_storage,
                                        const ActionHandle& handle) {
    if (handle == 0) {
        return;
    }
    const auto matches = [&handle](const RegisteredAction& action) { return action.id == handle; };
    std::unique_lock lk(guard);
    if (const auto it = std::ranges::find_if(action_storage, matches); it != action_storage.end()) {
        action_storage.erase(it);
        return;
    }
    // An Increment may have taken it out as due. If it has not started it is dropped; if it is
    // running, the cancel returns once it is done, so a cancelled action never acts after its
    // cancel, as when actions ran under the guard. Its own thread can't wait for it.
    while (true) {
        const DueActions* running_in{};
        for (DueActions& due : due_actions) {
            if (const auto it = std::ranges::find_if(due.pending, matches);
                it != due.pending.end()) {
                due.pending.erase(it);
                return;
            }
            if (due.running == handle) {
                running_in = &due;
            }
        }
        if (running_in == nullptr || running_in->thread == std::this_thread::get_id()) {
            return;
        }
        action_done_cv.wait(lk);
    }
}

void SyncpointManager::DeregisterGuestAction(u32 syncpoint_id, const ActionHandle& handle) {
    DeregisterAction(guest_action_storage[syncpoint_id], handle);
}

void SyncpointManager::DeregisterHostAction(u32 syncpoint_id, const ActionHandle& handle) {
    DeregisterAction(host_action_storage[syncpoint_id], handle);
}

void SyncpointManager::IncrementGuest(u32 syncpoint_id) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        LOG_ERROR(HW_GPU, "Ignoring increment of invalid syncpoint {:#x}", syncpoint_id);
        return;
    }
    Increment(syncpoints_guest[syncpoint_id], wait_guest_cv, guest_action_storage[syncpoint_id],
              syncpoint_id);
}

void SyncpointManager::SetGuestMirror(GuestMirror mirror) {
    std::scoped_lock lk(guard);
    guest_mirror = std::move(mirror);
}

void SyncpointManager::IncrementHost(u32 syncpoint_id) {
    if (syncpoint_id >= NUM_MAX_SYNCPOINTS) {
        return;
    }
    Increment(syncpoints_host[syncpoint_id], wait_host_cv, host_action_storage[syncpoint_id]);
}

void SyncpointManager::WaitGuest(u32 syncpoint_id, u32 expected_value) {
    Wait(syncpoints_guest[syncpoint_id], wait_guest_cv, expected_value);
}

void SyncpointManager::WaitHost(u32 syncpoint_id, u32 expected_value) {
    Wait(syncpoints_host[syncpoint_id], wait_host_cv, expected_value);
}

void SyncpointManager::Increment(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv,
                                 std::list<RegisteredAction>& action_storage,
                                 std::optional<u32> mirrored_id) {
    std::unique_lock lk(guard);
    std::optional<DueActions> due;
    if (!action_storage.empty() &&
        action_storage.front().expected_value <= syncpoint.load(std::memory_order_relaxed) + 1) {
        // MSVC's std::list can allocate its sentinel even when it is empty.
        due.emplace();
    }
    if (mirrored_id && guest_mirror) {
        // Before the value is published: the lock-free ready checks in RegisterAction and Wait
        // must not see it ahead of the page.
        guest_mirror(*mirrored_id, syncpoint.load(std::memory_order_relaxed) + 1);
    }
    const u32 new_value{syncpoint.fetch_add(1, std::memory_order_acq_rel) + 1};
    wait_cv.notify_all();
    if (!due) {
        return;
    }
    auto end = action_storage.begin();
    while (end != action_storage.end() && end->expected_value <= new_value) {
        ++end;
    }
    // The due actions run in value order after the guard is released: the composite action can
    // block on the display (AcquireNextImage), and the fencing thread's Increment and the guest's
    // RegisterAction (nx2:syncpt RequestSlotEvent) waited on the guard behind it, freezing Donkey
    // Kong Bananza with presents stopped.
    due->pending.splice(due->pending.end(), action_storage, action_storage.begin(), end);
    due_actions.push_back(*due);
    SCOPE_EXIT {
        const bool was_unlocked = !lk.owns_lock();
        if (was_unlocked) {
            lk.lock();
        }
        due_actions.erase(due_actions.iterator_to(*due));
        if (was_unlocked) {
            action_done_cv.notify_all();
            lk.unlock();
        }
    };
    while (!due->pending.empty()) {
        std::function<void()> action{std::move(due->pending.front().action)};
        due->running = due->pending.front().id;
        due->pending.pop_front();
        lk.unlock();
        action();
        action = nullptr;
        lk.lock();
        due->running = 0;
        action_done_cv.notify_all();
    }
}

bool SyncpointManager::WaitHost(u32 syncpoint_id, u32 expected_value,
                                const std::stop_token& stop_token) {
    std::atomic<u32>& syncpoint = syncpoints_host[syncpoint_id];
    const auto reached = [&] {
        return syncpoint.load(std::memory_order_acquire) >= expected_value;
    };
    if (reached()) {
        return true;
    }
    // The callback notifies under guard, so a stop requested between the waiter's look at the
    // token and its sleep still wakes it. Made before guard is taken: it runs at once when the
    // stop was already requested.
    const std::stop_callback wake{stop_token, [this] {
        std::scoped_lock lk(guard);
        wait_host_cv.notify_all();
    }};
    std::unique_lock lk(guard);
    wait_host_cv.wait(lk, [&] { return reached() || stop_token.stop_requested(); });
    return reached();
}

void SyncpointManager::Wait(std::atomic<u32>& syncpoint, std::condition_variable& wait_cv,
                            u32 expected_value) {
    const auto pred = [&]() { return syncpoint.load(std::memory_order_acquire) >= expected_value; };
    if (pred()) {
        return;
    }

    std::unique_lock lk(guard);
    wait_cv.wait(lk, pred);
}

} // namespace Host1x

} // namespace Tegra
