// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include "common/common_types.h"
#include "common/polyfill_thread.h"

namespace Common {

class Event {
public:
#ifdef _WIN32
    ~Event();
#endif

    void Set() {
        std::scoped_lock lk{mutex};
        if (!is_set) {
            is_set = true;
#ifdef _WIN32
            if (sleepers != 0) {
                WakeSleeper();
            }
#endif
            condvar.notify_one();
        }
    }

    void Wait() {
        std::unique_lock lk{mutex};
        condvar.wait(lk, [&] { return is_set.load(); });
        is_set = false;
    }

    bool WaitFor(const std::chrono::nanoseconds time);

    /// Like WaitFor, but always blocks in the OS. On Windows, WaitFor keeps the thread running
    /// in a hardware wait; this sleeps on a high-resolution waitable timer instead.
    bool SleepFor(const std::chrono::nanoseconds time);

    /// Like WaitFor, but never blocks in the OS: waits in WaitForFlag, so a wake ends within
    /// microseconds of the deadline. For short waits; the thread counts as running throughout.
    bool SpinFor(const std::chrono::nanoseconds time);

    template<class Clock, class Duration>
    bool WaitUntil(const std::chrono::time_point<Clock, Duration> time) {
        std::unique_lock lk{mutex};
        if (!condvar.wait_until(lk, time, [this] { return is_set.load(); }))
            return false;
        is_set = false;
        return true;
    }

    void Reset() {
        std::unique_lock lk{mutex};
        // no other action required, since wait loops on the predicate and any lingering signal will
        // get cleared on the first iteration
        is_set = false;
    }

    [[nodiscard]] bool IsSet() const {
        return is_set;
    }

private:
#ifdef _WIN32
    void WakeSleeper();
#endif

    alignas(64) std::atomic<bool> is_set{false};
    std::condition_variable condvar;
    std::mutex mutex;
#ifdef _WIN32
    void* sleep_wake{};
    u32 sleepers{};
#endif
};

class Barrier {
public:
    explicit Barrier(std::size_t count_) : count(count_) {}

    /// Blocks until all "count" threads have called Sync()
    bool Sync(std::stop_token token = {}) {
        std::unique_lock lk{mutex};
        const std::size_t current_generation = generation;

        if (++waiting == count) {
            generation++;
            waiting = 0;
            condvar.notify_all();
            return true;
        } else {
            condvar.wait(lk, token,
                        [this, current_generation] { return current_generation != generation; });
            return !token.stop_requested();
        }
    }

private:
    std::condition_variable_any condvar;
    std::mutex mutex;
    std::size_t count;
    std::size_t waiting = 0;
    std::size_t generation = 0; // Incremented once each time the barrier is used
};

enum class ThreadPriority : u32 {
    Low = 0,
    Normal = 1,
    High = 2,
    VeryHigh = 3,
    Critical = 4,
};

enum class ThreadPlacement : u32 {
    Default = 0,
    Background = 1,
    Efficiency = 2,
};

void SetCurrentThreadPriority(ThreadPriority new_priority);
void SetCurrentThreadName(const char* name);
void SetCurrentThreadToPerformanceCores();
void SetCurrentThreadToEfficiencyCores();
void SetCurrentThreadToBackgroundWork();
void SetCurrentThreadToAllCores();

enum class PinnedRole : u32 { GpuFront, GpuBack, GuestCore };

/// The experimental pin_gpu_threads setting (Windows and Linux): the split GPU thread's front and
/// back each get a physical performance core of their own and the guest cores keep off those two.
/// On a CPU that gets the four-core plan (CoresForGpuBackCorePinning cores with SMT; Linux only)
/// only the back is pinned, after ReserveGpuBackCore; the front and the guest cores are left as
/// they are. Skipped, with one log line, on other CPUs with fewer than MinCoresForGpuThreadPinning
/// performance cores, with EDEN_HYBRID_CORES=0 (Windows), and on other hosts.
void PinCurrentThread(PinnedRole role);

/// EDEN_NX2_PIN_THREADS (Windows, on unless 0, with 6+ physical cores), used while the
/// pin_gpu_threads setting is off: the split GPU thread's front and back and the Vulkan worker
/// each get a whole physical core, by default cores 1, 2 and 3 of the first core complex, and the
/// guest cores keep off them, so no heavy thread shares their core; the guest cores float over
/// cores 0 and 4-7. EDEN_NX2_PIN_CORES and EDEN_NX2_PIN_GUEST set the layout (thread.cpp).
/// `index`: the guest core.
enum class HostThreadRole : u32 { GpuFront, GpuBack, VulkanWorker, GuestCore };
void PinHostThread(HostThreadRole role, size_t index = 0);

/// Linux: takes `cpus` out of the affinity of every other thread of the process, each keeping the
/// rest of its own mask (a thread whose mask has only those CPUs is left as it is), so that the
/// calling thread can then be pinned to them alone. A thread starts with its creator's mask, so
/// the threads created during the reservation keep off them too, except those the caller creates
/// after pinning itself, which start on them. Every thread's mask is listed first, changing
/// nothing; the threads are then narrowed, and listed again for those created since. Returns how
/// many threads were moved. Returns nothing, with nothing reserved, while a reservation is active,
/// for no CPUs (or none below CPU_SETSIZE), when the caller's mask can't be read, when a CPU to
/// reserve is not in it (offline, as after SMT is turned off, or another program moved the caller
/// off it), when the first listing fails or a live
/// thread's mask can't be read in it (anything but its having exited: nothing has been changed),
/// when the second listing or a mask read in it fails, when a live thread that needed narrowing
/// could not be moved (its write failed, in either pass), when a listed id's ownership cannot be
/// checked (anything but its having exited: a syscall filter refusing the check, for example),
/// while a restore an earlier reservation could not complete is still left, when the listing does
/// not include the calling thread (a /proc of another PID namespace), and on other hosts. Each
/// thread is narrowed from its mask read right before, not the one listed; a thread that changes
/// its own mask between that read and the narrowing write loses that change. A write can fail
/// every time for a thread the kernel refuses to move (its allowed set holds only CPUs being
/// reserved, for example): then every reservation fails, and the back stays unpinned, with a
/// warning naming the thread and the reason. A listing that fails is tried up to three times. After
/// a failed second listing or a failed write, the reservation is undone exactly as
/// ReleaseReservedCpus undoes one (see its rule and limits). It does not throw: the process's
/// listing and reads allocate nothing, and its logs catch their own exceptions. An exception once
/// narrowing has begun takes the same undo and returns nothing, so the caller stays unpinned; one
/// before it returns nothing with nothing changed. It comes from an injected hook in tests (the
/// lister, the ownership check, the reader or the writer), or, on the real path, from no memory
/// for a record the second walk keeps: the thread it was for has no record then, and the undo
/// gives it the reserved CPUs by the inheritance rule, or it stays narrowed if the undo's
/// listing fails too.
std::optional<size_t> ReserveCpusForCurrentThread(std::span<const u32> cpus) noexcept;
/// Gives back what the reservation took. Its only record of a thread is the CPUs it took from it
/// (its mask right before it was narrowed, without the mask it was left with), and the one rule
/// for every thread is: its mask at release, with those CPUs added, written only if that differs.
/// - A thread left as it was narrowed gets its mask from before.
/// - A thread that changed its own mask during the reservation keeps that choice, plus exactly the
///   CPUs taken from it. Nothing is added that it neither had nor has.
/// - A thread the reservation never narrowed (it had none of the reserved CPUs, or only them) is
///   not touched.
/// - The caller's record is its whole mask from before. It gets its mask at release with that
///   added: its mask from before exactly when it pinned itself inside it (as the back does), with
///   any CPU outside it that it pinned itself to kept as well.
/// - A thread the reservation's second walk narrowed (created since its first listing) has the
///   record of what that walk took, like the threads narrowed before.
/// - A thread created during the reservation, which has no record, is taken to have lost the
///   reserved CPUs (it got them from a narrowed creator), or, if its mask has only reserved CPUs,
///   the caller's mask from before (one the pinned caller created). Where its id or mask cannot
///   be checked at release, its record keeps that choice open until a retry can read its mask;
///   what remains is that it stays narrowed until then.
/// A record goes back only to an id that is still a thread of this process. A restore that does
/// not complete (an id or mask that cannot be checked, or a write that fails twice) is kept with
/// what is owed to it, for a saved thread and for one created during the reservation that the
/// release could list, logged, and tried again by the next release and before the next
/// reservation, which reserves nothing while one is left. With no reservation active it only tries
/// those again.
///
/// Limits:
/// - Threads are told apart by id. A thread created during the reservation under an id that an
///   exited one had is given that one's CPUs. A kept record outlives its thread, and should the id
///   come back as another thread of this process (pid wrap-around) before the retry, that thread
///   gets the CPUs added, without a log line (to the retry it looks like the restore it owes).
/// - A thread created during the reservation that someone pinned to a narrow set gets the reserved
///   CPUs added, or, if that set lies inside the reserved CPUs, the caller's whole mask.
/// - A thread created while Release walks the threads may keep its creator's narrowed mask; a
///   process started during the reservation keeps the narrowed mask of the thread that started
///   it; and if the threads can't be listed at release, those created during the reservation that
///   have no record (all but the ones the second walk narrowed) stay as they are (logged).
/// - A restore that keeps failing (a thread the kernel will not move, or one a filter hides) keeps
///   every later reservation from being made: it fails safe, with nothing reserved and the back
///   unpinned, logged on each attempt.
/// - When records of threads created during the reservation are kept and there is no memory to
///   append the saved threads' records to them, those saved threads are not retried: they keep
///   their narrowed masks for good (logged).
/// - A thread created during the reservation whose record cannot be stored at release (no memory
///   for it) is not retried either: it keeps its narrowed mask for good (logged).
/// - Every mask written is built from a read, which leaves out offline CPUs: a CPU that goes
///   offline during the reservation (SMT turned off, for example) is left out of every mask
///   written from then on, and the kernel does not add it back when it returns.
/// It does not throw.
void ReleaseReservedCpus() noexcept;

/// With pin_gpu_threads, on a CPU that gets the four-core plan: reserves the back's physical core
/// with ReserveCpusForCurrentThread. The back calls it as it starts, then pins itself to that
/// core, so threads it creates from then on start on that core until the release. Returns
/// whether the back may pin itself: false only on the four-core plan when nothing was reserved
/// (logged), true when it was or nothing needs reserving.
[[nodiscard]] bool ReserveGpuBackCore() noexcept;
/// ReleaseReservedCpus; the back calls it when it stops.
void ReleaseGpuBackCore() noexcept;

/// Whether ReserveGpuBackCore reserves a core on this machine: the four-core plan (Linux; false
/// elsewhere).
[[nodiscard]] bool ReservesGpuBackCore();
/// Whether PinCurrentThread pins any role on this machine (Linux; false elsewhere).
[[nodiscard]] bool PlansGpuThreadPinning();

void RefreshThreadPolicies();
void PollThreadPolicies();

/// How long to poll before blocking next time, after a wait of `waited` that polled `poll`, with
/// `limit` the longest poll. This is the cpuidle-haltpoll governor's rule (Linux,
/// drivers/cpuidle/governors/haltpoll.c): a wait a longer poll would have caught doubles the poll,
/// and one longer than the limit, which no poll catches, halves it. The poll never drops below an
/// eighth of the limit, so the quickest wake-ups stay cheap.
constexpr std::chrono::nanoseconds NextPollWindow(std::chrono::nanoseconds poll,
                                                  std::chrono::nanoseconds waited,
                                                  std::chrono::nanoseconds limit) {
    if (waited <= poll) {
        return poll;
    }
    if (waited <= limit) {
        return std::min(poll * 2, limit);
    }
    return std::max(poll / 2, limit / 8);
}

/// Waits until flag is true or the deadline passes, and returns the flag. Where the CPU has a
/// user-mode wait on an address (MWAITX on AMD, UMWAIT on Intel) the thread waits in it: a store to
/// the flag's cache line ends the wait within a few hundred nanoseconds, and the core neither
/// issues instructions nor enters the OS meanwhile. Other CPUs yield until then.
bool WaitForFlag(const std::atomic<bool>& flag, std::chrono::steady_clock::time_point deadline);
/// The same for a flag that is set when non-zero.
bool WaitForFlag(const std::atomic<u32>& flag, std::chrono::steady_clock::time_point deadline);

} // namespace Common
