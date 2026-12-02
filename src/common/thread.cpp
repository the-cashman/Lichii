// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2013 Dolphin Emulator Project
// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "common/adpf.h"
#include "common/assert.h"
#include "common/core_pinning.h"
#include "common/error.h"
#include "common/event_wait.h"
#include "common/logging.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "common/thread_reservation.h"
#ifdef __APPLE__
#include <mach/mach.h>
#elif defined(__HAIKU__)
#include <kernel/OS.h>
#elif defined(_WIN32)
#include <windows.h>
#include "common/string_util.h"
#include "common/windows/timer_resolution.h"
#else
#if defined(__FreeBSD__)
#include <sys/cpuset.h>
#include <sys/_cpuset.h>
#include <pthread_np.h>
// Compatibility with CPUset
#define cpu_set_t cpuset_t
#elif defined(__DragonFly__) || defined(__OpenBSD__) || defined(__Bitrig__)
#include <pthread_np.h>
#endif
#include <pthread.h>
#include <sched.h>
#endif

#ifndef _WIN32
#include <unistd.h>
#endif

#ifdef __linux__
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <cerrno>
#include <charconv>
#include <mutex>
#include <dirent.h>
#include <sys/resource.h>
#include <sys/syscall.h>

namespace {
constexpr int NICE_AUDIO = -16;
constexpr int NICE_URGENT_DISPLAY = -8;
constexpr int NICE_DISPLAY = -4;
constexpr int NICE_DEFAULT = 0;
constexpr int NICE_BACKGROUND = 10;

int LowestAllowedNice() {
    static const int lowest = [] {
        rlimit limit{};
        if (getrlimit(RLIMIT_NICE, &limit) != 0) {
            return 0;
        }
        if (limit.rlim_cur >= 40) {
            return -20;
        }
        return 20 - static_cast<int>(limit.rlim_cur);
    }();
    return lowest;
}

int NiceValueForPriority(Common::ThreadPriority priority) {
    const int wanted = [priority] {
        switch (priority) {
        case Common::ThreadPriority::Low: return NICE_BACKGROUND;
        case Common::ThreadPriority::Normal: return NICE_DEFAULT;
        case Common::ThreadPriority::High: return NICE_DISPLAY;
        case Common::ThreadPriority::VeryHigh: return NICE_URGENT_DISPLAY;
        case Common::ThreadPriority::Critical: return NICE_AUDIO;
        default: return NICE_DEFAULT;
        }
    }();
    return (std::max)(wanted, (std::min)(NICE_DEFAULT, LowestAllowedNice()));
}
// EDEN_NX2_ISOLATE=<thread name>[,<thread name>...] (Linux): give each named thread a physical
// core of its own, the highest-numbered ones, and keep every other thread of the process off them
// (both SMT siblings). The GPU split's back thread is the limit in Ocarina of Time's heavy views
// and shared its core with another busy emulator thread a quarter of the time it ran.
// Off by default.
#ifndef __ANDROID__
struct IsolationPlan {
    std::vector<std::string> names;
    std::vector<cpu_set_t> reserved; // per name: the CPUs of its physical core
    cpu_set_t rest;                  // everything else the process may use
    bool active = false;
};

int SiblingsOf(int cpu, cpu_set_t* out) {
    CPU_ZERO(out);
    char path[96];
    std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
                  cpu);
    std::FILE* file = std::fopen(path, "r");
    if (file == nullptr) {
        CPU_SET(cpu, out);
        return 1;
    }
    char text[64] = {};
    const size_t got = std::fread(text, 1, sizeof(text) - 1, file);
    std::fclose(file);
    text[got] = '\0';
    int count = 0;
    for (char* part = std::strtok(text, ",\n"); part != nullptr; part = std::strtok(nullptr, ",\n")) {
        int lo = 0;
        int hi = 0;
        const int n = std::sscanf(part, "%d-%d", &lo, &hi);
        if (n < 1) {
            continue;
        }
        if (n == 1) {
            hi = lo;
        }
        for (int c = lo; c <= hi && c < CPU_SETSIZE; ++c) {
            CPU_SET(c, out);
            ++count;
        }
    }
    if (count == 0) {
        CPU_SET(cpu, out);
        count = 1;
    }
    return count;
}

const IsolationPlan& Isolation() {
    static const IsolationPlan plan = [] {
        IsolationPlan p;
        const char* text = std::getenv("EDEN_NX2_ISOLATE");
        if (text == nullptr || text[0] == '\0') {
            return p;
        }
        std::string list{text};
        for (size_t start = 0; start <= list.size();) {
            const size_t end = std::min(list.find(',', start), list.size());
            if (end > start) {
                p.names.emplace_back(list.substr(start, end - start));
            }
            start = end + 1;
        }
        cpu_set_t allowed;
        CPU_ZERO(&allowed);
        if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
            return p;
        }
        p.rest = allowed;
        int cpu = CPU_SETSIZE - 1;
        for (size_t i = 0; i < p.names.size(); ++i) {
            while (cpu >= 0 && !CPU_ISSET(cpu, &p.rest)) {
                --cpu;
            }
            if (cpu < 0) {
                break;
            }
            cpu_set_t core;
            SiblingsOf(cpu, &core);
            CPU_AND(&core, &core, &allowed);
            for (int c = 0; c < CPU_SETSIZE; ++c) {
                if (CPU_ISSET(c, &core)) {
                    CPU_CLR(c, &p.rest);
                }
            }
            p.reserved.push_back(core);
        }
        // Leave at least four CPUs to everything else, or don't isolate at all.
        if (p.reserved.size() != p.names.size() || CPU_COUNT(&p.rest) < 4) {
            p.names.clear();
            p.reserved.clear();
            return p;
        }
        p.active = true;
        return p;
    }();
    return plan;
}

// Before main: the main thread, and with it every thread created later, starts on the rest.
[[maybe_unused]] const bool g_isolation_applied = [] {
    const IsolationPlan& plan = Isolation();
    if (plan.active) {
        sched_setaffinity(0, sizeof(plan.rest), &plan.rest);
    }
    return plan.active;
}();

void ApplyIsolationForName(const char* name) {
    const IsolationPlan& plan = Isolation();
    if (!plan.active) {
        return;
    }
    for (size_t i = 0; i < plan.names.size(); ++i) {
        if (plan.names[i] == name) {
            sched_setaffinity(0, sizeof(plan.reserved[i]), &plan.reserved[i]);
            return;
        }
    }
}
#endif // __ANDROID__
} // Anonymous namespace
#endif

#ifdef __ANDROID__
#include <sys/utsname.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <vector>

namespace {
constexpr size_t ANDROID_MINIMUM_PERFORMANCE_CORES = 4;

// A core counts as a performance core while it is within this much of the fastest one.
constexpr s64 ANDROID_PERFORMANCE_CAPACITY_PERCENT = 50;

constexpr std::chrono::nanoseconds ANDROID_POLICY_POLL_INTERVAL = std::chrono::milliseconds{500};

enum class CoreGroup {
    Unrestricted,
    Performance,
    Efficiency,
};

struct ThreadPolicy {
    pid_t tid;
    CoreGroup group;
    s32 nice_value;
    bool has_nice;
};

struct CoreInfo {
    s64 weight;
    u64 midr;
    s32 cpu;
};

struct CpuTopologyState {
    std::mutex topology_mutex;
    cpu_set_t allowed{};
    cpu_set_t performance{};
    cpu_set_t efficiency{};
    bool separated = false;
    bool initialized = false;

    pid_t canary_tid = 0;
    cpu_set_t canary_mask{};
    bool canary_valid = false;

    std::atomic<s64> next_poll_ns{0};

    std::mutex policy_mutex;
    std::vector<ThreadPolicy> policies;
};

CpuTopologyState& State() {
    static CpuTopologyState* const state = new CpuTopologyState();
    return *state;
}

struct PolicyRegistration {
    ~PolicyRegistration() {
        const pid_t tid = gettid();
        ::Common::ADPF::RemoveCurrentThread();
        CpuTopologyState& state = State();
        std::scoped_lock lock{state.policy_mutex};
        std::erase_if(state.policies,
                      [tid](const ThreadPolicy& policy) { return policy.tid == tid; });
    }
};

thread_local PolicyRegistration t_policy_registration;

s32 PossibleCpuCount() {
    std::ifstream file("/sys/devices/system/cpu/possible");
    std::string list;
    if (file && std::getline(file, list) && !list.empty()) {
        s64 highest = -1;
        const char* cursor = list.c_str();
        while (*cursor != '\0') {
            char* end = nullptr;
            const s64 value = std::strtol(cursor, &end, 10);
            if (end == cursor) {
                break;
            }
            highest = (std::max)(highest, value);
            cursor = end;
            while (*cursor == '-' || *cursor == ',') {
                ++cursor;
            }
        }
        if (highest >= 0) {
            return static_cast<s32>((std::min<s64>)(highest + 1, CPU_SETSIZE));
        }
    }
    const s64 configured = sysconf(_SC_NPROCESSORS_CONF);
    if (configured > 0) {
        return static_cast<s32>((std::min<s64>)(configured, CPU_SETSIZE));
    }
    return static_cast<s32>((std::min<s64>)(std::thread::hardware_concurrency(), CPU_SETSIZE));
}

s64 ReadCpuScalar(s32 cpu, const char* node) {
    s64 value = 0;
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/" + node);
    if (!file || !(file >> value) || value <= 0) {
        return 0;
    }
    return value;
}

u64 ReadCpuMidr(s32 cpu) {
    u64 midr = 0;
    std::ifstream file("/sys/devices/system/cpu/cpu" + std::to_string(cpu) +
                       "/regs/identification/midr_el1");
    if (!file || !(file >> std::hex >> midr)) {
        return 0;
    }
    return midr;
}

std::vector<CoreInfo> CollectCores(const cpu_set_t& allowed, s32 total, const char* node,
                                   bool require_all) {
    std::vector<CoreInfo> cores;
    for (s32 cpu = 0; cpu < total; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) {
            continue;
        }
        const s64 weight = ReadCpuScalar(cpu, node);
        if (weight <= 0) {
            if (require_all) {
                return {};
            }
            LOG_WARNING(Common, "Could not read {} for CPU {}, treating it as an efficiency core",
                        node, cpu);
            continue;
        }
        cores.push_back(CoreInfo{weight, ReadCpuMidr(cpu), cpu});
    }
    return cores;
}

bool WeightsAreUniform(const std::vector<CoreInfo>& cores) {
    return std::all_of(cores.begin(), cores.end(),
                       [&](const CoreInfo& core) { return core.weight == cores.front().weight; });
}

bool MidrsAreDistinct(const std::vector<CoreInfo>& cores) {
    return std::none_of(cores.begin(), cores.end(),
                        [](const CoreInfo& core) { return core.midr == 0; }) &&
           std::any_of(cores.begin(), cores.end(),
                       [&](const CoreInfo& core) { return core.midr != cores.front().midr; });
}

void ComputeTopologyLocked(CpuTopologyState& state) {
    state.initialized = true;
    state.separated = false;
    CPU_ZERO(&state.allowed);
    CPU_ZERO(&state.performance);
    CPU_ZERO(&state.efficiency);

    if (sched_getaffinity(getpid(), sizeof(state.allowed), &state.allowed) != 0) {
        LOG_WARNING(Common, "Could not query process CPU affinity: {}",
                    ::Common::GetLastErrorMsg());
        return;
    }

    const s32 total = PossibleCpuCount();
    auto cores = CollectCores(state.allowed, total, "cpu_capacity", true);
    if (cores.empty() || (WeightsAreUniform(cores) && MidrsAreDistinct(cores))) {
        auto by_frequency = CollectCores(state.allowed, total, "cpufreq/cpuinfo_max_freq", false);
        if (!by_frequency.empty()) {
            cores = std::move(by_frequency);
        }
    }
    if (cores.empty()) {
        LOG_WARNING(Common, "Could not determine CPU topology, thread placement is disabled");
        return;
    }

    if (WeightsAreUniform(cores)) {
        if (MidrsAreDistinct(cores)) {
            LOG_WARNING(Common, "CPU clusters differ but rank identically, thread placement is "
                                "disabled");
        } else {
            LOG_INFO(Common, "CPU cores are symmetric, thread placement is disabled");
        }
        return;
    }

    std::sort(cores.begin(), cores.end(), [](const CoreInfo& lhs, const CoreInfo& rhs) {
        if (lhs.weight != rhs.weight) {
            return lhs.weight > rhs.weight;
        }
        return lhs.cpu < rhs.cpu;
    });

    const s64 fastest = cores.front().weight;
    size_t taken = 0;
    for (const auto& core : cores) {
        const bool fast_enough =
            core.weight * 100 >= fastest * ANDROID_PERFORMANCE_CAPACITY_PERCENT;
        if (!fast_enough && taken >= ANDROID_MINIMUM_PERFORMANCE_CORES) {
            break;
        }
        CPU_SET(core.cpu, &state.performance);
        ++taken;
    }
    if (taken == 0) {
        return;
    }

    for (s32 cpu = 0; cpu < total; ++cpu) {
        if (CPU_ISSET(cpu, &state.allowed) && !CPU_ISSET(cpu, &state.performance)) {
            CPU_SET(cpu, &state.efficiency);
        }
    }

    state.separated = CPU_COUNT(&state.efficiency) > 0;
    LOG_INFO(Common, "CPU topology: {} performance cores, {} efficiency cores, separation {}",
             CPU_COUNT(&state.performance), CPU_COUNT(&state.efficiency),
             state.separated ? "enabled" : "unavailable");
}

void EnsureTopologyLocked(CpuTopologyState& state) {
    if (!state.initialized) {
        ComputeTopologyLocked(state);
    }
}

void RefreshTopologyLocked(CpuTopologyState& state) {
    if (!state.initialized) {
        ComputeTopologyLocked(state);
        return;
    }
    cpu_set_t current;
    CPU_ZERO(&current);
    if (sched_getaffinity(getpid(), sizeof(current), &current) != 0) {
        return;
    }
    if (std::memcmp(&current, &state.allowed, sizeof(current)) != 0) {
        ComputeTopologyLocked(state);
    }
}

bool ApplyCoreGroupLocked(CpuTopologyState& state, pid_t tid, CoreGroup group,
                          bool* gone = nullptr) {
    const bool restrict_group = group != CoreGroup::Unrestricted && state.separated;
    const cpu_set_t* mask = &state.allowed;
    if (restrict_group) {
        mask = group == CoreGroup::Performance ? &state.performance : &state.efficiency;
    }
    if (CPU_COUNT(mask) == 0) {
        return false;
    }
    if (sched_setaffinity(tid, sizeof(*mask), mask) != 0) {
        if (gone != nullptr && errno == ESRCH) {
            *gone = true;
            return false;
        }
        LOG_WARNING(Common, "Could not restrict thread {} to its core group: {}", tid,
                    ::Common::GetLastErrorMsg());
        return false;
    }
    return true;
}

bool KernelPreservesRequestedAffinity() {
    utsname info{};
    if (uname(&info) != 0) {
        return false;
    }
    s32 major = 0;
    s32 minor = 0;
    if (std::sscanf(info.release, "%d.%d", &major, &minor) != 2) {
        return false;
    }
    return major > 6 || (major == 6 && minor >= 2);
}

void SnapshotCanaryLocked(CpuTopologyState& state) {
    state.canary_valid = false;
    if (!state.separated) {
        return;
    }
    for (const auto& policy : state.policies) {
        if (policy.group == CoreGroup::Unrestricted) {
            continue;
        }
        cpu_set_t mask;
        CPU_ZERO(&mask);
        if (sched_getaffinity(policy.tid, sizeof(mask), &mask) != 0) {
            continue;
        }
        state.canary_tid = policy.tid;
        state.canary_mask = mask;
        state.canary_valid = true;
        return;
    }
}

bool DueForPoll(CpuTopologyState& state) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const s64 now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
    s64 next = state.next_poll_ns.load(std::memory_order_relaxed);
    if (now_ns < next) {
        return false;
    }
    return state.next_poll_ns.compare_exchange_strong(
        next, now_ns + ANDROID_POLICY_POLL_INTERVAL.count(), std::memory_order_relaxed);
}

ThreadPolicy& AcquirePolicyLocked(CpuTopologyState& state, pid_t tid) {
    for (auto& policy : state.policies) {
        if (policy.tid == tid) {
            return policy;
        }
    }
    return state.policies.emplace_back(ThreadPolicy{tid, CoreGroup::Unrestricted, 0, false});
}

void SetCurrentThreadCoreGroup(CoreGroup group) {
    const pid_t tid = gettid();
    (void)&t_policy_registration;

    CoreGroup effective = group;
    if (tid == getpid() && group != CoreGroup::Unrestricted) {
        LOG_WARNING(Common, "Refusing to place the main thread: the CPU topology is read from it");
        effective = CoreGroup::Unrestricted;
    }

    CpuTopologyState& state = State();
    std::scoped_lock topology_lock{state.topology_mutex};
    EnsureTopologyLocked(state);
    ApplyCoreGroupLocked(state, tid, effective);

    std::scoped_lock policy_lock{state.policy_mutex};
    AcquirePolicyLocked(state, tid).group = effective;
    if (!state.canary_valid) {
        SnapshotCanaryLocked(state);
    }
}

void RememberCurrentThreadNice(pid_t tid, s32 nice_value) {
    (void)&t_policy_registration;
    CpuTopologyState& state = State();
    std::scoped_lock lock{state.policy_mutex};
    ThreadPolicy& policy = AcquirePolicyLocked(state, tid);
    policy.nice_value = nice_value;
    policy.has_nice = true;
}
} // Anonymous namespace
#endif

#include "common/cpu_features.h"
#ifdef ARCHITECTURE_x86_64
#ifdef _MSC_VER
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#include "common/x64/rdtsc.h"
#endif

#ifdef _WIN32
namespace {
// Hybrid CPUs (Intel P/E cores): Windows alone may run the emulator's time-critical threads on an
// efficiency core, where a frame takes much longer. Keep them on the fastest cores with CPU sets
// (a soft affinity the power manager respects) and background workers on the slower ones.
// EDEN_HYBRID_CORES=0 turns this off.
struct WindowsCpuSets {
    std::vector<Common::LogicalProcessor> processors;
    std::vector<ULONG> performance;
    std::vector<ULONG> efficiency;
    bool hybrid = false;
};

const WindowsCpuSets& CpuSets() {
    static const WindowsCpuSets sets = [] {
        WindowsCpuSets result;
        if (const char* text = std::getenv("EDEN_HYBRID_CORES");
            text != nullptr && std::strtol(text, nullptr, 10) == 0) {
            LOG_INFO(Common, "Hybrid core placement off (EDEN_HYBRID_CORES=0)");
            return result;
        }
        using PFN_GetSystemCpuSetInformation = BOOL(WINAPI*)(PSYSTEM_CPU_SET_INFORMATION, ULONG,
                                                             PULONG, HANDLE, ULONG);
        const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        const auto get = reinterpret_cast<PFN_GetSystemCpuSetInformation>(
            reinterpret_cast<void*>(GetProcAddress(kernel32, "GetSystemCpuSetInformation")));
        if (get == nullptr) {
            return result;
        }
        ULONG length = 0;
        get(nullptr, 0, &length, GetCurrentProcess(), 0);
        if (length == 0) {
            return result;
        }
        std::vector<u8> buffer(length);
        if (!get(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), length, &length,
                 GetCurrentProcess(), 0)) {
            return result;
        }
        u8 best = 0;
        for (ULONG offset = 0; offset + sizeof(SYSTEM_CPU_SET_INFORMATION) <= length;) {
            const auto* info =
                reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(buffer.data() + offset);
            if (info->Size == 0) {
                break;
            }
            if (info->Type == CpuSetInformation) {
                const u32 core =
                    (static_cast<u32>(info->CpuSet.Group) << 8) | info->CpuSet.CoreIndex;
                result.processors.push_back({static_cast<u32>(info->CpuSet.Id), core,
                                             static_cast<u8>(info->CpuSet.EfficiencyClass)});
                best = (std::max)(best, static_cast<u8>(info->CpuSet.EfficiencyClass));
            }
            offset += info->Size;
        }
        for (const Common::LogicalProcessor& processor : result.processors) {
            (processor.efficiency_class == best ? result.performance : result.efficiency)
                .push_back(processor.id);
        }
        // About ten time-critical threads (six guest cores, GPU front and back, Vulkan worker,
        // timing, fencing) crowd fewer performance processors: an i5-1235U (2 P cores, 4 logical)
        // ran Ocarina of Time at 9.3 FPS with them kept there, 11.5 FPS with the placement off.
        constexpr size_t MinPerformanceProcessors = 8;
        const bool few_performance = result.performance.size() < MinPerformanceProcessors;
        result.hybrid = !result.efficiency.empty() && !few_performance;
        if (!result.efficiency.empty() && few_performance) {
            LOG_INFO(Common,
                     "Hybrid CPU with {} performance logical processors (fewer than {}): "
                     "threads are left to Windows",
                     result.performance.size(), MinPerformanceProcessors);
        }
        if (result.hybrid) {
            LOG_INFO(Common,
                     "Hybrid CPU: {} performance and {} efficiency logical processors, "
                     "time-critical threads stay on the performance cores",
                     result.performance.size(), result.efficiency.size());
        }
        return result;
    }();
    return sets;
}

void SelectCurrentThreadCpuSets(const std::vector<ULONG>& ids) {
    using PFN_SetThreadSelectedCpuSets = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    static const auto set = reinterpret_cast<PFN_SetThreadSelectedCpuSets>(reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadSelectedCpuSets")));
    if (set == nullptr) {
        return;
    }
    if (!set(GetCurrentThread(), ids.empty() ? nullptr : ids.data(),
             static_cast<ULONG>(ids.size()))) {
        LOG_WARNING(Common, "SetThreadSelectedCpuSets failed: {}", Common::GetLastErrorMsg());
    }
}
} // Anonymous namespace
#endif

#if defined(__linux__) && !defined(__ANDROID__)
#include <fstream>
#include <optional>

namespace {
// The CPUs of a sysfs CPU list file; empty when the file is missing.
cpu_set_t ReadCpuList(const char* path) {
    cpu_set_t set;
    CPU_ZERO(&set);
    std::ifstream file{path};
    std::string list;
    if (!(file >> list)) {
        return set;
    }
    for (const u32 cpu : Common::ParseCpuList(list)) {
        if (cpu < CPU_SETSIZE) {
            CPU_SET(static_cast<int>(cpu), &set);
        }
    }
    return set;
}

// The logical processors this process may run on, with their physical core (package and core id)
// and, on hybrid CPUs, their relative capacity as the efficiency class.
std::vector<Common::LogicalProcessor> LinuxProcessors() {
    std::vector<Common::LogicalProcessor> processors;
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
        return processors;
    }
    // Intel hybrid CPUs list their efficiency cores here (the cpu_atom PMU), also on kernels
    // that don't report cpu_capacity on x86. Without it, all cores rank equal and a CPU with
    // fewer than MinCoresForGpuThreadPinning performance cores would pass the check.
    const cpu_set_t efficiency = ReadCpuList("/sys/devices/cpu_atom/cpus");
    const auto read = [](int cpu, const char* node) -> std::optional<u32> {
        std::ifstream file{"/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/" + node};
        u32 value{};
        if (file >> value) {
            return value;
        }
        return std::nullopt;
    };
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) {
            continue;
        }
        const auto core = read(cpu, "topology/core_id");
        const auto package = read(cpu, "topology/physical_package_id");
        if (!core || !package) {
            return {};
        }
        // cpu_capacity is 1024 for the fastest cores; absent on CPUs that are not hybrid, and
        // often on x86 ones that are.
        const u32 capacity =
            read(cpu, "cpu_capacity").value_or(CPU_ISSET(cpu, &efficiency) ? 512U : 1024U);
        processors.push_back({static_cast<u32>(cpu), (*package << 16) | *core,
                              static_cast<u8>((std::min)(capacity, 1024U) >> 3)});
    }
    return processors;
}

void SetCurrentThreadAffinity(const std::vector<u32>& cpus) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (const u32 cpu : cpus) {
        CPU_SET(cpu, &set);
    }
    if (const int error = pthread_setaffinity_np(pthread_self(), sizeof(set), &set); error != 0) {
        LOG_WARNING(Common, "pthread_setaffinity_np failed: {}", std::strerror(error));
    }
}

const Common::GpuThreadPinning& LinuxPinningPlan() {
    static const Common::GpuThreadPinning plan = [] {
        Common::GpuThreadPinning result = Common::PlanGpuThreadPinning(LinuxProcessors());
        if (result.back_core_reserved) {
            LOG_INFO(Common,
                     "GPU thread pinning: {} cores with SMT; while a GPU back thread runs, it "
                     "gets a physical core of its own and every other thread the other {} "
                     "logical processors",
                     result.performance_cores, result.guest.size());
        } else if (result.front.empty()) {
            LOG_WARNING(Common,
                        "GPU thread pinning skipped: {} physical performance cores, needs {}",
                        result.performance_cores, Common::MinCoresForGpuThreadPinning);
        } else {
            LOG_INFO(Common,
                     "GPU thread pinning: front and back on a physical core each, guest cores on "
                     "the other {} performance cores ({} logical processors)",
                     result.performance_cores - 2, result.guest.size());
        }
        return result;
    }();
    return plan;
}

// Why this thread's last failed listing failed (an errno, saved by ForEachProcessThread), or 0 if
// the lister gave no reason (a test's). ListOnce clears it before each listing, and the walk that
// gives up logs it once.
thread_local int t_list_errno = 0;

// Calls `visit(context, tid)` with the id of every thread of the process. A thread created
// meanwhile can be missed, and one that exits meanwhile still visited. False if the listing failed,
// with the reason in t_list_errno.
// It makes no C++ allocation (opendir allocates with malloc and reports failure by its result),
// so an allocation failure is a failed listing, not an exception: std::filesystem's directory
// iterator ends in std::terminate inside the library when an allocation in it fails.
bool ForEachProcessThread(void (*visit)(void*, int), void* context) {
    DIR* const dir = opendir("/proc/self/task");
    if (dir == nullptr) {
        t_list_errno = errno;
        return false;
    }
    // `visit` may throw (the first walk's vector, before anything is changed).
    SCOPE_EXIT {
        closedir(dir);
    };
    bool ok = true;
    for (;;) {
        errno = 0;
        const dirent* const entry = readdir(dir);
        if (entry == nullptr) {
            t_list_errno = errno;
            ok = errno == 0;
            break;
        }
        const char* const name = entry->d_name;
        const char* const end = name + std::strlen(name);
        pid_t tid{};
        if (const auto [ptr, ec] = std::from_chars(name, end, tid);
            ec == std::errc{} && ptr == end) {
            visit(context, tid);
        }
    }
    return ok;
}

// A warning from code that must not throw (the reservation and its undo): formatting a log line
// can allocate.
#define LOG_WARNING_NOTHROW(...)                                                                   \
    do {                                                                                           \
        try {                                                                                      \
            LOG_WARNING(__VA_ARGS__);                                                              \
        } catch (...) {                                                                            \
        }                                                                                          \
    } while (0)

// The reason for a failed listing, for its log line.
const char* ListFailure() noexcept {
    return t_list_errno != 0 ? std::strerror(t_list_errno) : "the lister gave no reason";
}

/// Sets a thread's mask through `access`.
Common::detail::AffinityWrite WriteMask(const Common::detail::ThreadAccess& access, pid_t tid,
                                        const cpu_set_t& mask) {
    return access.write(access.context, tid, &mask, sizeof(mask));
}

/// Whether `tid` is still a thread of this process. An id from an earlier listing can have been
/// given to a thread of another process since its thread exited; Unknown when the check itself
/// failed.
Common::detail::ThreadOwnership OwnerOf(const Common::detail::ThreadAccess& access, pid_t tid) {
    return access.owner(access.context, tid);
}

enum class Narrowed {
    Changed,
    /// Nothing to change, or the thread exited before it was set (which the count would otherwise
    /// include).
    Unchanged,
    /// A live thread that needed narrowing could not be moved: it would keep running on the
    /// reserved CPUs, so the reservation fails.
    Failed,
};

/// Takes the reserved CPUs out of a thread's own mask. A thread whose mask has only reserved CPUs
/// is left as it is. `result` is the mask the thread is left with.
Narrowed NarrowThread(const Common::detail::ThreadAccess& access, pid_t tid, const cpu_set_t& mask,
                      const cpu_set_t& reserved, cpu_set_t& result) {
    result = mask;
    cpu_set_t narrowed;
    CPU_ZERO(&narrowed);
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &mask) && !CPU_ISSET(cpu, &reserved)) {
            CPU_SET(cpu, &narrowed);
        }
    }
    if (CPU_COUNT(&narrowed) == 0 || CPU_EQUAL(&narrowed, &mask)) {
        return Narrowed::Unchanged;
    }
    switch (WriteMask(access, tid, narrowed)) {
    case Common::detail::AffinityWrite::Set:
        result = narrowed;
        return Narrowed::Changed;
    case Common::detail::AffinityWrite::Exited:
        return Narrowed::Unchanged;
    case Common::detail::AffinityWrite::Failed:
        break;
    }
    return Narrowed::Failed;
}

/// What the reservation took from one thread (Common::detail::TakenCpus): the whole record it
/// keeps of it. Empty for a thread it left as it was; for the caller, the caller's whole mask from
/// before (it pinned itself since).
struct ThreadRecord {
    pid_t tid;
    cpu_set_t taken;
    /// Its restore did not complete: it is kept, and tried again by the next release or
    /// reservation.
    bool pending = false;
    /// Created during the reservation, and its mask could not be read: what was taken from it
    /// (the reserved CPUs, or the caller's mask from before) is decided once it can be, as
    /// RestoreOne does for a thread with no record.
    bool late = false;
};

struct CpuReservation {
    std::mutex mutex;
    bool active{};
    cpu_set_t reserved{};
    /// The caller's mask from before the reservation.
    cpu_set_t caller{};
    /// Every thread listed at the reservation, by thread id, with what was taken from it.
    std::vector<ThreadRecord> saved;
    /// Restores that did not complete: tried again before anything else, and while any is left
    /// nothing is reserved.
    std::vector<ThreadRecord> pending;
};

CpuReservation& Reservation() {
    static CpuReservation reservation;
    return reservation;
}
} // Anonymous namespace
#endif

namespace Common {

void SetCurrentThreadPriority(ThreadPriority new_priority) {
#ifdef _WIN32
    int windows_priority = [&]() {
        switch (new_priority) {
        case ThreadPriority::Low: return THREAD_PRIORITY_BELOW_NORMAL;
        case ThreadPriority::Normal: return THREAD_PRIORITY_NORMAL;
        case ThreadPriority::High: return THREAD_PRIORITY_ABOVE_NORMAL;
        case ThreadPriority::VeryHigh: return THREAD_PRIORITY_HIGHEST;
        case ThreadPriority::Critical: return THREAD_PRIORITY_TIME_CRITICAL;
        default: return THREAD_PRIORITY_NORMAL;
        }
    }();
    SetThreadPriority(GetCurrentThread(), windows_priority);
#elif defined(__HAIKU__)
    // TODO: We have priorities for 3D rendering applications - may help lavapipe?
    int priority = [&]() {
        switch (new_priority) {
        case ThreadPriority::Low: return B_LOW_PRIORITY;
        case ThreadPriority::Normal: return B_NORMAL_PRIORITY;
        case ThreadPriority::High: return B_DISPLAY_PRIORITY;
        case ThreadPriority::VeryHigh: return B_URGENT_DISPLAY_PRIORITY;
        case ThreadPriority::Critical: return B_URGENT_PRIORITY;
        default: return B_NORMAL_PRIORITY;
        }
    }();
    set_thread_priority(find_thread(NULL), priority);
#elif defined(__ANDROID__)
    const int nice_value = NiceValueForPriority(new_priority);
    const pid_t tid = gettid();
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice_value) != 0) {
        LOG_WARNING(Common, "Could not set thread nice value to {}: {}", nice_value,
                    GetLastErrorMsg());
        return;
    }
    RememberCurrentThreadNice(tid, nice_value);
#elif defined(__linux__)
    const int nice_value = NiceValueForPriority(new_priority);
    if (setpriority(PRIO_PROCESS, 0, nice_value) != 0) {
        LOG_DEBUG(Common, "Could not set thread nice value to {}: {}", nice_value,
                  GetLastErrorMsg());
    }
#else
    const s32 max_prio = sched_get_priority_max(SCHED_OTHER);
    const s32 min_prio = sched_get_priority_min(SCHED_OTHER);
    if (max_prio > min_prio) {
        const u32 level = (std::min)(static_cast<u32>(new_priority), 4U);
        sched_param params{};
        params.sched_priority =
            min_prio + static_cast<s32>(static_cast<u32>(max_prio - min_prio) * level) / 4;
        pthread_setschedparam(pthread_self(), SCHED_OTHER, &params);
    }
#endif
}

void SetCurrentThreadName(const char* name) {
#ifdef _WIN32
    // Sets the debugger-visible name of the current thread (Windows 10+). Looked up at run time,
    // which also covers MinGW, whose headers may not declare it.
    using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static const auto set_description = reinterpret_cast<SetThreadDescriptionFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"KernelBase.dll"), "SetThreadDescription")));
    if (set_description) {
        set_description(GetCurrentThread(), UTF8ToUTF16W(name).c_str());
    }
#elif  defined(__APPLE__)
    pthread_setname_np(name);
#elif defined(__HAIKU__)
    rename_thread(find_thread(NULL), name);
#elif defined(__Bitrig__) || defined(__DragonFly__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    pthread_set_name_np(pthread_self(), name);
#elif defined(__NetBSD__)
    pthread_setname_np(pthread_self(), "%s", (void*)name);
#elif defined(__linux__) || defined(__CYGWIN__) || defined(__sun__) || defined(__glibc__) || defined(__managarm__)
#if defined(__linux__) && !defined(__ANDROID__)
    ApplyIsolationForName(name);
#endif
    int ret = pthread_setname_np(pthread_self(), name);
    if (ret == ERANGE) {
        // Linux limits thread names to 15 characters and will outright reject any
        // attempt to set a longer name with ERANGE.
        char buf[16];
        size_t const len = std::min<size_t>(std::strlen(name), sizeof(buf) - 1);
        std::memcpy(buf, name, len);
        buf[len] = '\0';
        pthread_setname_np(pthread_self(), buf);
    }
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

void SetCurrentThreadToPerformanceCores() {
#if defined(__ANDROID__)
    if (ADPF::AddCurrentThread(ADPF::Session::Render)) {
        SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
        return;
    }
    SetCurrentThreadCoreGroup(CoreGroup::Performance);
#elif defined(_WIN32)
    if (const WindowsCpuSets& sets = CpuSets(); sets.hybrid) {
        SelectCurrentThreadCpuSets(sets.performance);
    }
#endif
}

void PinCurrentThread(PinnedRole role) {
#ifdef _WIN32
    struct PinnedCpuSets {
        std::vector<ULONG> front;
        std::vector<ULONG> back;
        std::vector<ULONG> guest;
    };
    static const PinnedCpuSets pinned = [] {
        const GpuThreadPinning plan = PlanGpuThreadPinning(CpuSets().processors);
        if (plan.back_core_reserved) {
            // Its gain comes from keeping every other thread off the back's core, which
            // ReserveGpuBackCore does only on Linux.
            LOG_INFO(Common, "GPU thread pinning skipped: the {}-core plan is Linux only",
                     plan.performance_cores);
            return PinnedCpuSets{};
        }
        if (plan.front.empty()) {
            LOG_WARNING(Common,
                        "GPU thread pinning skipped: {} physical performance cores, needs {}",
                        plan.performance_cores, MinCoresForGpuThreadPinning);
            return PinnedCpuSets{};
        }
        LOG_INFO(Common,
                 "GPU thread pinning: front and back on a physical core each, guest cores on the "
                 "other {} performance cores ({} logical processors)",
                 plan.performance_cores - 2, plan.guest.size());
        return PinnedCpuSets{{plan.front.begin(), plan.front.end()},
                             {plan.back.begin(), plan.back.end()},
                             {plan.guest.begin(), plan.guest.end()}};
    }();
    const std::vector<ULONG>& ids = role == PinnedRole::GpuFront  ? pinned.front
                                    : role == PinnedRole::GpuBack ? pinned.back
                                                                  : pinned.guest;
    if (!ids.empty()) {
        SelectCurrentThreadCpuSets(ids);
    }
#elif defined(__linux__) && !defined(__ANDROID__)
    // EDEN_NX2_ISOLATE already placed the threads it names (SetCurrentThreadName) and keeps every
    // other thread off their cores: pinning on top would move them to other cores and put guest
    // cores onto the isolated ones. It wins; the setting applies without it.
    if (Isolation().active) {
        [[maybe_unused]] static const bool logged = [] {
            LOG_INFO(Common, "GPU thread pinning skipped: EDEN_NX2_ISOLATE places the threads");
            return true;
        }();
        return;
    }
    const GpuThreadPinning& plan = LinuxPinningPlan();
    if (plan.back_core_reserved && role != PinnedRole::GpuBack) {
        // The four-core plan pins only the back, after ReserveGpuBackCore moved every other
        // thread off its core: a title without a back keeps every CPU.
        return;
    }
    const std::vector<u32>& cpus = role == PinnedRole::GpuFront  ? plan.front
                                   : role == PinnedRole::GpuBack ? plan.back
                                                                 : plan.guest;
    if (!cpus.empty()) {
        SetCurrentThreadAffinity(cpus);
    }
#else
    (void)role;
    [[maybe_unused]] static const bool logged = [] {
        LOG_INFO(Common, "GPU thread pinning is only supported on Windows and Linux");
        return true;
    }();
#endif
}

namespace {

#ifdef _WIN32
// A list of physical core indices ("1+2" or "4"), as a mask of their logical processors.
KAFFINITY ParseCoreSet(std::string_view text, const std::vector<KAFFINITY>& cores) {
    KAFFINITY mask{};
    while (!text.empty()) {
        size_t value = 0;
        size_t digits = 0;
        while (digits < text.size() && text[digits] >= '0' && text[digits] <= '9') {
            value = value * 10 + static_cast<size_t>(text[digits] - '0');
            ++digits;
        }
        if (digits == 0 || value >= cores.size()) {
            return 0;
        }
        mask |= cores[value];
        text.remove_prefix(digits);
        if (!text.empty() && text[0] == '+') {
            text.remove_prefix(1);
        }
    }
    return mask;
}
#endif

} // Anonymous namespace

void PinHostThread(HostThreadRole role, size_t index) {
#ifdef _WIN32
    struct Layout {
        KAFFINITY front{};
        KAFFINITY back{};
        KAFFINITY worker{};
        std::array<KAFFINITY, 8> guest{};
    };
    static const Layout layout = [] {
        Layout result{};
        const char* const setting = std::getenv("EDEN_NX2_PIN_THREADS");
        if (setting != nullptr && setting[0] == '0') {
            return result;
        }
        // Physical cores of processor group 0, as masks of their logical processors, in order
        // (Ryzen 7 3700X: cores 0-3 are the first core complex, logical processors 0-7).
        std::vector<KAFFINITY> cores;
        DWORD length = 0;
        GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
        std::vector<u8> buffer(length);
        if (length == 0 ||
            !GetLogicalProcessorInformationEx(
                RelationProcessorCore,
                reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data()), &length)) {
            return result;
        }
        for (DWORD offset = 0; offset < length;) {
            const auto* const entry =
                reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() +
                                                                                 offset);
            if (entry->Processor.GroupCount > 0 && entry->Processor.GroupMask[0].Group == 0) {
                cores.push_back(entry->Processor.GroupMask[0].Mask);
            }
            offset += entry->Size;
        }
        if (cores.size() < 6) {
            return result;
        }
        KAFFINITY all{};
        for (const KAFFINITY core : cores) {
            all |= core;
        }
        // The default: the GPU threads on cores 1-3 of the first core complex (core 0 takes most
        // interrupts and DPCs); with 8 or more cores all six guest cores float over cores 0 and
        // 4-7 (both SMT siblings each), so only one guest core at a time runs paired, whichever
        // has slack. Fewer cores: front and back only.
        // EDEN_NX2_PIN_CORES=front,back,worker and EDEN_NX2_PIN_GUEST=g0,g1,...,g5 (each a core
        // or cores joined by '+', '-' for any core the GPU threads don't use) change it.
        const bool wide = cores.size() >= 8;
        std::string gpu_list = wide ? "1,2,3" : "1,2,-";
        std::string guest_list = wide ? "0+4+5+6+7,0+4+5+6+7,0+4+5+6+7,0+4+5+6+7,0+4+5+6+7,0+4+5+6+7"
                                      : "-,-,-,-,-,-";
        if (const char* value = std::getenv("EDEN_NX2_PIN_CORES")) {
            gpu_list = value;
        }
        if (const char* value = std::getenv("EDEN_NX2_PIN_GUEST")) {
            guest_list = value;
        }
        const auto split_list = [](std::string_view text) {
            std::vector<std::string_view> items;
            while (true) {
                const size_t comma = text.find(',');
                items.push_back(text.substr(0, comma));
                if (comma == std::string_view::npos) {
                    return items;
                }
                text.remove_prefix(comma + 1);
            }
        };
        const auto gpu = split_list(gpu_list);
        KAFFINITY gpu_mask{};
        for (size_t i = 0; i < gpu.size() && i < 3; ++i) {
            const KAFFINITY mask = gpu[i] == "-" ? 0 : ParseCoreSet(gpu[i], cores);
            (i == 0 ? result.front : i == 1 ? result.back : result.worker) = mask;
            gpu_mask |= mask;
        }
        const auto guest = split_list(guest_list);
        for (size_t i = 0; i < result.guest.size(); ++i) {
            KAFFINITY mask{};
            if (i < guest.size() && guest[i] != "-") {
                mask = ParseCoreSet(guest[i], cores);
            }
            result.guest[i] = mask != 0 ? mask : all & ~gpu_mask;
        }
        LOG_INFO(Common, "Host thread pinning: front {:#x} back {:#x} worker {:#x} guest {:#x}",
                 result.front, result.back, result.worker, fmt::join(result.guest, " "));
        return result;
    }();
    KAFFINITY mask{};
    switch (role) {
    case HostThreadRole::GpuFront:
        mask = layout.front;
        break;
    case HostThreadRole::GpuBack:
        mask = layout.back;
        break;
    case HostThreadRole::VulkanWorker:
        mask = layout.worker;
        break;
    case HostThreadRole::GuestCore:
        mask = index < layout.guest.size() ? layout.guest[index] : 0;
        break;
    }
    if (mask != 0) {
        SetThreadAffinityMask(GetCurrentThread(), mask);
    }
#else
    (void)role;
    (void)index;
#endif
}

#if defined(__linux__) && !defined(__ANDROID__)
namespace {

/// A listing that fails is tried this many times (each walk's visit can run again harmlessly:
/// narrowing a narrowed thread changes nothing).
constexpr int ListAttempts = 3;

/// One listing through `access`, calling `visit(tid)`: no std::function, so nothing allocates.
template <typename Visit>
bool ListOnce(const detail::ThreadAccess& access, const Visit& visit) {
    t_list_errno = 0;
    return access.list(
        access.context, [](void* p, int tid) { (*static_cast<const Visit*>(p))(tid); },
        const_cast<void*>(static_cast<const void*>(&visit)));
}

detail::AffinityRead ReadMask(const detail::ThreadAccess& access, pid_t tid, cpu_set_t& mask) {
    return access.read(access.context, tid, &mask, sizeof(mask));
}

/// Gives `tid` back what the reservation took from it (the one rule, Common::detail::RestoredMask):
/// its mask becomes its current mask with `taken` added, written only if that differs. For a thread
/// with no saved record (`taken` null: one created during the reservation) what was taken is the
/// reserved CPUs, or the caller's mask from before if its mask lies inside them (one the pinned
/// caller created). `used` receives what was given back, for a pending record.
///
/// Returns false if it could not be done: an id whose check fails, a mask that cannot be read, or
/// a write that fails twice. An id that is no longer a thread of this process, or one that exits,
/// is done with. An exception from the access (only an injected one) counts as a failure.
/// `classified` says whether `used` is known: false for a thread with no record whose mask could
/// not be read, which a pending record keeps as late.
bool RestoreOne(const CpuReservation& reservation, const detail::ThreadAccess& access, pid_t tid,
                const cpu_set_t* taken, cpu_set_t& used, bool& classified) noexcept {
    used = taken != nullptr ? *taken : reservation.reserved;
    classified = taken != nullptr;
    try {
        switch (OwnerOf(access, tid)) {
        case detail::ThreadOwnership::Own:
            break;
        case detail::ThreadOwnership::Gone:
            return true;
        case detail::ThreadOwnership::Unknown:
            return false;
        }
        cpu_set_t current;
        switch (ReadMask(access, tid, current)) {
        case detail::AffinityRead::Read:
            break;
        case detail::AffinityRead::Exited:
            return true;
        case detail::AffinityRead::Failed:
            return false;
        }
        if (taken == nullptr) {
            cpu_set_t inside;
            CPU_AND(&inside, &current, &reservation.reserved);
            if (CPU_EQUAL(&inside, &current)) {
                used = reservation.caller;
            }
            classified = true;
        }
        for (int attempt = 0; attempt < 2; ++attempt) {
            if (attempt != 0) {
                // The thread may have changed its own mask since the write that failed: the retry
                // starts from its mask now.
                switch (ReadMask(access, tid, current)) {
                case detail::AffinityRead::Read:
                    break;
                case detail::AffinityRead::Exited:
                    return true;
                case detail::AffinityRead::Failed:
                    return false;
                }
            }
            const cpu_set_t target = detail::RestoredMask(current, used);
            if (CPU_EQUAL(&target, &current)) {
                return true;
            }
            switch (WriteMask(access, tid, target)) {
            case detail::AffinityWrite::Set:
            case detail::AffinityWrite::Exited:
                return true;
            case detail::AffinityWrite::Failed:
                break;
            }
        }
    } catch (...) {
    }
    return false;
}

/// RestoreOne for each of `entries` that has something to give back, marking those that could
/// not be done as pending. Returns how many are pending.
size_t RestoreEntries(const CpuReservation& reservation, const detail::ThreadAccess& access,
                      std::vector<ThreadRecord>& entries) noexcept {
    size_t pending = 0;
    for (ThreadRecord& entry : entries) {
        entry.pending = false;
        if (CPU_COUNT(&entry.taken) == 0) {
            continue;
        }
        cpu_set_t used;
        bool classified = false;
        entry.pending = !RestoreOne(reservation, access, entry.tid,
                                    entry.late ? nullptr : &entry.taken, used, classified);
        if (entry.pending && entry.late && classified) {
            // Its mask could be read this time: what it is owed is known now.
            entry.taken = used;
            entry.late = false;
        }
        pending += entry.pending ? 1 : 0;
    }
    return pending;
}

/// Moves the pending records of reservation.saved into reservation.pending, and empties saved.
/// Without records of threads created during the reservation (pending already holds those), this
/// is a swap and allocates nothing; with them it appends, and a record it cannot allocate is lost
/// (logged).
void KeepPending(CpuReservation& reservation) noexcept {
    std::erase_if(reservation.saved, [](const ThreadRecord& entry) { return !entry.pending; });
    if (reservation.pending.empty()) {
        reservation.pending.swap(reservation.saved);
    } else if (!reservation.saved.empty()) {
        try {
            reservation.pending.insert(reservation.pending.end(), reservation.saved.begin(),
                                       reservation.saved.end());
        } catch (...) {
            LOG_WARNING_NOTHROW(Common,
                                "{} thread(s) that could not get their masks back are not kept "
                                "for a retry: no memory for their records",
                                reservation.saved.size());
        }
    }
    reservation.saved.clear();
}

/// Tries the pending restores again. True if none is left.
bool RetryPending(CpuReservation& reservation, const detail::ThreadAccess& access) noexcept {
    if (reservation.pending.empty()) {
        return true;
    }
    const size_t left = RestoreEntries(reservation, access, reservation.pending);
    std::erase_if(reservation.pending, [](const ThreadRecord& entry) { return !entry.pending; });
    if (left != 0) {
        LOG_WARNING_NOTHROW(Common,
                            "{} thread(s) narrowed by a CPU reservation still could not get their "
                            "masks back",
                            left);
    }
    return left == 0;
}

/// Undoes a reservation: every saved thread gets back what was taken from it, then every thread
/// listed that has no saved record (created during the reservation) gets the reserved CPUs back,
/// or the caller's mask from before if its mask has only reserved CPUs. Release and a failed
/// reservation both use it. What could not be restored stays marked pending in saved (KeepPending
/// keeps it) or is added to pending (threads created during the reservation). It warns if the
/// restore is not complete; if the listing fails, the threads created during the reservation stay
/// as they are.
void RestoreReservation(CpuReservation& reservation, const detail::ThreadAccess& access) noexcept {
    const size_t pending = RestoreEntries(reservation, access, reservation.saved);
    size_t late_pending = 0;
    size_t lost = 0;
    // The late threads this release kept, so that one a later listing attempt restores is not
    // counted. Filled only once a record is kept, which allocates already.
    std::vector<pid_t> kept_now;
    // A test's lister can throw: a restore cut short by an exception is not complete.
    try {
        const auto visit = [&](int tid) {
            if (std::ranges::binary_search(reservation.saved, tid, {}, &ThreadRecord::tid)) {
                return;
            }
            cpu_set_t used;
            bool classified = false;
            if (RestoreOne(reservation, access, tid, nullptr, used, classified)) {
                // A listing tried again may restore one an earlier attempt could not: its record
                // is done with, and no longer counted as kept.
                const size_t removed =
                    std::erase_if(reservation.pending,
                                  [tid](const ThreadRecord& entry) { return entry.tid == tid; });
                if (removed != 0 && std::ranges::find(kept_now, tid) != kept_now.end()) {
                    std::erase(kept_now, tid);
                    --late_pending;
                }
                return;
            }
            // A listing tried again visits it again.
            if (std::ranges::find(reservation.pending, tid, &ThreadRecord::tid) !=
                reservation.pending.end()) {
                return;
            }
            ++late_pending;
            try {
                kept_now.push_back(tid);
                reservation.pending.push_back(ThreadRecord{tid, used, true, !classified});
            } catch (...) {
                ++lost;
            }
        };
        bool listed = false;
        for (int attempt = 0; attempt < ListAttempts && !listed; ++attempt) {
            listed = ListOnce(access, visit);
        }
        if (!listed) {
            LOG_WARNING_NOTHROW(Common,
                                "Could not list the threads to restore the reserved CPUs ({}): "
                                "threads created during the reservation may keep a narrowed "
                                "mask",
                                ListFailure());
        }
    } catch (...) {
        LOG_WARNING_NOTHROW(Common, "Restoring the reserved CPUs was cut short by an exception: "
                                    "threads created during the reservation may keep a narrowed "
                                    "mask");
    }
    if (pending + late_pending != 0) {
        LOG_WARNING_NOTHROW(Common,
                            "{} thread(s) could not get their masks back after the CPU "
                            "reservation: kept, and tried again by the next release or "
                            "reservation (which reserves nothing until then){}",
                            pending + late_pending, lost != 0 ? "; some could not be kept" : "");
    }
}

} // Anonymous namespace

namespace detail {

ThreadAccess ProcessThreadAccess() noexcept {
    return ThreadAccess{
        .list = [](void*, void (*visit)(void*, int),
                   void* visit_context) { return ForEachProcessThread(visit, visit_context); },
        .owner =
            [](void*, int tid) {
                if (syscall(SYS_tgkill, getpid(), tid, 0) == 0) {
                    return ThreadOwnership::Own;
                }
                if (errno == ESRCH) {
                    return ThreadOwnership::Gone;
                }
                LOG_WARNING_NOTHROW(Common, "Could not check that thread {} is ours: {}", tid,
                                    std::strerror(errno));
                return ThreadOwnership::Unknown;
            },
        .read =
            [](void*, int tid, void* mask, std::size_t size) {
                if (sched_getaffinity(tid, size, static_cast<cpu_set_t*>(mask)) == 0) {
                    return AffinityRead::Read;
                }
                if (errno == ESRCH) {
                    return AffinityRead::Exited;
                }
                LOG_WARNING_NOTHROW(Common, "Could not read the affinity of thread {}: {}", tid,
                                    std::strerror(errno));
                return AffinityRead::Failed;
            },
        .write =
            [](void*, int tid, const void* mask, std::size_t size) {
                if (sched_setaffinity(tid, size, static_cast<const cpu_set_t*>(mask)) == 0) {
                    return AffinityWrite::Set;
                }
                if (errno == ESRCH) {
                    return AffinityWrite::Exited;
                }
                LOG_WARNING_NOTHROW(Common, "Could not set the affinity of thread {}: {}", tid,
                                    std::strerror(errno));
                return AffinityWrite::Failed;
            },
        .context = nullptr,
    };
}

namespace {

/// The reservation under its lock. It may throw (an allocation, or a test's lister); `mutated`
/// says whether any thread had been narrowed by then.
std::optional<size_t> ReserveLocked(CpuReservation& reservation, std::span<const u32> cpus,
                                    const ThreadAccess& access, bool& mutated) {
    if (reservation.active || cpus.empty()) {
        return std::nullopt;
    }
    // A thread an earlier reservation could not give its mask back would be saved narrowed, and
    // "restored" narrowed: those are tried first, and while any is left nothing is reserved.
    if (!RetryPending(reservation, access)) {
        return std::nullopt;
    }
    CPU_ZERO(&reservation.reserved);
    for (const u32 cpu : cpus) {
        if (cpu < CPU_SETSIZE) {
            CPU_SET(cpu, &reservation.reserved);
        }
    }
    // No CPU this mask type can name: nothing to reserve, and no reservation.
    if (CPU_COUNT(&reservation.reserved) == 0) {
        LOG_WARNING_NOTHROW(Common, "CPU reservation not made: no CPU below {} to reserve",
                            CPU_SETSIZE);
        return std::nullopt;
    }
    if (sched_getaffinity(0, sizeof(reservation.caller), &reservation.caller) != 0) {
        return std::nullopt;
    }
    // Every reserved CPU must be one the caller may run on now. The kernel reports a mask without
    // its offline CPUs, and every mask written here is built from such a read: a plan made while
    // a CPU was online (SMT turned off since, or a CPU taken offline) would write masks without
    // it, and the kernel does not add it back when it returns. A caller another program moved
    // off part of the plan would be given CPUs it no longer had. Either way, nothing is reserved.
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (CPU_ISSET(cpu, &reservation.reserved) && !CPU_ISSET(cpu, &reservation.caller)) {
            LOG_WARNING_NOTHROW(Common,
                                "CPU reservation not made: CPU {} is offline or outside the "
                                "calling thread's mask",
                                cpu);
            return std::nullopt;
        }
    }
    const pid_t self = gettid();
    // First every thread's mask, changing nothing: if the threads can't all be listed, or a live
    // thread's mask can't be read or its id checked, nothing has been changed and nothing is
    // reserved.
    bool listed = false;
    bool read_failed = false;
    for (int attempt = 0; attempt < ListAttempts && !listed; ++attempt) {
        reservation.saved.clear();
        read_failed = false;
        const auto visit = [&](int tid) {
            // As in the later walks: an id that is no longer a thread of this process (given to
            // another process's thread since the listing) is skipped like one that exited, and one
            // that cannot be checked fails the reservation, as nothing is known about it.
            switch (OwnerOf(access, tid)) {
            case ThreadOwnership::Own:
                break;
            case ThreadOwnership::Gone:
                return;
            case ThreadOwnership::Unknown:
                read_failed = true;
                return;
            }
            // Read only to know it can be: nothing is taken from it yet.
            cpu_set_t mask;
            switch (ReadMask(access, tid, mask)) {
            case AffinityRead::Read:
                reservation.saved.push_back(ThreadRecord{tid, {}, false});
                break;
            case AffinityRead::Exited:
                break;
            case AffinityRead::Failed:
                read_failed = true;
                break;
            }
        };
        listed = ListOnce(access, visit);
    }
    if (!listed) {
        LOG_WARNING_NOTHROW(Common, "Could not list the threads of the process: {}", ListFailure());
    }
    if (!listed || read_failed) {
        reservation.saved.clear();
        return std::nullopt;
    }
    std::ranges::sort(reservation.saved, {}, &ThreadRecord::tid);
    // The caller must be among them: a /proc of another PID namespace lists other ids. Its record
    // is its whole mask from before, which it gets back however it pins itself meanwhile.
    const auto caller_entry =
        std::ranges::lower_bound(reservation.saved, self, {}, &ThreadRecord::tid);
    if (caller_entry == reservation.saved.end() || caller_entry->tid != self) {
        LOG_WARNING_NOTHROW(Common, "The thread listing does not include the calling thread: "
                                    "nothing is reserved");
        reservation.saved.clear();
        return std::nullopt;
    }
    caller_entry->taken = reservation.caller;
    size_t count = 0;
    mutated = true;
    // A live thread that could not be moved fails the reservation: the undo below, nothing
    // reserved, and the caller left unpinned.
    bool narrow_failed = false;
    for (ThreadRecord& entry : reservation.saved) {
        if (entry.tid == self) {
            continue;
        }
        const ThreadOwnership owner = OwnerOf(access, entry.tid);
        if (owner == ThreadOwnership::Gone) {
            continue;
        }
        // Its mask now, not the one listed: it may have changed its own since, and narrowing the
        // listed one would undo that change. A read that fails fails the reservation, as in the
        // second walk; one that cannot be checked too.
        cpu_set_t current;
        const AffinityRead read = owner == ThreadOwnership::Own
                                      ? ReadMask(access, entry.tid, current)
                                      : AffinityRead::Failed;
        if (read == AffinityRead::Exited) {
            continue;
        }
        if (read == AffinityRead::Failed) {
            narrow_failed = true;
            break;
        }
        cpu_set_t left;
        const Narrowed narrowed =
            NarrowThread(access, entry.tid, current, reservation.reserved, left);
        if (narrowed == Narrowed::Failed) {
            narrow_failed = true;
            break;
        }
        entry.taken = TakenCpus(current, left);
        count += narrowed == Narrowed::Changed ? 1 : 0;
    }
    // Again for a thread created since the list, which started with its creator's mask from
    // before or after the narrowing. One this walk narrows gets a record of what it took, and one
    // it fails to narrow an empty record, as the narrowing pass does, so that the undo gives
    // nothing to a thread it took nothing from.
    // A read failure counts for the attempt it happened in: one that fails is tried again, and
    // narrowing a narrowed thread again changes nothing (nor the count).
    bool relisted = false;
    bool relist_read_failed = false;
    for (int attempt = 0; attempt < ListAttempts && !relisted && !narrow_failed; ++attempt) {
        relist_read_failed = false;
        const auto visit = [&](int tid) {
            if (narrow_failed ||
                std::ranges::binary_search(reservation.saved, tid, {}, &ThreadRecord::tid)) {
                return;
            }
            // An id from the listing may have been given to another process's thread since. Still
            // possible between this check and the write in NarrowThread. One that cannot be checked
            // fails the reservation.
            switch (OwnerOf(access, tid)) {
            case ThreadOwnership::Own:
                break;
            case ThreadOwnership::Gone:
                return;
            case ThreadOwnership::Unknown:
                narrow_failed = true;
                return;
            }
            cpu_set_t mask;
            cpu_set_t left;
            switch (ReadMask(access, tid, mask)) {
            case AffinityRead::Read:
                switch (NarrowThread(access, tid, mask, reservation.reserved, left)) {
                case Narrowed::Changed: {
                    ++count;
                    // Created since the first listing, it has no record: what this walk took is
                    // kept as one, so that the release gives back exactly that, as for the
                    // threads narrowed before. Kept sorted, for the lookups above. An exception
                    // (no memory) takes the reservation's undo.
                    const auto at =
                        std::ranges::lower_bound(reservation.saved, tid, {}, &ThreadRecord::tid);
                    reservation.saved.insert(at, ThreadRecord{tid, TakenCpus(mask, left), false});
                    break;
                }
                case Narrowed::Unchanged:
                    break;
                case Narrowed::Failed: {
                    narrow_failed = true;
                    // Nothing was taken from it. An exception (no memory) takes the undo, and then
                    // it has no record: the inheritance rule gives it the reserved CPUs.
                    const auto at =
                        std::ranges::lower_bound(reservation.saved, tid, {}, &ThreadRecord::tid);
                    reservation.saved.insert(at, ThreadRecord{tid, {}, false});
                    break;
                }
                }
                break;
            case AffinityRead::Exited:
                break;
            case AffinityRead::Failed:
                relist_read_failed = true;
                break;
            }
        };
        relisted = ListOnce(access, visit);
    }
    if (narrow_failed) {
        LOG_WARNING_NOTHROW(Common, "A thread could not be moved off the CPUs to reserve: nothing "
                                    "is reserved");
    } else if (!relisted) {
        LOG_WARNING_NOTHROW(Common, "Could not list the threads of the process again: {}",
                            ListFailure());
    }
    if (narrow_failed || !relisted || relist_read_failed) {
        // Undo everything as Release would, and reserve nothing, so that the caller does not pin
        // itself. RestoreReservation warns if the undo is not clean; what it could not restore is
        // kept for the next attempt.
        RestoreReservation(reservation, access);
        KeepPending(reservation);
        return std::nullopt;
    }
    reservation.active = true;
    return count;
}

} // Anonymous namespace

std::optional<size_t> ReserveCpusForCurrentThread(std::span<const u32> cpus,
                                                  const ThreadAccess& access) noexcept {
    try {
        CpuReservation& reservation = Reservation();
        std::scoped_lock lock{reservation.mutex};
        bool mutated = false;
        try {
            return ReserveLocked(reservation, cpus, access, mutated);
        } catch (...) {
            // From the first narrowing on, an exception takes the same undo as a failed listing;
            // nothing is reserved, so the caller stays unpinned.
            if (mutated) {
                RestoreReservation(reservation, access);
                KeepPending(reservation);
            }
            reservation.saved.clear();
            reservation.active = false;
            LOG_WARNING_NOTHROW(Common, "CPU reservation failed with an exception: nothing "
                                        "reserved");
            return std::nullopt;
        }
    } catch (...) {
        // The lock itself failed: nothing was changed.
        LOG_WARNING_NOTHROW(Common, "CPU reservation not made: its lock could not be taken");
        return std::nullopt;
    }
}

void ReleaseReservedCpus(const ThreadAccess& access) noexcept {
    try {
        CpuReservation& reservation = Reservation();
        std::scoped_lock lock{reservation.mutex};
        // Restores an earlier release could not complete are tried again first.
        (void)RetryPending(reservation, access);
        if (!reservation.active) {
            return;
        }
        // The recorded threads first, from the list itself, so they are restored even if the
        // listing fails; only to ids that are still threads of this process. It warns if not clean,
        // and what it could not restore is kept for the next release or reservation.
        RestoreReservation(reservation, access);
        reservation.active = false;
        KeepPending(reservation);
    } catch (...) {
        // The lock itself failed: the reservation is left as it is.
        LOG_WARNING_NOTHROW(Common, "Reserved CPUs not released: the reservation's lock could not "
                                    "be taken, so it stays active");
    }
}

} // namespace detail
#endif

std::optional<size_t> ReserveCpusForCurrentThread(std::span<const u32> cpus) noexcept {
#if defined(__linux__) && !defined(__ANDROID__)
    return detail::ReserveCpusForCurrentThread(cpus, detail::ProcessThreadAccess());
#else
    (void)cpus;
    return std::nullopt;
#endif
}

void ReleaseReservedCpus() noexcept {
#if defined(__linux__) && !defined(__ANDROID__)
    detail::ReleaseReservedCpus(detail::ProcessThreadAccess());
#endif
}

bool ReserveGpuBackCore() noexcept {
#if defined(__linux__) && !defined(__ANDROID__)
    // The plan is built before the back starts (ReservesGpuBackCore); a failure to build it here
    // still leaves the back unpinned rather than throwing.
    const GpuThreadPinning* plan = nullptr;
    try {
        plan = &LinuxPinningPlan();
    } catch (...) {
        LOG_WARNING_NOTHROW(Common, "GPU back core not reserved: the pinning plan could not be "
                                    "read, so the GPU back thread is left unpinned");
        return false;
    }
    if (!plan->back_core_reserved) {
        return true;
    }
    if (const auto count = ReserveCpusForCurrentThread(plan->back)) {
        try {
            LOG_INFO(Common, "GPU back core reserved: {} other threads moved off it", *count);
        } catch (...) {
        }
        return true;
    }
    LOG_WARNING_NOTHROW(Common, "GPU back core not reserved: the GPU back thread is left unpinned");
    return false;
#else
    return true;
#endif
}

void ReleaseGpuBackCore() noexcept {
    ReleaseReservedCpus();
}

bool ReservesGpuBackCore() {
#if defined(__linux__) && !defined(__ANDROID__)
    return LinuxPinningPlan().back_core_reserved;
#else
    return false;
#endif
}

bool PlansGpuThreadPinning() {
#if defined(__linux__) && !defined(__ANDROID__)
    return !LinuxPinningPlan().back.empty();
#else
    return false;
#endif
}

void SetCurrentThreadToEfficiencyCores() {
#if defined(__ANDROID__)
    if (ADPF::AddCurrentThread(ADPF::Session::Background)) {
        SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
        return;
    }
    SetCurrentThreadCoreGroup(CoreGroup::Efficiency);
#elif defined(_WIN32)
    if (const WindowsCpuSets& sets = CpuSets(); sets.hybrid) {
        SelectCurrentThreadCpuSets(sets.efficiency);
    }
#endif
}

void SetCurrentThreadToBackgroundWork() {
#if defined(__ANDROID__)
    ADPF::AddCurrentThread(ADPF::Session::Background);
    SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
#elif defined(_WIN32)
    if (const WindowsCpuSets& sets = CpuSets(); sets.hybrid) {
        SelectCurrentThreadCpuSets({});
    }
#endif
}

void SetCurrentThreadToAllCores() {
#if defined(__ANDROID__)
    ADPF::RemoveCurrentThread();
    SetCurrentThreadCoreGroup(CoreGroup::Unrestricted);
#elif defined(_WIN32)
    if (const WindowsCpuSets& sets = CpuSets(); sets.hybrid) {
        SelectCurrentThreadCpuSets({});
    }
#endif
}

void RefreshThreadPolicies() {
#if defined(__ANDROID__)
    CpuTopologyState& state = State();
    std::scoped_lock topology_lock{state.topology_mutex};
    RefreshTopologyLocked(state);

    std::scoped_lock policy_lock{state.policy_mutex};
    std::erase_if(state.policies, [&state](const ThreadPolicy& policy) {
        bool gone = false;
        if (policy.has_nice &&
            setpriority(PRIO_PROCESS, static_cast<id_t>(policy.tid), policy.nice_value) != 0 &&
            errno == ESRCH) {
            gone = true;
        }
        if (!gone) {
            ApplyCoreGroupLocked(state, policy.tid, policy.group, &gone);
        }
        return gone;
    });
    SnapshotCanaryLocked(state);
#endif
}

void PollThreadPolicies() {
#if defined(__ANDROID__)
    static const bool needed = !KernelPreservesRequestedAffinity();
    if (!needed) {
        return;
    }

    CpuTopologyState& state = State();
    if (!DueForPoll(state)) {
        return;
    }

    pid_t tid;
    cpu_set_t expected;
    {
        std::scoped_lock lock{state.topology_mutex};
        if (!state.canary_valid) {
            return;
        }
        tid = state.canary_tid;
        expected = state.canary_mask;
    }

    cpu_set_t current;
    CPU_ZERO(&current);
    if (sched_getaffinity(tid, sizeof(current), &current) == 0 &&
        std::memcmp(&current, &expected, sizeof(current)) == 0) {
        return;
    }
    RefreshThreadPolicies();
#endif
}

#ifdef ARCHITECTURE_x86_64
// On Linux and UNIX systems, a futex would nominally be used to cover the costs
// the idea is that it's intuitivelly cheaper to use a direct instruction as opposed to a full futex call
// the underlying libc++ implementation uses pthread_cond_timedwait which MAY invoke a futex
// Let's pretend the OS is too expensive to jump into, and avoid ANY context switches
// this should *IN THEORY* lower CPU usage while just waiting for stuff effectively
// For windows the minimal quanta resolution is about 500us, and normal CRT cond var is 1.5ms(?)
// so may as well avoid that too
// Let's just give ALL platforms the same mechanisms (almost) for when they have umonitor OR waitpkg
#ifdef __clang__
__attribute__((target("waitpkg,mwaitx")))
#elif defined(__GNUC__)
#pragma GCC target("waitpkg")
#pragma GCC target("mwaitx")
#endif
bool Event::WaitFor(const std::chrono::nanoseconds time) {
#ifdef _WIN32
    auto const& caps = Common::g_cpu_caps;
    const auto deadline = EventWaitDeadline(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()), time);
    const auto remaining = [deadline] {
        return deadline - std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch());
    };
    const u64 ticks_per_second = Common::g_wall_clock.NsToTicks(std::chrono::seconds{1});
    if (caps.monitorx) {
        while (true) {
            // Armed monitor, as per manual, MWAITX must be conditional if the condition isn't satisfied
            // to prevent a race condition.
            _mm_monitorx(reinterpret_cast<u64*>(std::addressof(is_set)), 0, 0);
            if (!is_set.load()) {
                const u32 cycles = MwaitxTimeoutCycles(remaining(), ticks_per_second);
                if (cycles != 0) {
                    // See here: https://github.com/torvalds/linux/blob/948a64995aca6820abefd17f1a4258f5835c5ad9/arch/x86/lib/delay.c#L93
                    // MWAITX accepts a 32-bit input timer which determines the total number of cycles to wait for
                    // NOT THE TOTAL ABSOLUTE TSC VALUE, it's just a delta
                    // BIT[1] = use a timer
                    // Hint = 0: Use C1 state when sleepy (means slower wakeup but better savings)
                    _mm_mwaitx(1 << 1, 0u, cycles);
                    continue;
                } else
                    return false; //timeout
            }
            bool expected = true;
            if (is_set.compare_exchange_weak(expected, false, std::memory_order_release))
                return true;
        }
    }
    if (caps.waitpkg) {
        // #UD If CPUID.7.0:ECX.WAITPKG[bit 5]=0.
        while (true) {
            _umonitor(std::addressof(is_set));
            if (!is_set.load()) {
                // UMWAIT also wakes early on interrupts, and its result (CF) only reports the OS
                // limit (IA32_UMWAIT_CONTROL). Wait again until the deadline, as for MWAITX. The
                // bounded budget keeps the absolute TSC deadline from wrapping.
                const u32 cycles = MwaitxTimeoutCycles(remaining(), ticks_per_second);
                if (cycles == 0)
                    return false; // timeout
                _umwait(0, Common::X64::FencedRDTSC() + cycles); // umwait is absolute time!!!
                continue;
            }
            bool expected = true;
            if (is_set.compare_exchange_weak(expected, false, std::memory_order_release))
                return true;
        }
    }
    while (!is_set.load() && remaining() > std::chrono::nanoseconds::zero())
        Common::Windows::SleepForOneTick();
    bool expected = true;
    return is_set.compare_exchange_strong(expected, false, std::memory_order_release);
#else
    std::unique_lock lk{mutex};
    const auto now = std::chrono::steady_clock::now();
    const auto deadline = std::chrono::steady_clock::time_point{EventWaitDeadline(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()), time)};
    if (!condvar.wait_until(lk, deadline, [this] { return is_set.load(); }))
        return false;
    is_set = false;
    return true;
#endif
}
#else
bool Event::WaitFor(const std::chrono::nanoseconds time) {
#ifdef _WIN32
    auto const end = Common::g_wall_clock.GetTimeNS() + time;
    while (!is_set.load() && end > Common::g_wall_clock.GetTimeNS())
        Common::Windows::SleepForOneTick();
    if (is_set.load())
        Reset();
    return true;
#else
    std::unique_lock lk{mutex};
    const auto now = std::chrono::steady_clock::now();
    const auto deadline = std::chrono::steady_clock::time_point{EventWaitDeadline(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()), time)};
    if (!condvar.wait_until(lk, deadline, [this] { return is_set.load(); }))
        return false;
    is_set = false;
    return true;
#endif
}
#endif

// Any non-zero value of the flag ends the wait (our PhysicalCore keeps its interrupt flag as an
// atomic<u32>, waited on with Nx2Wait as well).
template <typename T>
#if defined(ARCHITECTURE_x86_64) && defined(__clang__)
__attribute__((target("waitpkg,mwaitx")))
#endif
static bool WaitForFlagImpl(const std::atomic<T>& flag,
                            std::chrono::steady_clock::time_point deadline) {
#ifdef ARCHITECTURE_x86_64
    if (const auto& caps = Common::g_cpu_caps; caps.monitorx || caps.waitpkg) {
        auto* const line = const_cast<std::atomic<T>*>(std::addressof(flag));
        const u64 ticks_per_second = Common::g_wall_clock.NsToTicks(std::chrono::seconds{1});
        while (true) {
            if (caps.monitorx) {
                _mm_monitorx(line, 0, 0);
            } else {
                _umonitor(line);
            }
            if (flag.load(std::memory_order_acquire) != T{}) {
                return true;
            }
            // Armed before the load, so a store after it ends the wait. Interrupts and stores to
            // the rest of the line end it early too: wait again until the deadline.
            const u32 cycles = MwaitxTimeoutCycles(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    deadline - std::chrono::steady_clock::now()),
                ticks_per_second);
            if (cycles == 0) {
                return false;
            }
            if (caps.monitorx) {
                _mm_mwaitx(1 << 1, 0u, cycles);
            } else {
                _umwait(0, Common::X64::FencedRDTSC() + cycles);
            }
        }
    }
#endif
    while (flag.load(std::memory_order_acquire) == T{} && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    return flag.load(std::memory_order_acquire) != T{};
}

bool WaitForFlag(const std::atomic<bool>& flag, std::chrono::steady_clock::time_point deadline) {
    return WaitForFlagImpl(flag, deadline);
}

bool WaitForFlag(const std::atomic<u32>& flag, std::chrono::steady_clock::time_point deadline) {
    return WaitForFlagImpl(flag, deadline);
}

bool Event::SpinFor(const std::chrono::nanoseconds time) {
    const auto deadline = std::chrono::steady_clock::now() + time;
    while (WaitForFlag(is_set, deadline)) {
        bool expected = true;
        if (is_set.compare_exchange_strong(expected, false, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

#ifdef _WIN32
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

Event::~Event() {
    if (sleep_wake) {
        CloseHandle(sleep_wake);
    }
}

void Event::WakeSleeper() {
    SetEvent(sleep_wake);
}

// Timer and wake event as in Eglantine #538 (a51de161ed, pretend7979): a high-resolution timer
// can expire between timer-resolution ticks.
bool Event::SleepFor(const std::chrono::nanoseconds time) {
    struct Timer {
        Timer() {
            handle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                            TIMER_ALL_ACCESS);
            if (!handle) {
                handle = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
            }
        }
        ~Timer() {
            if (handle) {
                CloseHandle(handle);
            }
        }
        HANDLE handle;
    };
    static thread_local Timer timer;
    using TimerTicks = std::chrono::duration<s64, std::ratio<1, 10'000'000>>;

    std::unique_lock lk{mutex};
    const auto deadline = std::chrono::steady_clock::time_point{EventWaitDeadline(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()), time)};
    if (!sleep_wake) {
        sleep_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    while (!is_set.load()) {
        const auto remaining = deadline - std::chrono::steady_clock::now();
        if (remaining <= std::chrono::nanoseconds::zero()) {
            return false;
        }
        LARGE_INTEGER due{};
        due.QuadPart = -std::chrono::ceil<TimerTicks>(remaining).count();
        if (!sleep_wake || !timer.handle ||
            !SetWaitableTimerEx(timer.handle, &due, 0, nullptr, nullptr, nullptr, 0)) {
            condvar.wait_until(lk, deadline, [this] { return is_set.load(); });
            continue;
        }
        // Set() signals sleep_wake while a sleeper waits; the timeout only backs up the timer.
        ++sleepers;
        lk.unlock();
        const HANDLE handles[]{static_cast<HANDLE>(sleep_wake), timer.handle};
        const auto backstop = std::chrono::ceil<std::chrono::milliseconds>(remaining).count() + 1;
        const DWORD result = WaitForMultipleObjects(
            2, handles, FALSE, static_cast<DWORD>((std::min<s64>)(backstop, INFINITE - 1)));
        lk.lock();
        --sleepers;
        if (result == WAIT_FAILED) {
            condvar.wait_until(lk, deadline, [this] { return is_set.load(); });
        }
    }
    is_set = false;
    return true;
}
#else
bool Event::SleepFor(const std::chrono::nanoseconds time) {
    return WaitFor(time);
}
#endif

} // namespace Common
