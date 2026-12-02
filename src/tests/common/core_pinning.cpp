// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <iterator>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "common/core_pinning.h"
#include "common/thread.h"
#include "common/thread_reservation.h"
#if defined(__linux__) && !defined(__ANDROID__)
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <new>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "common/scope_exit.h"
#endif

namespace {

using Common::LogicalProcessor;

// Windows numbers CPU sets from 256 in logical processor order, and every SMT sibling of a core
// reports the logical processor index of the core's first sibling as its CoreIndex.
constexpr u32 FirstCpuSetId = 256;

void AddCores(std::vector<LogicalProcessor>& processors, u32 cores, u32 threads_per_core,
              u8 efficiency_class) {
    for (u32 core = 0; core < cores; ++core) {
        const u32 first = static_cast<u32>(processors.size());
        for (u32 thread = 0; thread < threads_per_core; ++thread) {
            processors.push_back({FirstCpuSetId + first + thread, first, efficiency_class});
        }
    }
}

std::vector<LogicalProcessor> Uniform(u32 cores, u32 threads_per_core) {
    std::vector<LogicalProcessor> processors;
    AddCores(processors, cores, threads_per_core, 0);
    return processors;
}

std::vector<u32> Ids(u32 first, u32 count) {
    std::vector<u32> ids(count);
    for (u32 i = 0; i < count; ++i) {
        ids[i] = FirstCpuSetId + first + i;
    }
    return ids;
}

std::vector<u32> Concat(std::vector<u32> head, const std::vector<u32>& tail) {
    std::ranges::copy(tail, std::back_inserter(head));
    return head;
}

std::vector<u32> Sorted(std::vector<u32> ids) {
    std::ranges::sort(ids);
    return ids;
}

u32 CoreOf(const std::vector<LogicalProcessor>& processors, u32 id) {
    return std::ranges::find(processors, id, &LogicalProcessor::id)->core;
}

void CheckSkipped(const Common::GpuThreadPinning& plan) {
    CHECK(plan.front.empty());
    CHECK(plan.back.empty());
    CHECK(plan.guest.empty());
}

// Front and back each own one whole core, and no guest processor is an SMT sibling of either.
void CheckCoresAreDedicated(const std::vector<LogicalProcessor>& processors,
                            const Common::GpuThreadPinning& plan) {
    REQUIRE(!plan.front.empty());
    REQUIRE(!plan.back.empty());
    const u32 front_core = CoreOf(processors, plan.front.front());
    const u32 back_core = CoreOf(processors, plan.back.front());
    CHECK(front_core != back_core);
    for (const u32 id : plan.front) {
        CHECK(CoreOf(processors, id) == front_core);
    }
    for (const u32 id : plan.back) {
        CHECK(CoreOf(processors, id) == back_core);
    }
    for (const u32 id : plan.guest) {
        CHECK(CoreOf(processors, id) != front_core);
        CHECK(CoreOf(processors, id) != back_core);
    }
}

} // Anonymous namespace

TEST_CASE("Core pinning: 8 cores, 16 threads", "[common][core_pinning]") {
    const auto processors = Uniform(8, 2);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.performance_cores == 8);
    CHECK(plan.front == Ids(2, 2));
    CHECK(plan.back == Ids(4, 2));
    CHECK(plan.guest == Concat(Ids(0, 2), Ids(6, 10)));
    CheckCoresAreDedicated(processors, plan);
}

TEST_CASE("Core pinning: 6 cores, 12 threads", "[common][core_pinning]") {
    const auto processors = Uniform(6, 2);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.performance_cores == 6);
    CHECK(plan.front == Ids(2, 2));
    CHECK(plan.back == Ids(4, 2));
    CHECK(plan.guest == Concat(Ids(0, 2), Ids(6, 6)));
    CheckCoresAreDedicated(processors, plan);
}

TEST_CASE("Core pinning: 6 cores without SMT", "[common][core_pinning]") {
    const auto processors = Uniform(6, 1);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.front == Ids(1, 1));
    CHECK(plan.back == Ids(2, 1));
    CHECK(plan.guest == Concat(Ids(0, 1), Ids(3, 3)));
    CheckCoresAreDedicated(processors, plan);
}

TEST_CASE("Core pinning: hybrid 8 P-cores with SMT and 16 E-cores", "[common][core_pinning]") {
    std::vector<LogicalProcessor> processors;
    AddCores(processors, 8, 2, 1);
    AddCores(processors, 16, 1, 0);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.performance_cores == 8);
    CHECK(plan.front == Ids(2, 2));
    CHECK(plan.back == Ids(4, 2));
    CHECK(plan.guest == Concat(Ids(0, 2), Ids(6, 10)));
    CheckCoresAreDedicated(processors, plan);
}

TEST_CASE("Core pinning: E-cores enumerated first leave the P-cores to the pinned threads",
          "[common][core_pinning]") {
    std::vector<LogicalProcessor> processors;
    AddCores(processors, 4, 1, 0);
    AddCores(processors, 6, 2, 1);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.performance_cores == 6);
    CHECK(plan.front == Ids(6, 2));
    CHECK(plan.back == Ids(8, 2));
    CHECK(plan.guest == Concat(Ids(4, 2), Ids(10, 6)));
    CheckCoresAreDedicated(processors, plan);
}

TEST_CASE("Core pinning: hybrid 4 P-cores and 8 E-cores is skipped", "[common][core_pinning]") {
    std::vector<LogicalProcessor> processors;
    AddCores(processors, 4, 2, 1);
    AddCores(processors, 8, 1, 0);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.performance_cores == 4);
    CheckSkipped(plan);
}

TEST_CASE("Core pinning: 4 cores, 8 threads gives only the back a core", "[common][core_pinning]") {
    const auto processors = Uniform(4, 2);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.performance_cores == 4);
    CHECK(plan.back_core_reserved);
    CHECK(plan.back == Ids(2, 2));
    CHECK(plan.front == Concat(Ids(0, 2), Ids(4, 4)));
    CHECK(plan.guest == plan.front);
    for (const u32 id : plan.guest) {
        CHECK(CoreOf(processors, id) != CoreOf(processors, plan.back.front()));
    }
}

TEST_CASE("Core pinning: other plans leave the back's core unreserved",
          "[common][core_pinning]") {
    CHECK(!Common::PlanGpuThreadPinning(Uniform(6, 2)).back_core_reserved);
    CHECK(!Common::PlanGpuThreadPinning(Uniform(4, 1)).back_core_reserved);
}

TEST_CASE("Core pinning: 4 cores of which one lacks SMT is skipped", "[common][core_pinning]") {
    std::vector<LogicalProcessor> processors;
    AddCores(processors, 3, 2, 0);
    AddCores(processors, 1, 1, 0);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(!plan.back_core_reserved);
    CheckSkipped(plan);
}

TEST_CASE("Core pinning: 4 cores, 4 threads is skipped", "[common][core_pinning]") {
    const auto plan = Common::PlanGpuThreadPinning(Uniform(4, 1));
    CHECK(plan.performance_cores == 4);
    CheckSkipped(plan);
}

TEST_CASE("Core pinning: 2 cores is skipped", "[common][core_pinning]") {
    for (const u32 threads : {1U, 2U}) {
        const auto plan = Common::PlanGpuThreadPinning(Uniform(2, threads));
        CHECK(plan.performance_cores == 2);
        CheckSkipped(plan);
    }
}

TEST_CASE("Core pinning: no processors reported", "[common][core_pinning]") {
    const auto plan = Common::PlanGpuThreadPinning({});
    CHECK(plan.performance_cores == 0);
    CheckSkipped(plan);
}

TEST_CASE("Core pinning: the enumeration order does not change the cores",
          "[common][core_pinning]") {
    const auto ordered = Uniform(8, 2);
    auto reversed = ordered;
    std::ranges::reverse(reversed);
    const auto expected = Common::PlanGpuThreadPinning(ordered);
    const auto plan = Common::PlanGpuThreadPinning(reversed);
    CHECK(Sorted(plan.front) == expected.front);
    CHECK(Sorted(plan.back) == expected.back);
    CHECK(Sorted(plan.guest) == expected.guest);
}

TEST_CASE("Core pinning: sysfs CPU lists", "[common][core_pinning]") {
    using Common::ParseCpuList;
    CHECK(ParseCpuList("0-3,8,10-11") == std::vector<u32>{0, 1, 2, 3, 8, 10, 11});
    CHECK(ParseCpuList("16-23\n") == std::vector<u32>{16, 17, 18, 19, 20, 21, 22, 23});
    CHECK(ParseCpuList("5") == std::vector<u32>{5});
    CHECK(ParseCpuList("").empty());
    CHECK(ParseCpuList("3-1").empty());
    CHECK(ParseCpuList("1,x").empty());
    CHECK(ParseCpuList("0-").empty());
    CHECK(ParseCpuList("0-4294967295").empty());
    CHECK(ParseCpuList("4294967295") == std::vector<u32>{4294967295U});
    CHECK(ParseCpuList("4294967294-4294967295") == std::vector<u32>{4294967294U, 4294967295U});
    CHECK(ParseCpuList("4294967296").empty());
}

TEST_CASE("Core pinning: a 4P+4E CPU whose E-cores rank lower is skipped",
          "[common][core_pinning]") {
    // As LinuxProcessors reports an Intel hybrid CPU without cpu_capacity: the cpu_atom cores at
    // half capacity.
    std::vector<LogicalProcessor> processors;
    AddCores(processors, 4, 2, 128);
    AddCores(processors, 4, 1, 64);
    const auto plan = Common::PlanGpuThreadPinning(processors);
    CHECK(plan.performance_cores == 4);
    CheckSkipped(plan);
}

#if defined(__linux__) && !defined(__ANDROID__)
namespace {

cpu_set_t ThreadMask(pid_t tid) {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    REQUIRE(sched_getaffinity(tid, sizeof(mask), &mask) == 0);
    return mask;
}

// A thread of the test process may exit while the test runs (one a library started).
std::optional<cpu_set_t> MaskIfAlive(pid_t tid) {
    cpu_set_t mask;
    if (sched_getaffinity(tid, sizeof(mask), &mask) != 0) {
        return std::nullopt;
    }
    return mask;
}

std::vector<std::pair<pid_t, cpu_set_t>> ProcessMasks() {
    std::vector<std::pair<pid_t, cpu_set_t>> masks;
    for (const auto& entry : std::filesystem::directory_iterator{"/proc/self/task"}) {
        const pid_t tid = static_cast<pid_t>(std::stoi(entry.path().filename().string()));
        if (const auto mask = MaskIfAlive(tid)) {
            masks.emplace_back(tid, *mask);
        }
    }
    return masks;
}

cpu_set_t MaskOf(std::span<const u32> cpus) {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    for (const u32 cpu : cpus) {
        CPU_SET(cpu, &mask);
    }
    return mask;
}

// A thread that reports its id and waits until told to finish; it sets its own mask first if
// given one, and otherwise keeps the mask it started with, its creator's.
class HelperThread {
public:
    explicit HelperThread(std::optional<cpu_set_t> mask = std::nullopt) {
        thread = std::thread([this, mask] {
            if (mask) {
                sched_setaffinity(0, sizeof(*mask), &*mask);
            }
            Run();
        });
        Started();
    }
    ~HelperThread() {
        Finish();
        thread.join();
        // join returns before the thread leaves /proc/self/task: a listing right after would
        // still see it (and narrow it, or try to), so the next case's counts would include it.
        // Bounded, in case a new thread of the process gets the id meanwhile.
        const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds{1};
        while (tid != 0 && syscall(SYS_tgkill, getpid(), tid, 0) == 0 &&
               std::chrono::steady_clock::now() < give_up) {
            std::this_thread::sleep_for(std::chrono::microseconds{50});
        }
    }
    pid_t Id() const {
        return tid;
    }
    /// Has the helper create a helper of its own, which starts with the helper's mask.
    pid_t Spawn() {
        std::unique_lock lock{mutex};
        spawn = true;
        changed.notify_all();
        changed.wait(lock, [this] { return child_tid != 0; });
        return child_tid;
    }

private:
    void Run() {
        std::unique_lock lock{mutex};
        tid = gettid();
        changed.notify_all();
        std::optional<HelperThread> child;
        while (!done) {
            changed.wait(lock, [this, &child] { return done || (spawn && !child); });
            if (spawn && !child && !done) {
                lock.unlock();
                child.emplace();
                lock.lock();
                child_tid = child->Id();
                changed.notify_all();
            }
        }
        lock.unlock();
        child.reset();
    }
    void Started() {
        std::unique_lock lock{mutex};
        changed.wait(lock, [this] { return tid != 0; });
    }
    void Finish() {
        std::scoped_lock lock{mutex};
        done = true;
        changed.notify_all();
    }

    std::mutex mutex;
    std::condition_variable changed;
    pid_t tid{};
    pid_t child_tid{};
    bool spawn{};
    bool done{};
    std::thread thread;
};

} // Anonymous namespace

// Reserves two of the CPUs this process may run on, whatever the host: the threads keep their
// own masks less those two, and get exactly their old masks back.
TEST_CASE("Core pinning: a reservation keeps each thread's own mask and restores it",
          "[common][core_pinning]") {
    const cpu_set_t allowed = ThreadMask(0);
    std::vector<u32> cpus;
    for (u32 cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &allowed)) {
            cpus.push_back(cpu);
        }
    }
    if (cpus.size() < 4) {
        SKIP("needs at least four CPUs, this process may use " << cpus.size());
    }
    const std::vector<u32> reserved{cpus[cpus.size() - 2], cpus[cpus.size() - 1]};
    const cpu_set_t reserved_mask = MaskOf(reserved);
    // Threads that start off the reserved CPUs, on one of them alone, and over both and one other.
    const HelperThread off{MaskOf(std::vector<u32>{cpus[0]})};
    const HelperThread inside{MaskOf(std::vector<u32>{reserved[0]})};
    const HelperThread across{MaskOf(std::vector<u32>{cpus[1], reserved[0], reserved[1]})};
    HelperThread creator{};
    const auto before = ProcessMasks();

    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    CHECK(Common::ReserveCpusForCurrentThread(reserved).value_or(0) >= 2);
    CHECK(!Common::ReserveCpusForCurrentThread(reserved)); // a second one changes nothing
    for (const auto& [tid, mask] : before) {
        const auto during = MaskIfAlive(tid);
        if (!during) {
            continue;
        }
        if (tid == gettid() || tid == inside.Id()) {
            // The caller is left for its own pinning; the other would be left with no CPU.
            CHECK(CPU_EQUAL(&*during, &mask));
            continue;
        }
        // Its own mask less the reserved CPUs.
        cpu_set_t overlap;
        CPU_AND(&overlap, &mask, &reserved_mask);
        cpu_set_t expected;
        CPU_XOR(&expected, &mask, &overlap);
        CHECK(CPU_EQUAL(&*during, &expected));
    }
    const cpu_set_t across_during = ThreadMask(across.Id());
    const cpu_set_t across_expected = MaskOf(std::vector<u32>{cpus[1]});
    CHECK(CPU_EQUAL(&across_during, &across_expected));

    // Created during the reservation: by a narrowed thread, it starts narrowed and gets the
    // reserved CPUs back; by the caller once pinned to the reserved CPUs, as the back does, it
    // starts on them and gets the caller's old mask.
    const pid_t from_narrowed = creator.Spawn();
    cpu_set_t narrowed_expected = allowed;
    for (const u32 cpu : reserved) {
        CPU_CLR(cpu, &narrowed_expected);
    }
    const cpu_set_t from_narrowed_during = ThreadMask(from_narrowed);
    CHECK(CPU_EQUAL(&from_narrowed_during, &narrowed_expected));
    const cpu_set_t caller_before = ThreadMask(0);
    REQUIRE(sched_setaffinity(0, sizeof(reserved_mask), &reserved_mask) == 0);
    std::optional<HelperThread> from_pinned_caller;
    from_pinned_caller.emplace();
    const cpu_set_t from_pinned_during = ThreadMask(from_pinned_caller->Id());
    CHECK(CPU_EQUAL(&from_pinned_during, &reserved_mask));

    Common::ReleaseReservedCpus();
    for (const auto& [tid, mask] : before) {
        if (const auto after = MaskIfAlive(tid)) {
            CHECK(CPU_EQUAL(&*after, &mask));
        }
    }
    const cpu_set_t from_narrowed_after = ThreadMask(from_narrowed);
    CHECK(CPU_EQUAL(&from_narrowed_after, &allowed));
    const cpu_set_t from_pinned_after = ThreadMask(from_pinned_caller->Id());
    CHECK(CPU_EQUAL(&from_pinned_after, &caller_before));
    Common::ReleaseReservedCpus(); // a second release changes nothing
    for (const auto& [tid, mask] : before) {
        if (const auto after = MaskIfAlive(tid)) {
            CHECK(CPU_EQUAL(&*after, &mask));
        }
    }
}

namespace {

// The CPUs this process may use, and two of them to reserve; nothing if there are fewer than four.
std::optional<std::pair<std::vector<u32>, std::vector<u32>>> ReservableCpus() {
    const cpu_set_t allowed = ThreadMask(0);
    std::vector<u32> cpus;
    for (u32 cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &allowed)) {
            cpus.push_back(cpu);
        }
    }
    if (cpus.size() < 4) {
        return std::nullopt;
    }
    std::vector<u32> reserved{cpus[cpus.size() - 2], cpus[cpus.size() - 1]};
    return std::pair{std::move(cpus), std::move(reserved)};
}

void CheckMasksAsBefore(const std::vector<std::pair<pid_t, cpu_set_t>>& before) {
    for (const auto& [tid, mask] : before) {
        if (const auto now = MaskIfAlive(tid)) {
            CHECK(CPU_EQUAL(&*now, &mask));
        }
    }
}

// After a failed reservation, a real one still works and is undone.
void CheckReserveAndReleaseWork(std::span<const u32> reserved,
                                const std::vector<std::pair<pid_t, cpu_set_t>>& before) {
    CHECK(Common::ReserveCpusForCurrentThread(reserved).has_value());
    Common::ReleaseReservedCpus();
    CheckMasksAsBefore(before);
}

// A ThreadAccess made of std::function members, for tests: each defaults to the process's own.
bool RealList(const std::function<void(int)>& visit) {
    const auto real = Common::detail::ProcessThreadAccess();
    return real.list(
        real.context,
        [](void* p, int tid) { (*static_cast<const std::function<void(int)>*>(p))(tid); },
        const_cast<void*>(static_cast<const void*>(&visit)));
}
Common::detail::AffinityRead RealRead(int tid, void* mask, std::size_t size) {
    const auto real = Common::detail::ProcessThreadAccess();
    return real.read(real.context, tid, mask, size);
}
Common::detail::ThreadOwnership RealOwner(int tid) {
    const auto real = Common::detail::ProcessThreadAccess();
    return real.owner(real.context, tid);
}
Common::detail::AffinityWrite RealWrite(int tid, const void* mask, std::size_t size) {
    const auto real = Common::detail::ProcessThreadAccess();
    return real.write(real.context, tid, mask, size);
}
struct TestAccess {
    std::function<bool(const std::function<void(int)>&)> list = RealList;
    std::function<Common::detail::ThreadOwnership(int)> owner = RealOwner;
    std::function<Common::detail::AffinityRead(int, void*, std::size_t)> read = RealRead;
    std::function<Common::detail::AffinityWrite(int, const void*, std::size_t)> write = RealWrite;

    Common::detail::ThreadAccess Get() {
        return {&List, &Owner, &Read, &Write, this};
    }

private:
    static bool List(void* self, void (*visit)(void*, int), void* visit_context) {
        return static_cast<TestAccess*>(self)->list([&](int tid) { visit(visit_context, tid); });
    }
    static Common::detail::ThreadOwnership Owner(void* self, int tid) {
        return static_cast<TestAccess*>(self)->owner(tid);
    }
    static Common::detail::AffinityRead Read(void* self, int tid, void* mask, std::size_t size) {
        return static_cast<TestAccess*>(self)->read(tid, mask, size);
    }
    static Common::detail::AffinityWrite Write(void* self, int tid, const void* mask,
                                               std::size_t size) {
        return static_cast<TestAccess*>(self)->write(tid, mask, size);
    }
};

/// A write that fails, as a live thread the kernel refuses to move (EINVAL) would.
Common::detail::AffinityWrite RefusedWrite(int, const void*, std::size_t) {
    return Common::detail::AffinityWrite::Failed;
}

} // Anonymous namespace

TEST_CASE("Core pinning: a failed second listing undoes the reservation, an unvisited child too",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    HelperThread creator{};
    const auto before = ProcessMasks();
    // Restores the main thread only: the helpers end with the test, and every other thread's mask
    // is checked below.
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // The first listing works; the second fails on every attempt, after the creator (narrowed by
    // then) has created a child the listing never reaches; the rollback's listing works.
    int calls = 0;
    pid_t child = 0;
    TestAccess failing;
    failing.list = [&](const std::function<void(int)>& visit) {
        ++calls;
        if (calls == 2) {
            child = creator.Spawn();
        }
        if (calls >= 2 && calls <= 4) {
            return false;
        }
        return RealList(visit);
    };
    CHECK(!Common::detail::ReserveCpusForCurrentThread(cpus->second, failing.Get()));
    CHECK(calls == 5); // one, three attempts, and the rollback's
    REQUIRE(child != 0);
    CheckMasksAsBefore(before);
    // The child started with its narrowed creator's mask; the rollback gave the reserved CPUs back.
    const cpu_set_t child_after = ThreadMask(child);
    CHECK(CPU_EQUAL(&child_after, &allowed));
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: an unreadable mask in the second listing undoes the reservation",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    HelperThread creator{};
    const auto before = ProcessMasks();
    // Restores the main thread only: the helpers end with the test, and every other thread's mask
    // is checked below.
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // A child created between the two listings, whose mask the second walk can't read once (not
    // because it exited): the reservation must fail and be undone, the child included.
    int calls = 0;
    pid_t child = 0;
    bool failed_once = false;
    TestAccess failing;
    failing.list = [&](const std::function<void(int)>& visit) {
        if (++calls == 2) {
            child = creator.Spawn();
        }
        return RealList(visit);
    };
    failing.read = [&](int tid, void* mask, std::size_t size) {
        if (tid == child && child != 0 && !failed_once) {
            failed_once = true;
            return Common::detail::AffinityRead::Failed;
        }
        return RealRead(tid, mask, size);
    };
    CHECK(!Common::detail::ReserveCpusForCurrentThread(cpus->second, failing.Get()));
    CHECK(failed_once);
    CheckMasksAsBefore(before);
    const cpu_set_t child_after = ThreadMask(child);
    CHECK(CPU_EQUAL(&child_after, &allowed));
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: an unreadable mask in the first listing changes nothing",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread other{};
    const auto before = ProcessMasks();
    // Restores the main thread only: the helpers end with the test, and every other thread's mask
    // is checked below.
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    TestAccess failing;
    failing.read = [&](int tid, void* mask, std::size_t size) {
        if (tid == other.Id()) {
            return Common::detail::AffinityRead::Failed;
        }
        return RealRead(tid, mask, size);
    };
    CHECK(!Common::detail::ReserveCpusForCurrentThread(cpus->second, failing.Get()));
    CheckMasksAsBefore(before);
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: a second listing that fails once is tried again without counting twice",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread off{MaskOf(std::vector<u32>{cpus->first[0]})};
    const auto before = ProcessMasks();
    // Restores the main thread only: the helpers end with the test, and every other thread's mask
    // is checked below.
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // Both reservations list only the caller and this case's own threads, so the counts depend
    // on nothing else the process runs (a library's worker starting or exiting meanwhile).
    std::optional<HelperThread> late;
    const pid_t self = gettid();
    const auto list_own = [&](const std::function<void(int)>& visit) {
        return RealList([&](int tid) {
            if (tid == self || tid == off.Id() || (late && tid == late->Id())) {
                visit(tid);
            }
        });
    };
    // A clean reservation's count, for comparison: `off` keeps its one unreserved CPU, so 0.
    TestAccess own;
    own.list = list_own;
    const auto clean = Common::detail::ReserveCpusForCurrentThread(cpus->second, own.Get());
    REQUIRE(clean.has_value());
    CHECK(*clean == 0);
    // Released through the same listing: the real one would take every unrelated thread for one
    // created during the reservation.
    Common::detail::ReleaseReservedCpus(own.Get());
    CheckMasksAsBefore(before);
    // Before the second listing, the caller (never narrowed) creates a thread, which starts with
    // the caller's whole mask: the second listing's first attempt narrows it and then fails, the
    // second attempt sees it again, narrowed already, and succeeds. Counted once, not twice.
    int calls = 0;
    TestAccess flaky;
    flaky.list = [&](const std::function<void(int)>& visit) {
        if (++calls == 2) {
            late.emplace();
            (void)list_own(visit);
            return false;
        }
        return list_own(visit);
    };
    const auto count = Common::detail::ReserveCpusForCurrentThread(cpus->second, flaky.Get());
    REQUIRE(count.has_value());
    CHECK(calls == 3);
    // The late thread, narrowed exactly once.
    CHECK(*count == 1);
    REQUIRE(late.has_value());
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    const cpu_set_t late_during = ThreadMask(late->Id());
    CHECK(CPU_EQUAL(&late_during, &narrowed));
    Common::detail::ReleaseReservedCpus(own.Get());
    CheckMasksAsBefore(before);
    const cpu_set_t late_after = ThreadMask(late->Id());
    CHECK(CPU_EQUAL(&late_after, &allowed));
}

TEST_CASE("Core pinning: a thread that cannot be moved off the reserved CPUs fails the reservation",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // A thread created after the first listing, found by the second walk: its narrowing write is
    // refused, as the kernel refuses a thread whose allowed set shrank to the reserved CPUs.
    std::optional<HelperThread> late;
    int calls = 0;
    TestAccess stuck;
    stuck.list = [&](const std::function<void(int)>& visit) {
        if (++calls == 2) {
            late.emplace();
        }
        return RealList(visit);
    };
    stuck.write = [&](int tid, const void* mask, std::size_t size) {
        return late && tid == late->Id() ? RefusedWrite(tid, mask, size)
                                         : RealWrite(tid, mask, size);
    };
    const auto count = Common::detail::ReserveCpusForCurrentThread(cpus->second, stuck.Get());
    CHECK_FALSE(count.has_value());
    // The first listing, the second (which failed on the late thread), and the undo's.
    CHECK(calls == 3);
    REQUIRE(late.has_value());
    // Undone: every thread has its mask back, the stuck one never lost its own, and nothing is
    // reserved (a real reservation works).
    CheckMasksAsBefore(before);
    const cpu_set_t late_after = ThreadMask(late->Id());
    CHECK(CPU_EQUAL(&late_after, &allowed));
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: a thread that cannot be moved in the first pass fails the reservation",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread stuck_thread{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // It exists at the first listing, and its narrowing write in the first pass is refused.
    int calls = 0;
    TestAccess stuck;
    stuck.list = [&](const std::function<void(int)>& visit) {
        ++calls;
        return RealList(visit);
    };
    stuck.write = [&](int tid, const void* mask, std::size_t size) {
        return tid == stuck_thread.Id() ? RefusedWrite(tid, mask, size)
                                        : RealWrite(tid, mask, size);
    };
    const auto count = Common::detail::ReserveCpusForCurrentThread(cpus->second, stuck.Get());
    CHECK_FALSE(count.has_value());
    // The first listing, then the undo's: the failure comes before the second listing.
    CHECK(calls == 2);
    CheckMasksAsBefore(before);
    const cpu_set_t stuck_after = ThreadMask(stuck_thread.Id());
    CHECK(CPU_EQUAL(&stuck_after, &allowed));
    CheckReserveAndReleaseWork(cpus->second, before);
}

namespace {
/// A child process that waits until the test closes its pipe: an id that is surely not a thread of
/// this process while it is held. It sets no core dump and touches nothing.
struct ForeignProcess {
    ForeignProcess() {
        REQUIRE(pipe(fds) == 0);
        pid = fork();
        // The child runs no Catch2 code (a child of a threaded process): it only waits and exits.
        if (pid == 0) {
            const rlimit no_core{0, 0};
            (void)setrlimit(RLIMIT_CORE, &no_core);
            close(fds[1]);
            char byte;
            // Returns once the test closes its end; a signal interrupting it does not end the wait.
            while (read(fds[0], &byte, 1) < 0 && errno == EINTR) {
            }
            _exit(0);
        }
        if (pid < 0) {
            close(fds[0]);
            close(fds[1]);
        }
        REQUIRE(pid > 0);
        close(fds[0]);
    }
    ~ForeignProcess() {
        close(fds[1]);
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
    }
    int fds[2]{};
    pid_t pid{};
};
} // namespace

TEST_CASE("Core pinning: an id that is not a thread of this process is neither read nor written",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // Every listing also reports a live child process's id, as a listing would an id reissued to
    // another process's thread since it was taken. The reservation and its release must not read
    // or write it (counted through the injected reader and writer) nor change its mask.
    const ForeignProcess foreign;
    const pid_t stranger = foreign.pid;
    REQUIRE(stranger > 0);
    cpu_set_t stranger_before;
    REQUIRE(sched_getaffinity(stranger, sizeof(stranger_before), &stranger_before) == 0);
    int stranger_touches = 0;
    TestAccess listing;
    listing.list = [&](const std::function<void(int)>& visit) {
        const bool listed = RealList(visit);
        visit(stranger);
        return listed;
    };
    listing.read = [&](int tid, void* mask, std::size_t size) {
        stranger_touches += tid == stranger ? 1 : 0;
        return RealRead(tid, mask, size);
    };
    listing.write = [&](int tid, const void* mask, std::size_t size) {
        stranger_touches += tid == stranger ? 1 : 0;
        return RealWrite(tid, mask, size);
    };
    const auto count = Common::detail::ReserveCpusForCurrentThread(cpus->second, listing.Get());
    CHECK(count.has_value());
    Common::detail::ReleaseReservedCpus(listing.Get());
    CHECK(stranger_touches == 0);
    cpu_set_t stranger_after;
    REQUIRE(sched_getaffinity(stranger, sizeof(stranger_after), &stranger_after) == 0);
    CHECK(CPU_EQUAL(&stranger_after, &stranger_before));
    CheckMasksAsBefore(before);
}

TEST_CASE("Core pinning: an id whose ownership cannot be checked fails the reservation",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread unchecked{};
    // A peer the reservation would narrow, to see that nothing is changed.
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // A syscall filter refusing the check (EPERM): nothing is known about the id, so it is neither
    // read nor written, and the reservation fails rather than leave it on the reserved CPUs. Found
    // in the first listing, it fails before anything is changed: no write to any thread, and no
    // second listing or undo.
    int touched = 0;
    int writes = 0;
    int listings = 0;
    TestAccess filtered;
    filtered.list = [&](const std::function<void(int)>& visit) {
        ++listings;
        return RealList(visit);
    };
    filtered.owner = [&](int tid) {
        return tid == unchecked.Id() ? Common::detail::ThreadOwnership::Unknown : RealOwner(tid);
    };
    filtered.read = [&](int tid, void* mask, std::size_t size) {
        touched += tid == unchecked.Id() ? 1 : 0;
        return RealRead(tid, mask, size);
    };
    filtered.write = [&](int tid, const void* mask, std::size_t size) {
        touched += tid == unchecked.Id() ? 1 : 0;
        ++writes;
        return RealWrite(tid, mask, size);
    };
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, filtered.Get()));
    CHECK(touched == 0);
    CHECK(writes == 0);
    CHECK(listings == 1);
    CheckMasksAsBefore(before);
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: a restore that fails is kept and done by the next release",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // The release's write to the peer fails (twice, the retry included), as a transient ENOMEM
    // would: the peer stays narrowed, and its saved mask is kept.
    bool refuse = false;
    int refused = 0;
    TestAccess flaky;
    flaky.write = [&](int tid, const void* mask, std::size_t size) {
        if (refuse && tid == peer.Id()) {
            ++refused;
            return RefusedWrite(tid, mask, size);
        }
        return RealWrite(tid, mask, size);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, flaky.Get()));
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    refuse = true;
    Common::detail::ReleaseReservedCpus(flaky.Get());
    CHECK(refused == 2);
    const cpu_set_t still = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&still, &narrowed));
    // While it is left, a new reservation reserves nothing.
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, flaky.Get()));
    // The next release (none active) tries it again, and now it goes through.
    refuse = false;
    Common::detail::ReleaseReservedCpus(flaky.Get());
    const cpu_set_t restored = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&restored, &allowed));
    CheckMasksAsBefore(before);
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: a thread is narrowed from its mask at that moment, and given it back",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
        sched_setaffinity(peer.Id(), sizeof(allowed), &allowed);
    };
    // The peer changes its own mask between the listing and its narrowing: all but the first
    // unreserved CPU. The narrowing starts from that mask, not the listed one.
    cpu_set_t changed = allowed;
    CPU_CLR(cpus->first[0], &changed);
    int peer_reads = 0;
    TestAccess access;
    access.read = [&](int tid, void* mask, std::size_t size) {
        if (tid == peer.Id() && ++peer_reads == 2) {
            CHECK(sched_setaffinity(peer.Id(), sizeof(changed), &changed) == 0);
        }
        return RealRead(tid, mask, size);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, access.Get()));
    cpu_set_t expected = changed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &expected);
    }
    const cpu_set_t during = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&during, &expected));
    // Released, it gets the mask it had when it was narrowed, not the listed one.
    Common::detail::ReleaseReservedCpus(access.Get());
    const cpu_set_t after = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&after, &changed));
}

TEST_CASE("Core pinning: a thread that sets its own mask during the reservation keeps it",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
        sched_setaffinity(peer.Id(), sizeof(allowed), &allowed);
    };
    TestAccess access;
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, access.Get()));
    // During the reservation the peer pins itself to the first unreserved CPU. The release keeps
    // that choice and gives back only the reserved CPUs it had before.
    const cpu_set_t own = MaskOf(std::vector<u32>{cpus->first[0]});
    REQUIRE(sched_setaffinity(peer.Id(), sizeof(own), &own) == 0);
    Common::detail::ReleaseReservedCpus(access.Get());
    cpu_set_t expected = own;
    for (const u32 cpu : cpus->second) {
        CPU_SET(cpu, &expected);
    }
    const cpu_set_t after = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&after, &expected));
}

TEST_CASE("Core pinning: an exception in the second listing undoes the reservation",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    HelperThread creator{};
    const auto before = ProcessMasks();
    // Restores the main thread only: the helpers end with the test, and every other thread's mask
    // is checked below.
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // The second listing visits a child its narrowed creator just made (born narrowed), then
    // throws as an allocation would. The reservation must not throw, and its undo must reach the
    // child.
    int calls = 0;
    pid_t child = 0;
    TestAccess throwing;
    throwing.list = [&](const std::function<void(int)>& visit) -> bool {
        if (++calls == 2) {
            child = creator.Spawn();
            RealList(visit);
            throw std::bad_alloc{};
        }
        return RealList(visit);
    };
    std::optional<size_t> result{0};
    CHECK_NOTHROW(result =
                      Common::detail::ReserveCpusForCurrentThread(cpus->second, throwing.Get()));
    CHECK(!result);
    REQUIRE(child != 0);
    CheckMasksAsBefore(before);
    const cpu_set_t child_after = ThreadMask(child);
    CHECK(CPU_EQUAL(&child_after, &allowed));
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: an exception in the undo's own listing ends the reservation without "
          "throwing",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    HelperThread creator{};
    const auto before = ProcessMasks();
    // Restores the main thread only: the helpers end with the test, and every other thread's mask
    // is checked below.
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // The second listing throws after visiting a new child born narrowed, and so does the undo's
    // listing: the stated residue. The saved masks are back, the child keeps its narrowed mask, and
    // nothing throws or stays reserved.
    int calls = 0;
    pid_t child = 0;
    TestAccess throwing;
    throwing.list = [&](const std::function<void(int)>& visit) -> bool {
        ++calls;
        if (calls == 2) {
            child = creator.Spawn();
            RealList(visit);
        }
        if (calls >= 2) {
            throw std::bad_alloc{};
        }
        return RealList(visit);
    };
    std::optional<size_t> result{0};
    CHECK_NOTHROW(result =
                      Common::detail::ReserveCpusForCurrentThread(cpus->second, throwing.Get()));
    CHECK(!result);
    CHECK(calls == 3);
    CheckMasksAsBefore(before);
    REQUIRE(child != 0);
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    const cpu_set_t child_after = ThreadMask(child);
    CHECK(CPU_EQUAL(&child_after, &narrowed));
    // Nothing stayed reserved: a real reservation works.
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: the restore rule gives back exactly what was taken, and nothing else",
          "[common][core_pinning]") {
    // For arbitrary masks: `before` the narrowing, `left` by it (a subset), `current` at release.
    std::mt19937_64 random{0x2667};
    const auto random_mask = [&](const cpu_set_t* within) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        const u64 bits = random();
        for (int cpu = 0; cpu < 64; ++cpu) {
            if (((bits >> cpu) & 1) != 0 && (within == nullptr || CPU_ISSET(cpu, within))) {
                CPU_SET(cpu, &mask);
            }
        }
        return mask;
    };
    for (int round = 0; round < 20000; ++round) {
        const cpu_set_t before = random_mask(nullptr);
        const cpu_set_t left = random_mask(&before);
        // Half the rounds, the thread left as it was narrowed; else anything it set itself.
        const cpu_set_t current = round % 2 == 0 ? left : random_mask(nullptr);
        const cpu_set_t taken = Common::detail::TakenCpus(before, left);
        const cpu_set_t restored = Common::detail::RestoredMask(current, taken);
        cpu_set_t check;
        // Nothing taken that it was left with.
        CPU_AND(&check, &taken, &left);
        REQUIRE(CPU_COUNT(&check) == 0);
        // Never removes a CPU the thread has.
        CPU_AND(&check, &restored, &current);
        REQUIRE(CPU_EQUAL(&check, &current));
        // Gives back every CPU taken.
        CPU_AND(&check, &restored, &taken);
        REQUIRE(CPU_EQUAL(&check, &taken));
        // Adds nothing it neither had nor has.
        cpu_set_t had_or_has;
        CPU_OR(&had_or_has, &before, &current);
        CPU_AND(&check, &restored, &had_or_has);
        REQUIRE(CPU_EQUAL(&check, &restored));
        // Left as narrowed: exactly its mask from before.
        if (CPU_EQUAL(&current, &left)) {
            REQUIRE(CPU_EQUAL(&restored, &before));
        }
    }
}

TEST_CASE("Core pinning: an id that cannot be checked in the narrowing pass fails the reservation",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // Checked fine in the first listing, then not in the narrowing pass: it is neither read again
    // (its one read is the first listing's) nor written, and the reservation fails through the
    // undo.
    int peer_checks = 0;
    int peer_reads = 0;
    int peer_writes = 0;
    TestAccess access;
    access.read = [&](int tid, void* mask, std::size_t size) {
        peer_reads += tid == peer.Id() ? 1 : 0;
        return RealRead(tid, mask, size);
    };
    access.owner = [&](int tid) {
        if (tid == peer.Id() && ++peer_checks == 2) {
            return Common::detail::ThreadOwnership::Unknown;
        }
        return RealOwner(tid);
    };
    access.write = [&](int tid, const void* mask, std::size_t size) {
        peer_writes += tid == peer.Id() ? 1 : 0;
        return RealWrite(tid, mask, size);
    };
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, access.Get()));
    CHECK(peer_reads == 1);
    CHECK(peer_writes == 0);
    CheckMasksAsBefore(before);
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: an id that cannot be checked in the second walk fails the reservation",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // A thread created after the first listing, whose id cannot be checked in the second.
    std::optional<HelperThread> late;
    int calls = 0;
    int late_touches = 0;
    TestAccess access;
    access.list = [&](const std::function<void(int)>& visit) {
        if (++calls == 2) {
            late.emplace();
        }
        return RealList(visit);
    };
    access.owner = [&](int tid) {
        return late && tid == late->Id() ? Common::detail::ThreadOwnership::Unknown
                                         : RealOwner(tid);
    };
    // Neither read nor written: both are counted.
    access.read = [&](int tid, void* mask, std::size_t size) {
        late_touches += late && tid == late->Id() ? 1 : 0;
        return RealRead(tid, mask, size);
    };
    access.write = [&](int tid, const void* mask, std::size_t size) {
        late_touches += late && tid == late->Id() ? 1 : 0;
        return RealWrite(tid, mask, size);
    };
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, access.Get()));
    REQUIRE(late.has_value());
    CHECK(late_touches == 0);
    const cpu_set_t late_after = ThreadMask(late->Id());
    CHECK(CPU_EQUAL(&late_after, &allowed));
    CheckMasksAsBefore(before);
}

namespace {
/// Reserves with the real access, then releases with `release`, which leaves `peer` narrowed;
/// checks that the record is kept (a new reservation with `release` is refused) and that a real
/// release gives the peer its mask back. With a hook that fails on the peer's check or read, the
/// first listing of that new reservation fails on the peer as well, so the refusal alone does not
/// show that a pending record blocks a reservation: the write-failure cases pin that.
void CheckReleaseKeptPending(std::span<const u32> reserved, const cpu_set_t& allowed, pid_t peer,
                             TestAccess& release) {
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(reserved, TestAccess{}.Get()));
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : reserved) {
        CPU_CLR(cpu, &narrowed);
    }
    Common::detail::ReleaseReservedCpus(release.Get());
    const cpu_set_t still = ThreadMask(peer);
    CHECK(CPU_EQUAL(&still, &narrowed));
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(reserved, release.Get()));
    Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
    const cpu_set_t restored = ThreadMask(peer);
    CHECK(CPU_EQUAL(&restored, &allowed));
}
} // namespace

TEST_CASE("Core pinning: an id that cannot be checked at release is kept and restored later",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    TestAccess release;
    release.owner = [&](int tid) {
        return tid == peer.Id() ? Common::detail::ThreadOwnership::Unknown : RealOwner(tid);
    };
    CheckReleaseKeptPending(cpus->second, allowed, peer.Id(), release);
    CheckMasksAsBefore(before);
}

TEST_CASE("Core pinning: a mask that cannot be read at release is kept and restored later",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    TestAccess release;
    release.read = [&](int tid, void* mask, std::size_t size) {
        return tid == peer.Id() ? Common::detail::AffinityRead::Failed : RealRead(tid, mask, size);
    };
    CheckReleaseKeptPending(cpus->second, allowed, peer.Id(), release);
    CheckMasksAsBefore(before);
}

TEST_CASE("Core pinning: a restore write that fails once is retried at once",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
    int peer_writes = 0;
    TestAccess release;
    release.write = [&](int tid, const void* mask, std::size_t size) {
        if (tid == peer.Id() && ++peer_writes == 1) {
            return RefusedWrite(tid, mask, size);
        }
        return RealWrite(tid, mask, size);
    };
    Common::detail::ReleaseReservedCpus(release.Get());
    CHECK(peer_writes == 2);
    const cpu_set_t restored = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&restored, &allowed));
    // Nothing pending: a new reservation is made.
    CheckMasksAsBefore(before);
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: a thread created during the reservation whose restore fails is kept",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
    // Born narrowed during the reservation, as a narrowed thread's child is: it has no record.
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    const HelperThread late{narrowed};
    TestAccess release;
    release.write = [&](int tid, const void* mask, std::size_t size) {
        return tid == late.Id() ? RefusedWrite(tid, mask, size) : RealWrite(tid, mask, size);
    };
    Common::detail::ReleaseReservedCpus(release.Get());
    const cpu_set_t still = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&still, &narrowed));
    // Kept as pending, like a saved thread's: no reservation while its restore still fails.
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, release.Get()));
    Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
    const cpu_set_t restored = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&restored, &allowed));
}

TEST_CASE("Core pinning: a listing without the calling thread changes nothing",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // As a /proc of another PID namespace would list: not this thread.
    const pid_t self = gettid();
    int writes = 0;
    TestAccess foreign;
    foreign.list = [&](const std::function<void(int)>& visit) {
        return RealList([&](int tid) {
            if (tid != self) {
                visit(tid);
            }
        });
    };
    foreign.write = [&](int tid, const void* mask, std::size_t size) {
        ++writes;
        return RealWrite(tid, mask, size);
    };
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, foreign.Get()));
    CHECK(writes == 0);
    CheckMasksAsBefore(before);
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: a CPU outside the caller's mask fails the reservation, changing nothing",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // As after SMT is turned off, or another program moved the caller: one CPU of the plan is not
    // in the caller's mask (the kernel reports an offline CPU the same way).
    cpu_set_t without = allowed;
    CPU_CLR(cpus->second[0], &without);
    REQUIRE(sched_setaffinity(0, sizeof(without), &without) == 0);
    const auto before = ProcessMasks();
    int writes = 0;
    TestAccess counted;
    counted.write = [&](int tid, const void* mask, std::size_t size) {
        ++writes;
        return RealWrite(tid, mask, size);
    };
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, counted.Get()));
    CHECK(writes == 0);
    CheckMasksAsBefore(before);
    // Nothing is active: a release changes nothing either.
    Common::detail::ReleaseReservedCpus(counted.Get());
    CHECK(writes == 0);
    REQUIRE(sched_setaffinity(0, sizeof(allowed), &allowed) == 0);
    CheckReserveAndReleaseWork(cpus->second, ProcessMasks());
}

TEST_CASE("Core pinning: no CPU below CPU_SETSIZE reserves nothing", "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    const auto before = ProcessMasks();
    int writes = 0;
    TestAccess counted;
    counted.write = [&](int tid, const void* mask, std::size_t size) {
        ++writes;
        return RealWrite(tid, mask, size);
    };
    const std::array<u32, 2> beyond{CPU_SETSIZE, CPU_SETSIZE + 1};
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(beyond, counted.Get()));
    CHECK(writes == 0);
    CheckMasksAsBefore(before);
    // No reservation was left active: a real one is made and released as usual.
    CheckReserveAndReleaseWork(cpus->second, before);
}

TEST_CASE("Core pinning: a reservation that completes a kept restore then reserves",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    bool refuse = false;
    TestAccess flaky;
    flaky.write = [&](int tid, const void* mask, std::size_t size) {
        if (refuse && tid == peer.Id()) {
            return RefusedWrite(tid, mask, size);
        }
        return RealWrite(tid, mask, size);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, flaky.Get()));
    refuse = true;
    Common::detail::ReleaseReservedCpus(flaky.Get());
    // The peer's restore is kept. The next reservation completes it first, and then reserves: it
    // does not stop at having found one.
    refuse = false;
    CHECK(Common::detail::ReserveCpusForCurrentThread(cpus->second, flaky.Get()));
    // Reserved again: the peer is narrowed again, not merely given its mask back.
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    const cpu_set_t during = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&during, &narrowed));
    Common::detail::ReleaseReservedCpus(flaky.Get());
    const cpu_set_t restored = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&restored, &allowed));
    CheckMasksAsBefore(before);
}

TEST_CASE("Core pinning: a thread reported as exited on its read or write is skipped",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread read_gone{};
    const HelperThread write_gone{};
    const auto before = ProcessMasks();
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // One reported as exited when its mask is read right before the narrowing (its first read is
    // the first walk's), the other when it is written: each is passed over, as one that exited.
    int reads = 0;
    TestAccess gone;
    gone.read = [&](int tid, void* mask, std::size_t size) {
        if (tid == read_gone.Id() && ++reads == 2) {
            return Common::detail::AffinityRead::Exited;
        }
        return RealRead(tid, mask, size);
    };
    gone.write = [&](int tid, const void* mask, std::size_t size) {
        if (tid == write_gone.Id()) {
            return Common::detail::AffinityWrite::Exited;
        }
        return RealWrite(tid, mask, size);
    };
    CHECK(Common::detail::ReserveCpusForCurrentThread(cpus->second, gone.Get()));
    // Neither was narrowed, and the release leaves both as they are.
    for (const pid_t tid : {read_gone.Id(), write_gone.Id()}) {
        const cpu_set_t mask = ThreadMask(tid);
        CHECK(CPU_EQUAL(&mask, &allowed));
    }
    Common::detail::ReleaseReservedCpus(gone.Get());
    for (const pid_t tid : {read_gone.Id(), write_gone.Id()}) {
        const cpu_set_t mask = ThreadMask(tid);
        CHECK(CPU_EQUAL(&mask, &allowed));
    }
    CheckMasksAsBefore(before);
}

TEST_CASE("Core pinning: a saved and a late thread whose restores fail are both kept",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    const HelperThread late{narrowed};
    // Both restores fail in the same release: the late thread's record and the saved one's are
    // kept together.
    TestAccess release;
    release.write = [&](int tid, const void* mask, std::size_t size) {
        return tid == late.Id() || tid == peer.Id() ? RefusedWrite(tid, mask, size)
                                                    : RealWrite(tid, mask, size);
    };
    Common::detail::ReleaseReservedCpus(release.Get());
    for (const pid_t tid : {peer.Id(), late.Id()}) {
        const cpu_set_t mask = ThreadMask(tid);
        CHECK(CPU_EQUAL(&mask, &narrowed));
    }
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, release.Get()));
    Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
    for (const pid_t tid : {peer.Id(), late.Id()}) {
        const cpu_set_t mask = ThreadMask(tid);
        CHECK(CPU_EQUAL(&mask, &allowed));
    }
}

TEST_CASE("Core pinning: a late thread whose mask cannot be read at release gets the caller's mask",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
    // The caller pins itself inside the reserved CPUs, as the back does, and creates a thread:
    // its mask lies inside them, so what it is owed is the caller's mask from before.
    const cpu_set_t reserved = MaskOf(cpus->second);
    REQUIRE(sched_setaffinity(0, sizeof(reserved), &reserved) == 0);
    const HelperThread late{};
    TestAccess unreadable;
    unreadable.read = [&](int tid, void* mask, std::size_t size) {
        return tid == late.Id() ? Common::detail::AffinityRead::Failed : RealRead(tid, mask, size);
    };
    Common::detail::ReleaseReservedCpus(unreadable.Get());
    const cpu_set_t still = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&still, &reserved));
    // The retry reads its mask and decides then: the caller's mask from before, not just the
    // reserved CPUs (which it already has, so that nothing would have been written).
    Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
    const cpu_set_t restored = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&restored, &allowed));
}

TEST_CASE("Core pinning: a restore write tried again starts from the thread's mask then",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    // The first restore write fails, and the peer changes its own mask before the retry: it drops
    // its first unreserved CPU.
    cpu_set_t changed = narrowed;
    CPU_CLR(cpus->first[0], &changed);
    int peer_writes = 0;
    TestAccess flaky;
    flaky.write = [&](int tid, const void* mask, std::size_t size) {
        if (tid == peer.Id() && ++peer_writes == 1) {
            CHECK(sched_setaffinity(peer.Id(), sizeof(changed), &changed) == 0);
            return RefusedWrite(tid, mask, size);
        }
        return RealWrite(tid, mask, size);
    };
    Common::detail::ReleaseReservedCpus(flaky.Get());
    CHECK(peer_writes == 2);
    // Its change kept, with what was taken from it added.
    cpu_set_t expected = changed;
    for (const u32 cpu : cpus->second) {
        CPU_SET(cpu, &expected);
    }
    const cpu_set_t after = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&after, &expected));
}

TEST_CASE("Core pinning: a late thread restored by a listing tried again leaves no record",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    const HelperThread late{narrowed};
    // The release's first listing fails after its writes to the late thread failed; the second
    // listing restores it.
    int lists = 0;
    TestAccess release;
    release.list = [&](const std::function<void(int)>& visit) {
        const bool listed = RealList(visit);
        return ++lists == 1 ? false : listed;
    };
    release.write = [&](int tid, const void* mask, std::size_t size) {
        return tid == late.Id() && lists == 0 ? RefusedWrite(tid, mask, size)
                                              : RealWrite(tid, mask, size);
    };
    Common::detail::ReleaseReservedCpus(release.Get());
    REQUIRE(lists == 2);
    const cpu_set_t restored = ThreadMask(late.Id());
    REQUIRE(CPU_EQUAL(&restored, &allowed));
    // It then sets its own mask. A record left from the first listing would make the next
    // reservation's retry add the reserved CPUs to it; that reservation lists only the caller.
    const cpu_set_t own = MaskOf(std::vector<u32>{cpus->first[0]});
    REQUIRE(sched_setaffinity(late.Id(), sizeof(own), &own) == 0);
    const pid_t self = gettid();
    TestAccess caller_only;
    caller_only.list = [&](const std::function<void(int)>& visit) {
        return RealList([&](int tid) {
            if (tid == self) {
                visit(tid);
            }
        });
    };
    CHECK(Common::detail::ReserveCpusForCurrentThread(cpus->second, caller_only.Get()));
    const cpu_set_t kept = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&kept, &own));
    Common::detail::ReleaseReservedCpus(caller_only.Get());
}

TEST_CASE("Core pinning: a thread the second walk narrows gets back exactly what it took",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // One unreserved and one reserved CPU, hidden from the first listing so that only the second
    // walk narrows it, to the unreserved one. A peer made after it has a higher id: the walk's
    // record must go in sorted, not at the end.
    const cpu_set_t start = MaskOf(std::vector<u32>{cpus->first[0], cpus->second[0]});
    std::optional<HelperThread> late{std::in_place, start};
    const HelperThread peer{};
    REQUIRE(peer.Id() > late->Id());
    int lists = 0;
    TestAccess access;
    access.list = [&](const std::function<void(int)>& visit) {
        ++lists;
        return RealList([&](int tid) {
            if (lists >= 2 || tid != late->Id()) {
                visit(tid);
            }
        });
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, access.Get()));
    const cpu_set_t during = ThreadMask(late->Id());
    const cpu_set_t first_only = MaskOf(std::vector<u32>{cpus->first[0]});
    CHECK(CPU_EQUAL(&during, &first_only));
    // Given back what was taken (its one reserved CPU), not every reserved CPU; and the peer
    // its own record's.
    Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
    const cpu_set_t after = ThreadMask(late->Id());
    CHECK(CPU_EQUAL(&after, &start));
    const cpu_set_t peer_after = ThreadMask(peer.Id());
    CHECK(CPU_EQUAL(&peer_after, &allowed));
}

TEST_CASE("Core pinning: a thread the second walk fails to narrow is given nothing by the undo",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    // Only the second walk sees it, and its narrowing write is refused: the reservation fails.
    const cpu_set_t start = MaskOf(std::vector<u32>{cpus->first[0], cpus->second[0]});
    const HelperThread late{start};
    int lists = 0;
    TestAccess access;
    access.list = [&](const std::function<void(int)>& visit) {
        ++lists;
        return RealList([&](int tid) {
            if (lists >= 2 || tid != late.Id()) {
                visit(tid);
            }
        });
    };
    access.write = [&](int tid, const void* mask, std::size_t size) {
        return tid == late.Id() ? RefusedWrite(tid, mask, size) : RealWrite(tid, mask, size);
    };
    CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, access.Get()));
    // Nothing was taken from it, so nothing is owed: it keeps its own mask, and no record is kept
    // that a retry would add the reserved CPUs from (the undo's writes to it are refused, so such
    // a record would stay pending).
    const cpu_set_t after = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&after, &start));
    // A release with no reservation active only retries what is kept.
    Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
    const cpu_set_t retried = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&retried, &start));
    CHECK(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
}

TEST_CASE("Core pinning: a late thread whose ownership cannot be checked at release is kept open",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
    const cpu_set_t reserved = MaskOf(cpus->second);
    REQUIRE(sched_setaffinity(0, sizeof(reserved), &reserved) == 0);
    const HelperThread late{};
    TestAccess unknown;
    unknown.owner = [&](int tid) {
        return tid == late.Id() ? Common::detail::ThreadOwnership::Unknown : RealOwner(tid);
    };
    Common::detail::ReleaseReservedCpus(unknown.Get());
    const cpu_set_t still = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&still, &reserved));
    // As for a mask that could not be read: the retry decides once it can read the mask.
    Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
    const cpu_set_t restored = ThreadMask(late.Id());
    CHECK(CPU_EQUAL(&restored, &allowed));
}

TEST_CASE("Core pinning: a restore retry whose re-read fails keeps the debt, and one that finds "
          "the thread gone ends it",
          "[common][core_pinning]") {
    const auto cpus = ReservableCpus();
    if (!cpus) {
        SKIP("needs at least four CPUs");
    }
    const cpu_set_t allowed = ThreadMask(0);
    const HelperThread peer{};
    SCOPE_EXIT {
        Common::ReleaseReservedCpus();
        sched_setaffinity(0, sizeof(allowed), &allowed);
    };
    cpu_set_t narrowed = allowed;
    for (const u32 cpu : cpus->second) {
        CPU_CLR(cpu, &narrowed);
    }
    for (const auto reread :
         {Common::detail::AffinityRead::Failed, Common::detail::AffinityRead::Exited}) {
        REQUIRE(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
        // The first restore write to the peer fails, and the retry's read of its mask gives
        // `reread`.
        bool wrote = false;
        TestAccess flaky;
        flaky.write = [&](int tid, const void* mask, std::size_t size) {
            if (tid == peer.Id() && !wrote) {
                wrote = true;
                return RefusedWrite(tid, mask, size);
            }
            return RealWrite(tid, mask, size);
        };
        flaky.read = [&](int tid, void* mask, std::size_t size) {
            return tid == peer.Id() && wrote ? reread : RealRead(tid, mask, size);
        };
        Common::detail::ReleaseReservedCpus(flaky.Get());
        const cpu_set_t after = ThreadMask(peer.Id());
        CHECK(CPU_EQUAL(&after, &narrowed));
        if (reread == Common::detail::AffinityRead::Failed) {
            // Kept: no reservation while it is left, and the next release gives it back.
            CHECK_FALSE(Common::detail::ReserveCpusForCurrentThread(cpus->second, flaky.Get()));
            Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
            const cpu_set_t restored = ThreadMask(peer.Id());
            CHECK(CPU_EQUAL(&restored, &allowed));
        } else {
            // Done with: as far as the restore knew, it had exited. Nothing is kept.
            REQUIRE(sched_setaffinity(peer.Id(), sizeof(allowed), &allowed) == 0);
            CHECK(Common::detail::ReserveCpusForCurrentThread(cpus->second, TestAccess{}.Get()));
            Common::detail::ReleaseReservedCpus(TestAccess{}.Get());
        }
    }
}

#endif
