// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif
#include "common/settings.h"
#include "core/arm/dynarmic/arm_dynarmic.h"
#include "core/arm/dynarmic/arm_dynarmic_64.h"
#include "core/arm/dynarmic/dynarmic_exclusive_monitor.h"
#include "core/arm/dynarmic/jit_warmup.h"
#include "core/arm/dynarmic/window_trace.h"
#include "core/core_timing.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/nx2_thread_stats.h"
#include "core/memory.h"
#include "dynarmic/interface/A64/config.h"
#include "video_core/nx2_stutter_trace.h"

namespace Core {

using namespace Common::Literals;

namespace {

bool Nx2EnvOn(const char* name) {
    const char* value = std::getenv(name);
    return value == nullptr || value[0] != '0';
}

// EDEN_NX2_GUEST_THREAD_STATS and EDEN_NX2_STUTTER_TRACE: the JIT's dispatcher counters of each
// core's JITs (one per process).
std::array<Dynarmic::A64::UserConfig::Counters, Hardware::NUM_CPU_CORES> g_jit_counters{};
// EDEN_NX2_STUTTER_TRACE: each core's counters already added to the stutter trace.
std::array<Dynarmic::A64::UserConfig::Counters, Hardware::NUM_CPU_CORES> g_jit_traced{};
// Code invalidations of any core: each core's cached code page is stale after one.
std::atomic<u64> g_code_invalidations{0};

// EDEN_NX2_GUEST_SAMPLE=<path prefix>: guest call-stack sampling. A sampler thread halts every
// application core's JIT each EDEN_NX2_GUEST_SAMPLE_US (default 1000) microseconds; the halted core
// writes one line to <prefix>.core<N> and runs on: "mono_ns tid pc lr sp fp-chain-return-addresses"
// (hex, CLOCK_MONOTONIC ns). Host profilers see JIT'd guest code only as its leaf block; this gives
// the guest callers (frame-pointer walk, as Core::GetBacktrace) of a hitch in game code.
constexpr Dynarmic::HaltReason GuestSampleHalt = Dynarmic::HaltReason::UserDefined7;

class GuestSampler {
public:
    static GuestSampler& Get() {
        static GuestSampler s;
        return s;
    }
    bool Enabled() const {
        return m_prefix != nullptr;
    }
    void Add(Dynarmic::A64::Jit* jit) {
        std::scoped_lock lk{m_mutex};
        m_jits.push_back(jit);
        if (!m_thread.joinable()) {
            m_thread = std::thread([this] { Loop(); });
            m_thread.detach();
        }
    }
    void Remove(Dynarmic::A64::Jit* jit) {
        std::scoped_lock lk{m_mutex};
        std::erase(m_jits, jit);
    }
    void Write(size_t core, Kernel::KThread* thread, const Dynarmic::A64::Jit& jit) {
        if (core >= m_files.size()) {
            return;
        }
        FILE*& f = m_files[core];
        if (f == nullptr) {
            const std::string path = std::string{m_prefix} + ".core" + std::to_string(core);
            f = std::fopen(path.c_str(), "w");
            if (f == nullptr) {
                return;
            }
            std::setvbuf(f, nullptr, _IOFBF, 1 << 20);
        }
        const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
        u64 fp = jit.GetRegister(29);
        std::fprintf(f, "%llu %llx %llx %llx %llx", static_cast<unsigned long long>(now),
                     static_cast<unsigned long long>(thread ? thread->GetThreadId() : 0),
                     static_cast<unsigned long long>(jit.GetPC()),
                     static_cast<unsigned long long>(jit.GetRegister(30)),
                     static_cast<unsigned long long>(jit.GetSP()));
        if (thread != nullptr && thread->GetOwnerProcess() != nullptr) {
            auto& memory = thread->GetOwnerProcess()->GetMemory();
            for (int i = 0; i < 48; i++) {
                if (fp == 0 || (fp % 8) != 0 || !memory.IsValidVirtualAddressRange(fp, 16)) {
                    break;
                }
                const u64 lr = memory.Read64(fp + 8);
                fp = memory.Read64(fp);
                std::fprintf(f, " %llx", static_cast<unsigned long long>(lr));
            }
        }
        std::fputc('\n', f);
    }

private:
    GuestSampler() {
        const char* prefix = std::getenv("EDEN_NX2_GUEST_SAMPLE");
        if (prefix != nullptr && prefix[0] != '\0' && std::string_view{prefix} != "0") {
            m_prefix = prefix;
        }
        if (const char* us = std::getenv("EDEN_NX2_GUEST_SAMPLE_US")) {
            m_period_us = std::max(50, std::atoi(us));
        }
    }
    void Loop() {
        while (true) {
            std::this_thread::sleep_for(std::chrono::microseconds(m_period_us));
            std::scoped_lock lk{m_mutex};
            for (auto* jit : m_jits) {
                jit->HaltExecution(GuestSampleHalt);
            }
        }
    }

    const char* m_prefix = nullptr;
    int m_period_us = 1000;
    std::mutex m_mutex;
    std::vector<Dynarmic::A64::Jit*> m_jits;
    std::thread m_thread;
    std::array<FILE*, Hardware::NUM_CPU_CORES> m_files{};
};

void TraceJit(size_t core) {
    const auto& now = g_jit_counters[core];
    auto& traced = g_jit_traced[core];
    if (now.blocks_compiled == traced.blocks_compiled && now.cache_clears == traced.cache_clears &&
        now.blocks_invalidated == traced.blocks_invalidated &&
        now.fastmem_recompiles == traced.fastmem_recompiles) {
        return;
    }
    VideoCommon::StutterTrace::AddJit(
        core,
        {
            .compile_ns = now.compile_ns - traced.compile_ns,
            .blocks = now.blocks_compiled - traced.blocks_compiled,
            .clears = now.cache_clears - traced.cache_clears,
            .full_clears = now.full_clears - traced.full_clears,
            .invalidated = now.blocks_invalidated - traced.blocks_invalidated,
            .invalidated_bytes = now.invalidated_bytes - traced.invalidated_bytes,
            .fastmem_recompiles = now.fastmem_recompiles - traced.fastmem_recompiles,
        },
        now.code_bytes);
    traced = now;
}
} // Anonymous namespace

DynarmicCallbacks64::DynarmicCallbacks64(ArmDynarmic64& parent, Kernel::KProcess* process)
    : m_parent{parent}, m_memory(process->GetMemory())
    , m_process(process), m_debugger_enabled{parent.m_system.DebuggerEnabled()}
    , m_check_memory_access{m_debugger_enabled || !Settings::values.cpuopt_ignore_memory_aborts.GetValue()}
{}

u64 DynarmicCallbacks64::MemoryRead(u64 vaddr, size_t size) {
    CheckMemoryAccess(vaddr, size, Kernel::DebugWatchpointType::Read);
    u64 value{};
    switch (size) {
    case sizeof(u64): value = m_memory.Read64(vaddr); break;
    case sizeof(u32): value = m_memory.Read32(vaddr); break;
    case sizeof(u16): value = m_memory.Read16(vaddr); break;
    case sizeof(u8): value = m_memory.Read8(vaddr); break;
    default: UNREACHABLE();
    }
    // With memory aborts ignored the guest keeps running on zeros: say where it read from.
    if (auto& unmapped = Core::Memory::UnmappedReadFlag(); unmapped != 0) {
        unmapped = 0;
        static std::atomic<u32> logged{};
        if (logged.fetch_add(1) < 32) {
            LOG_ERROR(Core_ARM, "Unmapped read {:#x} ({} bytes) at pc {:#x} lr {:#x} sp {:#x}", vaddr, size,
                      m_parent.m_jit->GetPC(), m_parent.m_jit->GetRegister(30), m_parent.m_jit->GetSP());
        }
    }
    return value;
}
Dynarmic::A64::Vector DynarmicCallbacks64::MemoryRead128(u64 vaddr) {
    CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Read);
    return {m_memory.Read64(vaddr), m_memory.Read64(vaddr + 8)};
}

std::optional<u32> DynarmicCallbacks64::MemoryReadCode(u64 vaddr) {
    if (!m_memory.IsValidVirtualAddressRange(vaddr, sizeof(u32)))
        return std::nullopt;
    auto const aligned_vaddr = vaddr & ~Core::Memory::LICHII_PAGEMASK;
    const u64 invalidations = g_code_invalidations.load(std::memory_order_acquire);
    if (last_code_addr != aligned_vaddr || code_invalidations != invalidations) {
        m_memory.ReadBlock(aligned_vaddr, &cached_code_page, sizeof(cached_code_page));
        last_code_addr = aligned_vaddr;
        code_invalidations = invalidations;
    }
    const u32 instruction = cached_code_page.inst[(vaddr & Core::Memory::LICHII_PAGEMASK) / sizeof(u32)];
    if (WindowTrace::Enabled() && m_process->GetProgramId() == WindowTrace::ProgramId) {
        if (!m_window_trace) {
            m_window_trace = WindowTrace::sessions.Find(m_process);
        }
        if (m_window_trace) {
            return WindowTrace::InstructionFor(m_window_trace->base, vaddr, instruction);
        }
    }
    return instruction;
}

void DynarmicCallbacks64::MemoryWrite(Dynarmic::A64::VAddr vaddr, u64 value, std::size_t size) {
    if (CheckMemoryAccess(vaddr, size, Kernel::DebugWatchpointType::Write)) {
        switch (size) {
        case sizeof(u64): return m_memory.Write64(vaddr, u64(value));
        case sizeof(u32): return m_memory.Write32(vaddr, u32(value));
        case sizeof(u16): return m_memory.Write16(vaddr, u16(value));
        case sizeof(u8): return m_memory.Write8(vaddr, u8(value));
        default: UNREACHABLE();
        }
    }
}
void DynarmicCallbacks64::MemoryWrite128(u64 vaddr, Dynarmic::A64::Vector value) {
    if (CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write)) {
        m_memory.Write64(vaddr, value[0]);
        m_memory.Write64(vaddr + 8, value[1]);
    }
}

bool DynarmicCallbacks64::MemoryWriteExclusive8(u64 vaddr, std::uint8_t value, std::uint8_t expected) {
    return CheckMemoryAccess(vaddr, 1, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive8(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive16(u64 vaddr, std::uint16_t value, std::uint16_t expected) {
    return CheckMemoryAccess(vaddr, 2, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive16(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive32(u64 vaddr, std::uint32_t value, std::uint32_t expected) {
    return CheckMemoryAccess(vaddr, 4, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive32(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive64(u64 vaddr, std::uint64_t value, std::uint64_t expected) {
    return CheckMemoryAccess(vaddr, 8, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive64(vaddr, value, expected);
}
bool DynarmicCallbacks64::MemoryWriteExclusive128(u64 vaddr, Dynarmic::A64::Vector value, Dynarmic::A64::Vector expected) {
    return CheckMemoryAccess(vaddr, 16, Kernel::DebugWatchpointType::Write) &&
            m_memory.WriteExclusive128(vaddr, value, expected);
}

void DynarmicCallbacks64::InstructionCacheOperationRaised(Dynarmic::A64::InstructionCacheOperation op, u64 value) {
    last_code_addr = u64(-1); //invalidate cached page
    switch (op) {
    case Dynarmic::A64::InstructionCacheOperation::InvalidateByVAToPoU: {
        static constexpr u64 ICACHE_LINE_SIZE = 64;
        const u64 cache_line_start = value & ~(ICACHE_LINE_SIZE - 1);
        m_parent.InvalidateCacheRange(cache_line_start, ICACHE_LINE_SIZE);
        break;
    }
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoU:
        m_parent.ClearInstructionCache();
        break;
    case Dynarmic::A64::InstructionCacheOperation::InvalidateAllToPoUInnerSharable:
    default:
        LOG_DEBUG(Core_ARM, "Unprocesseed instruction cache operation: {}", op);
        break;
    }
    m_parent.m_jit->HaltExecution(Dynarmic::HaltReason::CacheInvalidation);
}

void DynarmicCallbacks64::ExceptionRaised(u64 pc, Dynarmic::A64::Exception exception) {
    if (m_window_trace && exception == Dynarmic::A64::Exception::Breakpoint) {
        const auto point = WindowTrace::Identify(m_window_trace->base, pc, m_memory.Read32(pc));
        if (point != WindowTrace::Point::None) {
            auto& jit = *m_parent.m_jit;
            const u64 x0 = jit.GetRegister(0);
            const u64 x1 = jit.GetRegister(1);
            u64 native = 0;
            if (point == WindowTrace::Point::WindowInitialize) {
                native = m_memory.Read64(x1 + 0x18);
            } else if (point == WindowTrace::Point::NativeInitialize ||
                       point == WindowTrace::Point::Acquire ||
                       point == WindowTrace::Point::Finalize) {
                native = m_memory.Read64(x0);
            }
            const auto identity = m_window_trace->Record(
                point, m_tpidrro_el0, point == WindowTrace::Point::WindowInitialize ? x0 : 0, native);
            if (!identity) {
                WindowTrace::Resume(point, jit, m_memory);
                return;
            }
            u32 registrations = 0;
            if (identity->native != 0) {
                for (u32 i = 0; i < 8; ++i) {
                    const u64 entry = m_window_trace->base + 0xF633F8 + i * 0x128;
                    registrations += m_memory.Read64(entry) == identity->native;
                }
            }
            LOG_INFO(Core_ARM, "Star Fox window trace session={} {} pc={:#x} lr={:#x} tls={:#x} window={:#x} native={:#x} registrations={} x0={:#x}",
                     m_window_trace->id, WindowTrace::Name(point), pc, jit.GetRegister(30),
                     m_tpidrro_el0, identity->window, identity->native, registrations, x0);
            if (point == WindowTrace::Point::NativeInitialize) {
                const u32 count = static_cast<u32>(jit.GetRegister(2));
                LOG_INFO(Core_ARM, "Star Fox window textures session={} tls={:#x} native={:#x} count={}",
                         m_window_trace->id, m_tpidrro_el0, identity->native, count);
                for (u32 i = 0; i < std::min(count, 4U); ++i) {
                    const u64 texture = x1 + i * 0x28;
                    LOG_INFO(Core_ARM, "Star Fox window texture session={} tls={:#x} native={:#x} index={} {}x{} format={} block_format={} pitch_gobs={} block_height={} fd={} pool_size={:#x} offset={:#x}",
                             m_window_trace->id, m_tpidrro_el0, identity->native,
                             i, m_memory.Read32(texture + 8), m_memory.Read32(texture + 12),
                             m_memory.Read8(texture + 16), m_memory.Read8(texture + 17),
                             m_memory.Read32(texture + 20), m_memory.Read32(texture + 24),
                             m_memory.Read32(texture + 28), m_memory.Read32(texture + 32),
                             m_memory.Read32(texture + 36));
                }
            } else if (point == WindowTrace::Point::ValidateTexture) {
                const u64 texture = jit.GetRegister(25);
                LOG_INFO(Core_ARM, "Star Fox window validation session={} tls={:#x} native={:#x} required_size={:#x} alignment={:#x} pool_size={:#x} offset={:#x}",
                         m_window_trace->id, m_tpidrro_el0, identity->native,
                         m_memory.Read64(jit.GetSP() + 0x10), m_memory.Read32(jit.GetSP() + 0x18),
                         m_memory.Read32(texture + 12), m_memory.Read32(texture + 16));
            } else if (point == WindowTrace::Point::Acquire || point == WindowTrace::Point::Finalize) {
                if (point == WindowTrace::Point::Acquire && registrations == 0) {
                    for (u32 i = 0; i < 8; ++i) {
                        const u64 entry = m_window_trace->base + 0xF633F8 + i * 0x128;
                        LOG_INFO(Core_ARM, "Star Fox window slot session={} tls={:#x} requested={:#x} slot={} native={:#x} active={}",
                                 m_window_trace->id, m_tpidrro_el0, identity->native, i,
                                 m_memory.Read64(entry), m_memory.Read8(entry + 0x120));
                    }
                }
            }
            WindowTrace::Resume(point, jit, m_memory);
            return;
        }
    }
    switch (exception) {
    case Dynarmic::A64::Exception::WaitForEvent:
    case Dynarmic::A64::Exception::Yield: {
        if (Kernel::Nx2ThreadStats::g_enabled) {
            Kernel::Nx2ThreadStats::CountHint(
                Kernel::Nx2ThreadStats::t_run,
                static_cast<size_t>(exception) -
                    static_cast<size_t>(Dynarmic::A64::Exception::WaitForInterrupt),
                m_parent.m_system.CoreTiming().GetClockTicks(), m_spin_ticks);
        }
        // A guest spin-wait hint: give the SMT sibling the core for a moment, as GetCNTPCT does.
        // EDEN_NX2_HINT_PAUSE=0 turns it off.
        [[maybe_unused]] static const bool hint_pause = Nx2EnvOn("EDEN_NX2_HINT_PAUSE");
        if (hint_pause) {
#if defined(_M_X64) || defined(__x86_64__)
            _mm_pause();
            _mm_pause();
#elif defined(__aarch64__)
            asm volatile("yield");
#endif
        }
        return;
    }
    case Dynarmic::A64::Exception::WaitForInterrupt:
    case Dynarmic::A64::Exception::SendEvent:
    case Dynarmic::A64::Exception::SendEventLocal:
        if (Kernel::Nx2ThreadStats::g_enabled) {
            Kernel::Nx2ThreadStats::CountHint(
                Kernel::Nx2ThreadStats::t_run,
                static_cast<size_t>(exception) -
                    static_cast<size_t>(Dynarmic::A64::Exception::WaitForInterrupt),
                m_parent.m_system.CoreTiming().GetClockTicks(), m_spin_ticks);
        }
        LOG_TRACE(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X}, cached = {:08X})", std::size_t(exception), pc, m_memory.Read32(pc), MemoryReadCode(pc).value_or(0));
        return;
    case Dynarmic::A64::Exception::NoExecuteFault:
        LOG_CRITICAL(Core_ARM, "Cannot execute instruction at unmapped address {:#016x}", pc);
        ReturnException(pc, PrefetchAbort);
        return;
    default:
        if (m_debugger_enabled) {
            ReturnException(pc, InstructionBreakpoint);
        } else {
            m_parent.LogBacktrace(m_process);
            LOG_CRITICAL(Core_ARM, "ExceptionRaised(exception = {}, pc = {:08X}, code = {:08X})", static_cast<std::size_t>(exception), pc, m_memory.Read32(pc));
        }
    }
}

void DynarmicCallbacks64::CallSVC(u32 svc) {
    m_parent.m_svc = svc;
    m_parent.m_jit->HaltExecution(SupervisorCall);
}

void DynarmicCallbacks64::AddTicks(u64 ticks) {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    // Divide the number of ticks by the amount of CPU cores. TODO(Subv): This yields only a
    // rough approximation of the amount of executed ticks in the system, it may be thrown off
    // if not all cores are doing a similar amount of work. Instead of doing this, we should
    // device a way so that timing is consistent across all cores without increasing the ticks 4
    // times.
    u64 amortized_ticks = ticks / Core::Hardware::NUM_CPU_CORES;
    // Always execute at least one tick.
    amortized_ticks = std::max<u64>(amortized_ticks, 1);
    m_parent.m_system.CoreTiming().AddTicks(amortized_ticks);
}

u64 DynarmicCallbacks64::GetTicksRemaining() {
    ASSERT(!m_parent.m_uses_wall_clock && "Dynarmic ticking disabled");
    return std::max<s64>(m_parent.m_system.CoreTiming().downcount, 0);
}

// Guest loops that read the counter within ~1.7 us of the previous read pause to give the GPU
// thread on the other SMT sibling time to run. EDEN_NX2_CNTPCT_PAUSE=0 turns the pause off.
static bool CntpctPauseEnabled() {
    static const bool pause_spins = [] {
        const char* value = std::getenv("EDEN_NX2_CNTPCT_PAUSE");
        return value == nullptr || value[0] != '0';
    }();
    return pause_spins;
}

u64 DynarmicCallbacks64::GetCNTPCT() {
    const u64 ticks = m_parent.m_system.CoreTiming().GetClockTicks();
    if (CntpctPauseEnabled() && ticks - m_last_cntpct < m_spin_ticks) {
#if defined(_M_X64) || defined(__x86_64__)
        _mm_pause();
        _mm_pause();
#elif defined(__aarch64__)
        asm volatile("yield");
#endif
    }
    m_last_cntpct = ticks;
    if (Kernel::Nx2ThreadStats::g_enabled) {
        Kernel::Nx2ThreadStats::CountRead(Kernel::Nx2ThreadStats::t_run, ticks, m_spin_ticks);
    }
    return ticks;
}

void DynarmicCallbacks64::BlockCompiled(u64 location) {
    if (m_parent.m_warmup) {
        m_parent.m_warmup->OnCompiled(m_parent.m_core_index, location);
    }
}

bool DynarmicCallbacks64::CheckMemoryAccess(u64 addr, u64 size, Kernel::DebugWatchpointType type) {
    if (!m_check_memory_access) {
        return true;
    }

    if (!m_memory.IsValidVirtualAddressRange(addr, size)) {
        LOG_CRITICAL(Core_ARM, "Stopping execution due to unmapped memory access at {:#x}",
                        addr);
        m_parent.m_jit->HaltExecution(PrefetchAbort);
        return false;
    }

    if (!m_debugger_enabled) {
        return true;
    }

    const auto match{m_parent.MatchingWatchpoint(addr, size, type)};
    if (match) {
        m_parent.m_halted_watchpoint = match;
        m_parent.m_jit->HaltExecution(DataAbort);
        return false;
    }

    return true;
}

void DynarmicCallbacks64::ReturnException(u64 pc, Dynarmic::HaltReason hr) {
    m_parent.GetContext(m_parent.m_breakpoint_context);
    m_parent.m_breakpoint_context.pc = pc;
    m_parent.m_jit->HaltExecution(hr);
}

void ArmDynarmic64::MakeJit(Common::PageTable* page_table, std::size_t address_space_bits) {
    Dynarmic::A64::UserConfig config;

    // Callbacks
    config.callbacks = std::addressof(*m_cb);

    // Memory
    if (page_table) {
        // Dynarmic will not write to the page table, const_cast is safe here
        config.page_table = reinterpret_cast<void**>(
            const_cast<Common::PageTable::PageEntryData*>(page_table->entries.data()));
        config.page_table_address_space_bits = std::uint32_t(address_space_bits);
        config.page_table_pointer_mask = Common::PageTable::ATTRIBUTE_MASK;
        config.page_table_marked_bit = uint8_t(0);
        config.silently_mirror_page_table = false;
        config.absolute_offset_page_table = true;
        config.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        config.only_detect_misalignment_via_page_table_on_page_boundary = true;

        config.fastmem_pointer = page_table->fastmem_arena ?
            std::optional<uintptr_t>{reinterpret_cast<uintptr_t>(page_table->fastmem_arena)} :
            std::nullopt;
        config.fastmem_address_space_bits = std::uint32_t(address_space_bits);
        config.silently_mirror_fastmem = false;

        config.fastmem_exclusive_access = config.fastmem_pointer != std::nullopt;
        config.recompile_on_exclusive_fastmem_failure = true;

        if (reinterpret_cast<u64>(m_system.DeviceMemory().buffer.BackingBasePointer() +
            Kernel::Board::Nintendo::Nx::KSystemControl::Init::GetIntendedMemorySize()) < (1ULL << 39)) {
            // Systems like FreeBSD allocate memory really low by default, and since we pack our page table entries,
            // we have to manually sign extend when our actual pointer is negative.
            config.page_table_sign_extension = std::uint8_t(Common::PageTable::SIGN_BIT);
        }
    }

    // Multi-process state
    config.processor_id = std::uint8_t(m_core_index);
    config.global_monitor = &m_exclusive_monitor.monitor;

    // System registers
    config.tpidrro_el0 = &m_cb->m_tpidrro_el0;
    config.tpidr_el0 = &m_cb->m_tpidr_el0;
    config.dczid_el0 = 4;
    config.ctr_el0 = 0x8444c004;
    // 31.25 MHz for Switch 2 titles (Common::WallClock::SetGuestCNTFRQ, set at boot).
    config.cntfrq_el0 = static_cast<u32>(Common::g_wall_clock.GetGuestCNTFRQ());
    m_cb->m_spin_ticks = config.cntfrq_el0 / 600'000;

    // Unpredictable instructions
    config.define_unpredictable_behaviour = true;

    // Timing
    config.wall_clock_cntpct = m_uses_wall_clock;
    config.enable_cycle_counting = !m_uses_wall_clock;

#if defined(ARCHITECTURE_x86_64)
    if (m_uses_wall_clock && page_table) {
        if (const auto* mode = m_system.CoreTiming().InlineCntpctMode()) {
            config.inline_cntpct_mode = mode;
            config.inline_cntpct_factor = &Common::g_wall_clock.cntpct_rdtsc_factor;
            config.inline_cntpct_last = &m_cb->m_last_cntpct;
            config.inline_cntpct_spin_ticks =
                CntpctPauseEnabled() ? static_cast<u16>(m_cb->m_spin_ticks) : 0;
        }
    }
#endif

    // Code cache size
#if defined(ARCHITECTURE_arm64) || defined(__sun__) || defined(__NetBSD__) || defined(__DragonFly__) || defined(__OpenBSD__)
    config.code_cache_size = std::uint32_t(128_MiB);
#else
    config.code_cache_size = std::uint32_t(512_MiB);
#endif

    // Allow memory fault handling to work
    if (m_system.DebuggerEnabled()) {
        config.check_halt_on_memory_access = true;
    }

    // null_jit
    if (!page_table) {
        // Don't waste too much memory on null_jit
        config.code_cache_size = std::uint32_t(8_MiB);
    }

    switch (Settings::values.cpu_accuracy.GetValue()) {
    // Debug mode
    case Settings::CpuAccuracy::Debugging:
        if (!Settings::values.cpuopt_page_tables) {
            config.page_table = nullptr;
        }
        if (!Settings::values.cpuopt_block_linking) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::BlockLinking;
        }
        if (!Settings::values.cpuopt_return_stack_buffer) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ReturnStackBuffer;
        }
        if (!Settings::values.cpuopt_fast_dispatcher) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::FastDispatch;
        }
        if (!Settings::values.cpuopt_context_elimination) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::GetSetElimination;
        }
        if (!Settings::values.cpuopt_const_prop) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::ConstProp;
        }
        if (!Settings::values.cpuopt_misc_ir) {
            config.optimizations &= ~Dynarmic::OptimizationFlag::MiscIROpt;
        }
        if (!Settings::values.cpuopt_reduce_misalign_checks) {
            config.only_detect_misalignment_via_page_table_on_page_boundary = false;
        }
        if (!Settings::values.cpuopt_fastmem) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_fastmem_exclusives) {
            config.fastmem_exclusive_access = false;
        }
        if (!Settings::values.cpuopt_recompile_exclusives) {
            config.recompile_on_exclusive_fastmem_failure = false;
        }
        if (!Settings::values.cpuopt_ignore_memory_aborts) {
            config.check_halt_on_memory_access = true;
        }
        break;
    // Unsafe optimizations
    case Settings::CpuAccuracy::Unsafe:
        config.unsafe_optimizations = true;
        if (!Settings::values.cpuopt_unsafe_host_mmu) {
            config.fastmem_pointer = std::nullopt;
            config.fastmem_exclusive_access = false;
        }
        if (Settings::values.cpuopt_unsafe_unfuse_fma) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        }
        if (Settings::values.cpuopt_unsafe_reduce_fp_error) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;
        }
        if (Settings::values.cpuopt_unsafe_inaccurate_nan) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
        }
        if (Settings::values.cpuopt_unsafe_fastmem_check) {
            config.fastmem_address_space_bits = 64;
        }
        if (Settings::values.cpuopt_unsafe_ignore_global_monitor) {
            config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }
        break;
    // Safe optimisations
    case Settings::CpuAccuracy::Auto:
        config.unsafe_optimizations = true;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_UnfuseFMA;
        config.fastmem_address_space_bits = 64;
        config.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        break;
    // Paranoia mode for debugging optimizations
    case Settings::CpuAccuracy::Paranoid:
        config.unsafe_optimizations = false;
        config.optimizations = Dynarmic::no_optimizations;
        break;
    case Settings::CpuAccuracy::Accurate:
    default:
        break;
    }
    if (!Settings::IsFastmemEnabled()) {
        config.fastmem_pointer = std::nullopt;
        config.fastmem_exclusive_access = false;
    }
#if defined(ARCHITECTURE_x86_64)
    // x86-64 is TSO: LDAPR/LDAR/LDAXR need no locked RMW (STLR keeps XCHG), and DMB xxLD/xxST
    // order nothing TSO does not already order. Ocarina of Time has ~68k LDAPRB sites (static
    // init guards), each a LOCK XADD that bounced the guard's cache line between the cores.
    // EDEN_NX2_TSO_LOADS=0 turns both off.
    static const bool tso_loads = Nx2EnvOn("EDEN_NX2_TSO_LOADS");
    if (tso_loads && Settings::values.cpu_accuracy.GetValue() != Settings::CpuAccuracy::Paranoid) {
        config.tso_ordered_loads = true;
        config.elide_ld_st_barriers = true;
    }
    // The other #717 JIT options (spill to GPR, scratch copies, address folding, zero-extend
    // elision, no block frame, compact exits, far code, back-edge halts, RSB 32, set-associative
    // dispatch, host flags) are upstream's now (#1531, always on below); ours keeps only these.
    if (Settings::values.cpu_accuracy.GetValue() != Settings::CpuAccuracy::Paranoid) {
        // LSE atomics as host atomics (fastmem exclusives with the global monitor ignored only).
        // EDEN_NX2_JIT_ATOMICS=0 keeps the exclusive load/store emulation.
        static const bool native_atomics = Nx2EnvOn("EDEN_NX2_JIT_ATOMICS");
        config.native_lse_atomics = native_atomics && config.fastmem_exclusive_access &&
            config.HasOptimization(Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor);
    }
#endif
    if ((Kernel::Nx2ThreadStats::g_enabled || VideoCommon::StutterTrace::Enabled()) &&
        m_core_index < g_jit_counters.size()) {
        config.counters = &g_jit_counters[m_core_index];
    }
#if defined(ARCHITECTURE_x86_64)
    // x86-64 host code generation options; Paranoid keeps dynarmic's defaults.
    if (Settings::values.cpu_accuracy.GetValue() != Settings::CpuAccuracy::Paranoid) {
        // The JIT spilled ~9% of its instructions to stack slots in Ocarina of Time's hot code
        // while callee-saved GPRs sat empty: evictions go to a free callee-saved GPR first, and an
        // operand that is overwritten but still needed is copied to a free register instead.
        config.spill_to_free_gpr = true;
        config.scratch_copy_to_free_reg = true;
        // W-register writes and zero-extends of values a 32-bit instruction produced skip the
        // second `mov r32, r32`.
        config.elide_redundant_zext = true;
        // ldr/str [xN, #imm]: the immediate goes into the fastmem addressing mode instead of a
        // separate LEA (and often a register copy).
        config.fold_address_offsets = true;
        // The per-block %rbp frame is three instructions per block that nothing reads.
        config.omit_block_frame = true;
        // Fast dispatch table of 2^16 entries, 4-way set associative: 1 MiB per core instead of
        // the 16 MiB direct-mapped 2^20 table.
        config.fast_dispatch_table_bits = 16;
        config.fast_dispatch_set_associative = true;
        // A 32-entry return stack buffer: returns from deeper call chains skip the dispatcher.
        config.rsb_size = 32;
        // Unlinked exits jump to one shared stub per target: 5/6-byte patch sites instead of
        // 22/23 bytes plus an inline exit stub.
        config.compact_block_exits = true;
        // Fault/abort paths, atomic fallbacks and exit stubs go to a cold region at the end of
        // the code cache, so hot blocks sit densely.
        config.far_code = true;
        // Branches, CSEL and CBZ/TBZ read the host flags left by the instruction before them
        // instead of reloading NZCV from the guest state.
        config.reuse_host_flags = !config.enable_cycle_counting;
        // Halt checks on links to lower PCs and on indirect branches instead of every linked
        // branch (multicore only: dynarmic counts no cycles there).
        config.halt_check_on_back_edges = !config.enable_cycle_counting;
        // BL/BLR as host calls and RET as a host return checked against the guest return
        // address: the CPU's return predictor predicts guest returns instead of one shared
        // indirect jump through the return stack buffer (multicore only, no cycle counter).
        config.host_call_return = !config.enable_cycle_counting;
        // One code cache for all cores of the process: a block is compiled once, not per core
        // (72-74% of the six caches' code was duplicated in Ocarina of Time). 1 GiB of address
        // space, committed as used.
        if (m_shared_code_cache && config.host_call_return && page_table &&
            !config.check_halt_on_memory_access) {
            config.shared_code_cache = m_shared_code_cache;
            config.code_cache_size = std::uint32_t(1_GiB);
        }
    }
#endif
    m_jit.emplace(config);
    if (GuestSampler::Get().Enabled() && m_core_index < Hardware::NUM_CPU_CORES) {
        GuestSampler::Get().Add(&*m_jit);
        m_guest_sampled = true;
    }
}

Dynarmic::HaltReason ArmDynarmic64::RunJit(Kernel::KThread* thread) {
    Dynarmic::HaltReason hr = m_jit->Run();
    while (m_guest_sampled && Dynarmic::Has(hr, GuestSampleHalt)) {
        GuestSampler::Get().Write(m_core_index, thread, *m_jit);
        hr = static_cast<Dynarmic::HaltReason>(static_cast<u32>(hr) &
                                               ~static_cast<u32>(GuestSampleHalt));
        if (static_cast<u32>(hr) != 0) {
            break;
        }
        hr = m_jit->Run();
    }
    return hr;
}

HaltReason ArmDynarmic64::RunThread(Kernel::KThread* thread) {
    m_jit->ClearExclusiveState();
    if (m_core_index >= g_jit_counters.size()) {
        return TranslateHaltReason(RunJit(thread));
    }
    if (!Kernel::Nx2ThreadStats::g_enabled) {
        const Dynarmic::HaltReason hr = RunJit(thread);
        if (VideoCommon::StutterTrace::Enabled()) {
            TraceJit(m_core_index);
        }
        return TranslateHaltReason(hr);
    }
    namespace Stats = Kernel::Nx2ThreadStats;
    auto& timing = m_system.CoreTiming();
    Stats::BeginRun();
    const u64 start = timing.GetClockTicks();
    const Dynarmic::HaltReason hr = RunJit(thread);
    const u64 end = timing.GetClockTicks();
    const Stats::Exit exit = Dynarmic::Has(hr, SupervisorCall) ? Stats::Exit::Svc
                             : Dynarmic::Has(hr, BreakLoop)    ? Stats::Exit::Interrupt
                             : Dynarmic::Has(hr, Dynarmic::HaltReason::CacheInvalidation)
                                 ? Stats::Exit::CacheInvalidation
                                 : Stats::Exit::Other;
    const auto& jit = g_jit_counters[m_core_index];
    Stats::EndRun(thread, m_core_index, start, end, exit, m_svc, jit.block_lookups,
                  jit.blocks_compiled, jit.cache_clears, jit.fastmem_faults, jit.fastmem_recompiles);
    if (VideoCommon::StutterTrace::Enabled()) {
        TraceJit(m_core_index);
    }
    return TranslateHaltReason(hr);
}

HaltReason ArmDynarmic64::StepThread(Kernel::KThread* thread) {
    m_jit->ClearExclusiveState();
    return TranslateHaltReason(m_jit->Step());
}

u32 ArmDynarmic64::GetSvcNumber() const {
    return m_svc;
}

void ArmDynarmic64::GetSvcArguments(std::span<uint64_t, 8> args) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        args[i] = j.GetRegister(i);
}

void ArmDynarmic64::SetSvcArguments(std::span<const uint64_t, 8> args) {
    Dynarmic::A64::Jit& j = *m_jit;
    for (size_t i = 0; i < 8; i++)
        j.SetRegister(i, args[i]);
}

const Kernel::DebugWatchpoint* ArmDynarmic64::HaltedWatchpoint() const {
    return m_halted_watchpoint;
}

void ArmDynarmic64::RewindBreakpointInstruction() {
    this->SetContext(m_breakpoint_context);
}

ArmDynarmic64::ArmDynarmic64(System& system, bool uses_wall_clock, Kernel::KProcess* process, DynarmicExclusiveMonitor& exclusive_monitor, std::size_t core_index, std::shared_ptr<Dynarmic::A64::SharedCodeCache> shared_code_cache)
    : ArmInterface{uses_wall_clock}, m_system{system}, m_exclusive_monitor{exclusive_monitor}
    , m_cb(std::in_place, *this, process)
    , m_core_index{core_index}
    , m_shared_code_cache{std::move(shared_code_cache)}
{
    auto& page_table = process->GetPageTable().GetBasePageTable();
    auto& page_table_impl = page_table.GetImpl();
    MakeJit(&page_table_impl, page_table.GetAddressSpaceWidth());
}

ArmDynarmic64::~ArmDynarmic64() {
    if (m_guest_sampled) {
        GuestSampler::Get().Remove(&*m_jit);
    }
}

void ArmDynarmic64::SetTpidrroEl0(u64 value) {
    m_cb->m_tpidrro_el0 = value;
}

void ArmDynarmic64::GetContext(Kernel::Svc::ThreadContext& ctx) const {
    Dynarmic::A64::Jit const& j = *m_jit;
    auto gpr = j.GetRegisters();
    auto fpr = j.GetVectors();
    // TODO: this is inconvenient
    for (size_t i = 0; i < 29; i++)
        ctx.r[i] = gpr[i];
    ctx.fp = gpr[29];
    ctx.lr = gpr[30];
    ctx.sp = j.GetSP();
    ctx.pc = j.GetPC();
    ctx.pstate = j.GetPstate();
    ctx.v = fpr;
    ctx.fpcr = j.GetFpcr();
    ctx.fpsr = j.GetFpsr();
    ctx.tpidr = m_cb->m_tpidr_el0;
}

void ArmDynarmic64::SetContext(const Kernel::Svc::ThreadContext& ctx) {
    Dynarmic::A64::Jit& j = *m_jit;
    // TODO: this is inconvenient
    std::array<u64, 31> gpr;
    for (size_t i = 0; i < 29; i++)
        gpr[i] = ctx.r[i];
    gpr[29] = ctx.fp;
    gpr[30] = ctx.lr;
    j.SetRegisters(gpr);
    j.SetSP(ctx.sp);
    j.SetPC(ctx.pc);
    j.SetPstate(ctx.pstate);
    j.SetVectors(ctx.v);
    j.SetFpcr(ctx.fpcr);
    j.SetFpsr(ctx.fpsr);
    m_cb->m_tpidr_el0 = ctx.tpidr;
}

void ArmDynarmic64::SignalInterrupt(Kernel::KThread* thread) {
    m_jit->HaltExecution(BreakLoop);
}

void ArmDynarmic64::ClearInstructionCache() {
    g_code_invalidations.fetch_add(1, std::memory_order_release);
    m_jit->ClearCache();
}

bool ArmDynarmic64::SupportsJitWarmup() const {
#ifdef ARCHITECTURE_x86_64
    return true;
#else
    // Only dynarmic's x64 backend implements Jit::Precompile.
    return false;
#endif
}

void ArmDynarmic64::SetJitWarmup(std::shared_ptr<JitWarmup> warmup) {
    m_warmup = std::move(warmup);
}

bool ArmDynarmic64::WarmUp(const std::atomic<u32>& stop) {
    // EDEN_NX2_JIT_WARMUP=record: record the block list, never precompile.
    static const bool record_only = [] {
        const char* const value = std::getenv("EDEN_NX2_JIT_WARMUP");
        return value != nullptr && std::string_view{value} == "record";
    }();
    if (!m_warmup || record_only) {
        return false;
    }
    const bool more = m_warmup->Run(m_core_index, *m_jit, stop);
    // An InvalidateCacheRange from another thread during the slice may have been followed by a
    // precompile that cached the old page again: the next compile reads guest memory afresh.
    m_cb->last_code_addr = u64(-1);
    return more;
}

void ArmDynarmic64::InvalidateCacheRange(u64 addr, std::size_t size) {
    // Drop the cached code page too: blocks recompiled after the invalidation would
    // otherwise still decode the old instructions (e.g. a gdbstub breakpoint written
    // into or removed from that page). This runs on other cores' threads too, so it bumps a
    // generation the owner checks instead of writing the owner's last_code_addr.
    g_code_invalidations.fetch_add(1, std::memory_order_release);
    m_jit->InvalidateCacheRange(addr, size);
}

} // namespace Core
