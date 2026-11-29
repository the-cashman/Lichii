// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2015 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <mutex>
#include <set>
#include <span>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/assert.h"
#include "common/atomic_ops.h"
#include "common/common_types.h"
#include "common/heap_tracker.h"
#include "common/logging.h"
#include "common/page_table.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/swap.h"
#ifdef HAS_HYPERVISOR
#include "core/arm/hypervisor/hv_vm.h"
#endif
#include "core/core.h"
#include "core/core_timing.h"
#include "core/device_memory.h"
#include "core/gpu_dirty_memory_manager.h"
#include "core/hardware_properties.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/nx2_thread_stats.h"
#include "core/memory.h"
#include "video_core/gpu.h"
#include "video_core/gpu_trace/recorder.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/host1x/host1x.h"
#include "video_core/nx2_async_readback.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/rasterizer_download_area.h"

namespace Core::Memory {

u32& UnmappedReadFlag() {
    thread_local u32 flag{};
    return flag;
}

/// EDEN_NX2_TRAP_FASTPATH: write and read traps on GPU-cached pages reuse the host pointer the
/// trapping access already looked up, and a core's writes to the page it collects into skip the
/// device address lookup; a core keeps its last four clean or flushed read areas instead of one.
static bool TrapFastpathEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_TRAP_FASTPATH");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

/// EDEN_NX2_SYS_SLOT: threads that are not guest cores get their own write tracking slot. They
/// used to share guest core 5's (NUM_CPU_CORES - 1), so core 5 took a mutex on every trapped
/// write and its read path could share a scratch buffer with them.
static bool SysSlotEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("EDEN_NX2_SYS_SLOT");
        return value == nullptr || value[0] != '0';
    }();
    return enabled;
}

static inline bool AddressSpaceContains(const Common::PageTable& table, const Common::ProcessAddress addr, const std::size_t size) {
    const Common::ProcessAddress max_addr = 1ULL << table.GetAddressSpaceBits();
    return addr + size >= addr && addr + size <= max_addr;
}

// Implementation class used to keep the specifics of the memory subsystem hidden
// from outside classes. This also allows modification to the internals of the memory
// subsystem without needing to rebuild all files that make use of the memory interface.
struct Memory::Impl {
    explicit Impl(Core::System& system_) : system{system_} {}

    void SetCurrentPageTable(Kernel::KProcess& process,
                             [[maybe_unused]] Kernel::Svc::CreateProcessFlag flags) {
        current_page_table = &process.GetPageTable().GetImpl();

        bool use_fastmem = process.IsApplication() && Settings::IsFastmemEnabled();
#ifdef HAS_HYPERVISOR
        using Flag = Kernel::Svc::CreateProcessFlag;
        if (True(flags & Flag::IsApplication) &&
            Settings::values.cpu_backend.GetValue() == Settings::CpuBackend::Hypervisor) {
            if (True(flags & Flag::Is64Bit) &&
                (flags & Flag::AddressSpaceMask) == Flag::AddressSpace64Bit &&
                !system.IsPoweredOn() && system.IsHypervisorAllowedForLoad() &&
                system.IsMulticore() && !system.DebuggerEnabled() &&
                Settings::values.cpu_clock.GetValue() == Settings::CpuClock::Normal &&
                !Settings::values.sync_core_speed.GetValue()) {
                hv_vm = HvVm::Create(system);
            }
            if (!hv_vm) {
                LOG_WARNING(Core_ARM, "Hypervisor unavailable for this guest or CPU configuration; "
                                      "using Dynarmic");
            }
        }
        use_fastmem = use_fastmem && !hv_vm;
#endif
#ifdef HAS_NCE
        use_fastmem = use_fastmem &&
                      (!system.DeviceMemory().buffer.IsDirectMapped() || process.UsesNativeExecution());
#endif
        if (use_fastmem) {
            current_page_table->fastmem_arena = system.DeviceMemory().buffer.VirtualBasePointer();
        } else {
            current_page_table->fastmem_arena = nullptr;
        }

#ifdef __ANDROID__
        heap_tracker.emplace(system.DeviceMemory().buffer);
        host_buffer = std::addressof(*heap_tracker);
#else
        host_buffer = std::addressof(system.DeviceMemory().buffer);
#endif
#ifdef HAS_NATIVE_PAGE_PROTECTION
#ifdef HAS_HYPERVISOR
        if (hv_vm) {
#else
        if (process.UsesNativeExecution()) {
#endif
            nce_pages = std::make_unique<Common::SparseLargeVector<u32>>(
                u64{1} << (current_page_table->GetAddressSpaceBits() - LICHII_PAGEBITS));
        }
#endif
    }

    void MapMemoryRegion(Common::PageTable& page_table, Common::ProcessAddress base, u64 size,
                         Common::PhysicalAddress target, Common::MemoryPermission perms,
                         bool separate_heap) {
        ASSERT_MSG((size & LICHII_PAGEMASK) == 0, "non-page aligned size: {:016X}", size);
        ASSERT_MSG((base & LICHII_PAGEMASK) == 0, "non-page aligned base: {:016X}", GetInteger(base));
        ASSERT_MSG(target >= DramMemoryMap::Base, "Out of bounds target: {:016X}",
                   GetInteger(target));
#ifdef HAS_NATIVE_PAGE_PROTECTION
        std::unique_lock lock{nce_page_mutex, std::defer_lock};
        if (nce_pages) {
            lock.lock();
            const u64 first = GetInteger(base) >> LICHII_PAGEBITS;
            const u64 count = size >> LICHII_PAGEBITS;
            nce_pages->CommitRegion(first, first + count);
            for (u64 page = first; page < first + count; ++page) {
                nce_pages->GetUnchecked(page) = static_cast<u32>(perms);
            }
        }
#endif
        MapPages(page_table, base / LICHII_PAGESIZE, size / LICHII_PAGESIZE, target,
                 Common::PageType::Memory);

#ifdef HAS_HYPERVISOR
        if (hv_vm) {
            hv_vm->Map(GetInteger(base), GetInteger(target) - DramMemoryMap::Base, size, perms);
            return;
        }
#endif
        if (current_page_table->fastmem_arena) {
            host_buffer->Map(GetInteger(base), GetInteger(target) - DramMemoryMap::Base, size, perms, separate_heap);
        }
    }

    void UnmapRegion(Common::PageTable& page_table, Common::ProcessAddress base, u64 size,
                     bool separate_heap) {
        ASSERT_MSG((size & LICHII_PAGEMASK) == 0, "non-page aligned size: {:016X}", size);
        ASSERT_MSG((base & LICHII_PAGEMASK) == 0, "non-page aligned base: {:016X}", GetInteger(base));
#ifdef HAS_NATIVE_PAGE_PROTECTION
        std::unique_lock lock{nce_page_mutex, std::defer_lock};
        if (nce_pages) {
            lock.lock();
            const u64 first = GetInteger(base) >> LICHII_PAGEBITS;
            nce_pages->ZeroRegion(first, first + (size >> LICHII_PAGEBITS));
        }
#endif
#ifdef HAS_HYPERVISOR
        if (hv_vm) {
            hv_vm->Unmap(GetInteger(base), size);
        }
#endif
        MapPages(page_table, base / LICHII_PAGESIZE, size / LICHII_PAGESIZE, 0,
                 Common::PageType::Unmapped);

        if (current_page_table->fastmem_arena) {
            host_buffer->Unmap(GetInteger(base), size, separate_heap);
        }
    }

    void ProtectRegion(Common::PageTable& page_table, VAddr vaddr, u64 size,
                       Common::MemoryPermission perms) {
        ASSERT_MSG((size & LICHII_PAGEMASK) == 0, "non-page aligned size: {:016X}", size);
        ASSERT_MSG((vaddr & LICHII_PAGEMASK) == 0, "non-page aligned base: {:016X}", vaddr);

        if (!current_page_table->fastmem_arena
#ifdef HAS_HYPERVISOR
            && !hv_vm
#endif
        ) {
            return;
        }

#ifdef HAS_NATIVE_PAGE_PROTECTION
        if (nce_pages) {
            std::scoped_lock lock{nce_page_mutex};
            UpdateNceProtection(vaddr, size, [&](u32 state) {
                return (state & ~NceBaseMask) | static_cast<u32>(perms);
            });
            return;
        }
#endif

        u64 protect_bytes = 0, protect_begin = 0;

        current_page_table->entries.CommitRegion(vaddr >> LICHII_PAGEBITS, (vaddr + size) >> LICHII_PAGEBITS);
        for (u64 addr = vaddr; addr < vaddr + size; addr += LICHII_PAGESIZE) {
            const Common::PageType page_type = current_page_table->entries.GetUnchecked(addr >> LICHII_PAGEBITS).Type();
            switch (page_type) {
            case Common::PageType::RasterizerCachedMemory:
                if (protect_bytes > 0) {
                    host_buffer->Protect(protect_begin, protect_bytes, perms);
                    protect_bytes = 0;
                }
                break;
            default:
                if (protect_bytes == 0)
                    protect_begin = addr;
                protect_bytes += LICHII_PAGESIZE;
            }
        }

        if (protect_bytes > 0) {
            host_buffer->Protect(protect_begin, protect_bytes, perms);
        }
    }

    [[nodiscard]] u8* GetPointerFromRasterizerCachedMemory(u64 vaddr) const {
        if (u64 paddr = current_page_table->entries[vaddr >> LICHII_PAGEBITS].Pointer(true); paddr)
            return reinterpret_cast<u8*>(paddr) + vaddr;
        return {};
    }

    [[nodiscard]] u8* GetPointerFromDebugMemory(u64 vaddr) const {
        if (u64 paddr = current_page_table->entries[vaddr >> LICHII_PAGEBITS].Pointer(true); paddr)
            return reinterpret_cast<u8*>(paddr) + vaddr;
        return {};
    }

    u8 Read8(const Common::ProcessAddress addr) {
        return Read<u8>(addr);
    }

    u16 Read16(const Common::ProcessAddress addr) {
        if ((addr & 1) == 0) {
            return Read<u16_le>(addr);
        } else {
            const u32 a{Read<u8>(addr)};
            const u32 b{Read<u8>(addr + sizeof(u8))};
            return static_cast<u16>((b << 8) | a);
        }
    }

    u32 Read32(const Common::ProcessAddress addr) {
        if ((addr & 3) == 0) {
            return Read<u32_le>(addr);
        } else {
            const u32 a{Read16(addr)};
            const u32 b{Read16(addr + sizeof(u16))};
            return (b << 16) | a;
        }
    }

    bool Read32Acquire(const Common::ProcessAddress addr, u32& value) {
        value = 0;
        if (!current_page_table || (addr & 3) != 0) {
            return false;
        }
        auto* pointer = GetPointerImpl(GetInteger(addr), [] {}, [&] {
            HandleRasterizerDownload(GetInteger(addr), sizeof(u32));
        });
        if (!pointer) {
            return false;
        }
        u32_le actual{};
        static_cast<void>(Common::AtomicCompareAndSwap(reinterpret_cast<u32_le*>(pointer),
                                                     u32_le{0}, u32_le{0}, actual));
        value = actual;
        return true;
    }

    u64 Read64(const Common::ProcessAddress addr) {
        if ((addr & 7) == 0) {
            return Read<u64_le>(addr);
        } else {
            const u32 a{Read32(addr)};
            const u32 b{Read32(addr + sizeof(u32))};
            return (static_cast<u64>(b) << 32) | a;
        }
    }

    void Write8(const Common::ProcessAddress addr, const u8 data) {
        Write<u8>(addr, data);
    }

    void Write16(const Common::ProcessAddress addr, const u16 data) {
        if ((addr & 1) == 0) {
            Write<u16_le>(addr, data);
        } else {
            Write<u8>(addr, static_cast<u8>(data));
            Write<u8>(addr + sizeof(u8), static_cast<u8>(data >> 8));
        }
    }

    void Write32(const Common::ProcessAddress addr, const u32 data) {
        if ((addr & 3) == 0) {
            Write<u32_le>(addr, data);
        } else {
            Write16(addr, static_cast<u16>(data));
            Write16(addr + sizeof(u16), static_cast<u16>(data >> 16));
        }
    }

    void Write64(const Common::ProcessAddress addr, const u64 data) {
        if ((addr & 7) == 0) {
            Write<u64_le>(addr, data);
        } else {
            Write32(addr, static_cast<u32>(data));
            Write32(addr + sizeof(u32), static_cast<u32>(data >> 32));
        }
    }

    bool WriteExclusive8(const Common::ProcessAddress addr, const u8 data, const u8 expected) {
        return WriteExclusive<u8>(addr, data, expected);
    }

    bool WriteExclusive16(const Common::ProcessAddress addr, const u16 data, const u16 expected) {
        return WriteExclusive<u16_le>(addr, data, expected);
    }

    bool WriteExclusive32(const Common::ProcessAddress addr, const u32 data, const u32 expected) {
        return WriteExclusive<u32_le>(addr, data, expected);
    }

    bool WriteExclusive64(const Common::ProcessAddress addr, const u64 data, const u64 expected) {
        return WriteExclusive<u64_le>(addr, data, expected);
    }

    std::string ReadCString(Common::ProcessAddress vaddr, std::size_t max_length) {
        std::string string;
        string.reserve(max_length);
        for (std::size_t i = 0; i < max_length; ++i) {
            const char c = Read<s8>(vaddr);
            if (c == '\0') {
                break;
            }
            string.push_back(c);
            ++vaddr;
        }
        string.shrink_to_fit();
        return string;
    }

    template<typename F1, typename F2, typename F3>
    inline bool WalkBlock(const Common::ProcessAddress addr, const std::size_t size, F1&& on_unmapped, F2&& on_memory, F3&& on_rasterizer) {
        std::size_t offset = 0;
        if (!AddressSpaceContains(*current_page_table, addr, size)) {
            on_unmapped(offset, size, addr);
            return false;
        }
        std::size_t remaining_size = size;
        std::size_t page_index = addr >> LICHII_PAGEBITS;
        std::size_t page_offset = addr & LICHII_PAGEMASK;
        bool user_accessible = true;

        current_page_table->entries.CommitRegion(page_index, page_index + (size >> LICHII_PAGEBITS) + 1);
        while (remaining_size != 0) {
            const std::size_t copy_amount = (std::min)(std::size_t(LICHII_PAGESIZE) - page_offset, remaining_size);
            const auto current_vaddr = u64((page_index << LICHII_PAGEBITS) + page_offset);
            const auto [pointer, type, _] = current_page_table->entries.GetUnchecked(page_index).PointerTypeBlock();
            switch (type) {
            case Common::PageType::Unmapped: {
                user_accessible = false;
                on_unmapped(offset, copy_amount, current_vaddr);
                break;
            }
            case Common::PageType::Memory: {
                u8* mem_ptr = reinterpret_cast<u8*>(pointer + page_offset + (page_index << LICHII_PAGEBITS));
                on_memory(offset, copy_amount, mem_ptr);
                break;
            }
            case Common::PageType::DebugMemory: {
                u8* const mem_ptr = GetPointerFromDebugMemory(current_vaddr);
                on_memory(offset, copy_amount, mem_ptr);
                break;
            }
            case Common::PageType::RasterizerCachedMemory: {
                u8* const host_ptr = GetPointerFromRasterizerCachedMemory(current_vaddr);
                on_rasterizer(current_vaddr, offset, copy_amount, host_ptr);
                break;
            }
            default:
                UNREACHABLE();
            }
            page_index++;
            page_offset = 0;
            offset += copy_amount;
            remaining_size -= copy_amount;
        }
        return user_accessible;
    }

    bool ReadBlockImpl(const Common::ProcessAddress addr, void* buffer, const std::size_t size, bool unsafe) {
        return WalkBlock(addr, size,
        [addr, size, &buffer](const std::size_t offset, const std::size_t copy_amount, const Common::ProcessAddress current_vaddr) {
            LOG_ERROR(HW_Memory, "Unmapped @ {:#016x} (start address = {:#016x}, size = {})", GetInteger(current_vaddr), GetInteger(addr), size);
            std::memset(reinterpret_cast<u8*>(buffer) + offset, 0, copy_amount);
        },
        [&](const std::size_t offset, const std::size_t copy_amount, const u8* const ptr) {
            std::memcpy(reinterpret_cast<u8*>(buffer) + offset, ptr, copy_amount);
        },
        [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t copy_amount, const u8* const ptr) {
            if (!unsafe) {
                HandleRasterizerDownload(GetInteger(current_vaddr), copy_amount);
            }
            std::memcpy(reinterpret_cast<u8*>(buffer) + offset, ptr, copy_amount);
        });
    }

    /// Returns a host pointer to [addr, addr + size) if the whole range is backed by one linear
    /// host range, nullptr otherwise. Every page of such a range stores the same offset; block ids
    /// can't prove it, since equal ids at the ends say nothing about a page remapped in between.
    [[nodiscard]] u8* GetSpan(const VAddr addr, const std::size_t size) const noexcept {
        // An empty span at the exclusive end of the address space has no page-table entry.
        if (!AddressSpaceContains(*current_page_table, addr, size) ||
            addr >= (u64{1} << current_page_table->GetAddressSpaceBits())) {
            return nullptr;
        }
        const u64 first_page = addr >> LICHII_PAGEBITS;
        const u64 last_page = (addr + (size != 0 ? size - 1 : 0)) >> LICHII_PAGEBITS;
        const uintptr_t offset = current_page_table->entries[first_page].Pointer(true);
        for (u64 page = first_page + 1; page <= last_page; ++page) {
            if (current_page_table->entries[page].Pointer(true) != offset) {
                return nullptr;
            }
        }
        return GetPointerSilent(addr);
    }

    bool WriteBlockImpl(const Common::ProcessAddress addr, const void* buffer, const std::size_t size, bool unsafe) {
        return WalkBlock(addr, size,
        [addr, size](const std::size_t offset, const std::size_t copy_amount, const Common::ProcessAddress current_vaddr) {
            LOG_ERROR(HW_Memory, "Unmapped @ {:#016x} (start address = {:#016x}, size = {})", GetInteger(current_vaddr), GetInteger(addr), size);
        },
        [&](const std::size_t offset, const std::size_t copy_amount, u8* const ptr) {
            std::memcpy(ptr, reinterpret_cast<u8 const*>(buffer) + offset, copy_amount);
        },
        [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t copy_amount, u8* const ptr) {
            if (!unsafe) {
                HandleRasterizerWrite(GetInteger(current_vaddr), copy_amount);
            } else {
                // The caches aren't told, but constant buffer data equal to memory must be.
                VideoCommon::Nx2FastDraw::BeginMemoryChange();
            }
            std::memcpy(ptr, reinterpret_cast<u8 const*>(buffer) + offset, copy_amount);
            EndRasterizerWrite();
            VideoCommon::GpuTrace::NoteCpuWrite(ptr, copy_amount);
        });
    }

    bool ZeroBlock(const Common::ProcessAddress addr, const std::size_t size) {
        return WalkBlock(addr, size,
        [addr, size](const std::size_t offset, const std::size_t copy_amount, const Common::ProcessAddress current_vaddr) {
            LOG_ERROR(HW_Memory, "Unmapped @ {:#016x} (start address = {:#016x}, size = {})", GetInteger(current_vaddr), GetInteger(addr), size);
        },
        [=](const std::size_t offset, const std::size_t copy_amount, u8* const ptr) {
            std::memset(ptr, 0, copy_amount);
        },
        [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t copy_amount, u8* const ptr) {
            HandleRasterizerWrite(GetInteger(current_vaddr), copy_amount);
            std::memset(ptr, 0, copy_amount);
            EndRasterizerWrite();
            VideoCommon::GpuTrace::NoteCpuWrite(ptr, copy_amount);
        });
    }

    bool CopyBlock(Common::ProcessAddress dest_addr, Common::ProcessAddress src_addr, const std::size_t size) {
        return WalkBlock(dest_addr, size,
        [&](const std::size_t offset, const std::size_t copy_amount, const Common::ProcessAddress current_vaddr) {
            LOG_ERROR(HW_Memory, "Unmapped @ {:#016x} (start address = {:#016x}, size = {})", GetInteger(current_vaddr), GetInteger(src_addr), size);
            ZeroBlock(dest_addr + offset, copy_amount);
        },
        [&](const std::size_t offset, const std::size_t copy_amount, const u8* const ptr) {
            WriteBlockImpl(dest_addr + offset, ptr, copy_amount, false);
        },
        [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t copy_amount, u8* const ptr) {
            HandleRasterizerDownload(GetInteger(current_vaddr), copy_amount);
            WriteBlockImpl(dest_addr + offset, ptr, copy_amount, false);
        });
    }

    template <typename Callback>
    Result PerformCacheOperation(Common::ProcessAddress dest_addr, std::size_t size, Callback&& cb) {
        bool had_unmapped = false;
        WalkBlock(dest_addr, size,
            [&](const std::size_t offset, const std::size_t copy_amount, const Common::ProcessAddress current_vaddr) {
                LOG_ERROR(HW_Memory, "Unmapped @ {:#018X}", GetInteger(current_vaddr));
                had_unmapped = true;
            },
            [](const std::size_t offset, const std::size_t copy_amount, u8* const host_ptr) {},
            [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t copy_amount, u8* const host_ptr) { cb(current_vaddr, offset, copy_amount); }
        );
        return had_unmapped ? Kernel::ResultInvalidCurrentMemory : ResultSuccess;
    }

    Result InvalidateDataCache(Common::ProcessAddress dest_addr, std::size_t size) {
        auto on_rasterizer = [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t block_size) {
            // dc ivac: Invalidate to point of coherency
            // GPU flush -> CPU invalidate
            HandleRasterizerDownload(GetInteger(current_vaddr), block_size);
        };
        return PerformCacheOperation(dest_addr, size, on_rasterizer);
    }

    Result StoreDataCache(Common::ProcessAddress dest_addr, std::size_t size) {
        auto on_rasterizer = [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t block_size) {
            // dc cvac: Store to point of coherency
            // CPU flush -> GPU invalidate
            HandleRasterizerWrite(GetInteger(current_vaddr), block_size);
            EndRasterizerWrite();
        };
        return PerformCacheOperation(dest_addr, size, on_rasterizer);
    }

    Result FlushDataCache(Common::ProcessAddress dest_addr, std::size_t size) {
        auto on_rasterizer = [&](const Common::ProcessAddress current_vaddr, const std::size_t offset, const std::size_t block_size) {
            // dc civac: Store to point of coherency, and invalidate from cache
            // CPU flush -> GPU invalidate
            HandleRasterizerWrite(GetInteger(current_vaddr), block_size);
            EndRasterizerWrite();
        };
        return PerformCacheOperation(dest_addr, size, on_rasterizer);
    }

    void MarkRegionDebug(u64 vaddr, u64 size, bool debug) {
        if (vaddr == 0 || !AddressSpaceContains(*current_page_table, vaddr, size)) {
            return;
        }

        if (current_page_table->fastmem_arena) {
            const auto perm{debug ? Common::MemoryPermission{}
                                  : Common::MemoryPermission::ReadWrite};
            host_buffer->Protect(vaddr, size, perm);
        }

        // Iterate over a contiguous CPU address space, marking/unmarking the region.
        // The region is at a granularity of CPU pages.

        const u64 num_pages = ((vaddr + size - 1) >> LICHII_PAGEBITS) - (vaddr >> LICHII_PAGEBITS) + 1;

        current_page_table->entries.CommitRegion(vaddr >> LICHII_PAGEBITS, (vaddr >> LICHII_PAGEBITS) + num_pages);
        for (u64 i = 0; i < num_pages; ++i, vaddr += LICHII_PAGESIZE) {
            auto& entry = current_page_table->entries.GetUnchecked(vaddr >> LICHII_PAGEBITS);
            const auto [pointer, type, block] = entry.PointerTypeBlock(true);
            if (debug) {
                // Switch page type to debug if now debug
                switch (type) {
                case Common::PageType::Unmapped:
                    ASSERT(false && "Attempted to mark unmapped pages as debug");
                    break;
                case Common::PageType::RasterizerCachedMemory:
                case Common::PageType::DebugMemory:
                    // Page is already marked.
                    break;
                case Common::PageType::Memory:
                    entry.MarkDebug(pointer, block);
                    break;
                default:
                    UNREACHABLE();
                }
            } else {
                // Switch page type to non-debug if now non-debug
                switch (type) {
                case Common::PageType::Unmapped:
                    ASSERT(false && "Attempted to mark unmapped pages as non-debug");
                    break;
                case Common::PageType::RasterizerCachedMemory:
                case Common::PageType::Memory:
                    // Don't mess with already non-debug or rasterizer memory.
                    break;
                case Common::PageType::DebugMemory: {
                    entry.Store(false, Common::PageType::Memory, block, pointer);
                    break;
                }
                default:
                    UNREACHABLE();
                }
            }
        }
    }

    void RasterizerMarkRegionCached(u64 vaddr, u64 size, bool cached) {
        if (vaddr == 0 || !AddressSpaceContains(*current_page_table, vaddr, size)) {
            return;
        }

#ifdef HAS_NATIVE_PAGE_PROTECTION
        std::unique_lock lock{nce_page_mutex, std::defer_lock};
        if (nce_pages) {
            lock.lock();
            const u64 begin = vaddr & ~LICHII_PAGEMASK;
            const u64 end = Common::AlignUp(vaddr + size, LICHII_PAGESIZE);
            UpdateNceProtection(begin, end - begin, [&](u32 state) {
                if (!cached) {
                    return (state & NceCached) != 0
                               ? (state & ~(NceCached | NceReadReady)) + NceCacheGeneration
                               : state;
                }
                if ((state & NceCached) == 0) {
                    return (state | NceCached) + NceCacheGeneration;
                }
                return state;
            });
        } else
#endif
        if (current_page_table->fastmem_arena) {
            Common::MemoryPermission perm{};
            // EDEN_NX2_NO_REACTIVE=1 drops the read traps on Switch 2 programs. Opt-in: without
            // them a CPU read of GPU-written memory can see stale data.
            static const bool nx2_no_reactive = [] {
                const char* value = std::getenv("EDEN_NX2_NO_REACTIVE");
                return value != nullptr && value[0] == '1';
            }();
            const bool reactive_flushing =
                Settings::ReactiveFlushing() &&
                !(nx2_no_reactive && Settings::CurrentProgramIsSwitch2());
            if (!reactive_flushing || !cached) {
                perm |= Common::MemoryPermission::Read;
            }
            if (!cached) {
                perm |= Common::MemoryPermission::Write;
            }
            host_buffer->Protect(vaddr, size, perm);
            if (cached && perm != Common::MemoryPermission{}) {
                ProtectArmedPages(vaddr, size);
            }
        }

        // Iterate over a contiguous CPU address space, which corresponds to the specified GPU
        // address space, marking the region as un/cached. The region is marked un/cached at a
        // granularity of CPU pages, hence why we iterate on a CPU page basis (note: GPU page size
        // is different). This assumes the specified GPU address region is contiguous as well.

        const u64 num_pages = ((vaddr + size - 1) >> LICHII_PAGEBITS) - (vaddr >> LICHII_PAGEBITS) + 1;
        current_page_table->entries.CommitRegion(vaddr >> LICHII_PAGEBITS, (vaddr >> LICHII_PAGEBITS) + num_pages);
        for (u64 i = 0; i < num_pages; ++i, vaddr += LICHII_PAGESIZE) {
            auto& entry = current_page_table->entries.GetUnchecked(vaddr >> LICHII_PAGEBITS);
            const Common::PageType page_type = entry.Type();
            if (cached) {
                // Switch page type to cached if now cached
                switch (page_type) {
                case Common::PageType::Unmapped:
                    // It is not necessary for a process to have this region mapped into its address
                    // space, for example, a system module need not have a VRAM mapping.
                    break;
                case Common::PageType::DebugMemory:
                case Common::PageType::Memory:
                    entry.MarkRasterizerCached();
                    break;
                case Common::PageType::RasterizerCachedMemory:
                    // There can be more than one GPU region mapped per CPU region, so it's common
                    // that this area is already marked as cached.
                    break;
                default:
                    UNREACHABLE();
                }
            } else {
                // Switch page type to uncached if now uncached
                switch (page_type) {
                case Common::PageType::Unmapped: // NOLINT(bugprone-branch-clone)
                    // It is not necessary for a process to have this region mapped into its address
                    // space, for example, a system module need not have a VRAM mapping.
                    break;
                case Common::PageType::DebugMemory:
                case Common::PageType::Memory:
                    // There can be more than one GPU region mapped per CPU region, so it's common
                    // that this area is already unmarked as cached.
                    break;
                case Common::PageType::RasterizerCachedMemory: {
                    if (auto [ptr, _, block] = entry.PointerTypeBlock(true); ptr == 0) {
                        // It's possible that this function has been called while updating the
                        // pagetable after unmapping a VMA. In that case the underlying VMA will no
                        // longer exist, and we should just leave the pagetable entry blank.
                        entry.Store(false, Common::PageType::Unmapped, block, 0);
                    } else {
                        entry.Store(false, Common::PageType::Memory, block, ptr);
                    }
                    break;
                }
                default:
                    UNREACHABLE();
                }
            }
        }
    }

    /// Read traps replace reactive flushing's blanket read protection of every cached page: only
    /// pages the GPU writes are protected, and each one only until its first read
    /// (EDEN_NX2_READ_TRAPS=0 turns them off). Under NCE every fault is taken as a write, so they
    /// are not used there.
    bool ReadTrapsEnabled() const {
        static const bool disabled = [] {
            const char* value = std::getenv("EDEN_NX2_READ_TRAPS");
            return value != nullptr && value[0] == '0';
        }();
        return !disabled && current_page_table->fastmem_arena &&
               !Settings::ReactiveFlushing() &&
#ifdef HAS_NCE
               !Settings::IsNceEnabled();
#else
               Settings::values.cpu_backend.GetValue() != Settings::CpuBackend::Nce;
#endif
    }

    void RasterizerArmReadTraps(u64 vaddr, u64 size) {
        // Clean cached read areas also need invalidation when reactive flushing is enabled.
        read_trap_generation.fetch_add(1, std::memory_order_release);
#ifdef HAS_NATIVE_PAGE_PROTECTION
        if (nce_pages && vaddr != 0 && size != 0 &&
            AddressSpaceContains(*current_page_table, vaddr, size)) {
            std::scoped_lock lock{nce_page_mutex};
            const u64 begin = vaddr & ~LICHII_PAGEMASK;
            const u64 end = Common::AlignUp(vaddr + size, LICHII_PAGESIZE);
            UpdateNceProtection(begin, end - begin, [](u32 state) {
                if ((state & NceCached) == 0) {
                    return state;
                }
                return (state & ~NceReadReady) + NceCacheGeneration;
            });
            return;
        }
#endif
        if (vaddr == 0 || size == 0 || !AddressSpaceContains(*current_page_table, vaddr, size) ||
            !ReadTrapsEnabled()) {
            return;
        }
        const u64 page_end = ((vaddr + size - 1) >> LICHII_PAGEBITS) + 1;
        std::scoped_lock lk{read_trap_mutex};
        u64 run_begin = 0;
        u64 run_pages = 0;
        const auto protect_run = [&] {
            if (run_pages > 0) {
                // Reads that hit a cached read area must not skip the flush of a new trap.
                read_trap_generation.fetch_add(1, std::memory_order_release);
                host_buffer->Protect(run_begin << LICHII_PAGEBITS, run_pages << LICHII_PAGEBITS,
                                     Common::MemoryPermission{});
                run_pages = 0;
            }
        };
        for (u64 page = vaddr >> LICHII_PAGEBITS; page != page_end; ++page) {
            const bool cached = std::as_const(current_page_table->entries)[page].Type() ==
                                Common::PageType::RasterizerCachedMemory;
            armed_read_trap_count.fetch_add(1, std::memory_order_relaxed);
            if (!cached || !armed_read_traps.insert(page).second) {
                armed_read_trap_count.fetch_sub(1, std::memory_order_relaxed);
                protect_run();
                continue;
            }
            if (run_pages == 0) {
                run_begin = page;
            }
            ++run_pages;
        }
        protect_run();
    }

    bool ReadTrapArmed(u64 vaddr, u64 size) {
        if (armed_read_trap_count.load(std::memory_order_relaxed) == 0) {
            return false;
        }
        std::scoped_lock lk{read_trap_mutex};
        const auto it = armed_read_traps.lower_bound(vaddr >> LICHII_PAGEBITS);
        return it != armed_read_traps.end() && *it <= ((vaddr + size - 1) >> LICHII_PAGEBITS);
    }

    /// Takes read permission away again from armed pages that were just cached again.
    void ProtectArmedPages(u64 vaddr, u64 size) {
        if (armed_read_trap_count.load(std::memory_order_relaxed) == 0) {
            return;
        }
        std::scoped_lock lk{read_trap_mutex};
        const u64 page_end = ((vaddr + size - 1) >> LICHII_PAGEBITS) + 1;
        for (auto it = armed_read_traps.lower_bound(vaddr >> LICHII_PAGEBITS);
             it != armed_read_traps.end() && *it < page_end; ++it) {
            host_buffer->Protect(*it << LICHII_PAGEBITS, LICHII_PAGESIZE, Common::MemoryPermission{});
        }
    }

    /// A slow-path read of a cached page: its trap, if any, has done its job.
    void DisarmReadTraps(u64 vaddr, size_t size) {
        if (armed_read_trap_count.load(std::memory_order_relaxed) == 0) {
            return;
        }
        std::scoped_lock lk{read_trap_mutex};
        const u64 page_end = ((vaddr + size - 1) >> LICHII_PAGEBITS) + 1;
        auto it = armed_read_traps.lower_bound(vaddr >> LICHII_PAGEBITS);
        while (it != armed_read_traps.end() && *it < page_end) {
            // Still cached (this read came through the rasterizer path): writes stay trapped.
            host_buffer->Protect(*it << LICHII_PAGEBITS, LICHII_PAGESIZE,
                                 Common::MemoryPermission::Read);
            it = armed_read_traps.erase(it);
            armed_read_trap_count.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    /**
     * Maps a region of pages as a specific type.
     *
     * @param page_table The page table to use to perform the mapping.
     * @param base       The base address to begin mapping at.
     * @param size       The total size of the range in bytes.
     * @param target     The target address to begin mapping from.
     * @param type       The page type to map the memory as.
     */
    void MapPages(Common::PageTable& page_table, Common::ProcessAddress base_address, u64 size,
                  Common::PhysicalAddress target, Common::PageType type) {
        auto base = GetInteger(base_address);

        LOG_DEBUG(HW_Memory, "Mapping {:016X} onto {:016X}-{:016X}", GetInteger(target),
                  base * LICHII_PAGESIZE, (base + size) * LICHII_PAGESIZE);

        const auto end = base + size;
        ASSERT_MSG(end <= page_table.entries.size(), "out of range mapping at {:016X}", base + page_table.entries.size());

        if (!target) {
            ASSERT_MSG(type != Common::PageType::Memory,
                       "Mapping memory page without a pointer @ {:016x}", base * LICHII_PAGESIZE);

            page_table.entries.ZeroRegion(base, end);
        } else {
            u64 mapping_id = block_count.load(std::memory_order_relaxed);
            constexpr u64 exhausted_count =
                u64{Common::PageTable::PageEntryData::INVALID_BLOCK_ID} + 1;
            while (mapping_id < exhausted_count &&
                   !block_count.compare_exchange_weak(mapping_id, mapping_id + 1,
                                                      std::memory_order_relaxed)) {
            }
            const u16 current_block =
                Common::PageTable::PageEntryData::BlockIdForMapping(mapping_id);

            page_table.entries.CommitRegion(base, end);
            while (base != end) {
                auto host_ptr = reinterpret_cast<u64>(system.DeviceMemory().GetPointer<u8>(target)) - (base << LICHII_PAGEBITS);;
                auto& entry = page_table.entries.GetUnchecked(base);

                entry.Store(false, type, current_block, host_ptr);
                ASSERT_MSG(page_table.entries[base].Pointer(),
                           "memory mapping base yield a nullptr within the table");

                base += 1;
                target += LICHII_PAGESIZE;
            }
        }
    }

    template<typename F, typename G>
    [[nodiscard]] u8* GetPointerImpl(u64 vaddr, F&& on_unmapped, G&& on_rasterizer) const {
        // AARCH64 masks the upper 16 bit of all memory accesses
        vaddr &= 0xffffffffffffULL;
        if (AddressSpaceContains(*current_page_table, vaddr, 1)) [[likely]] {
            // Avoid adding any extra logic to this fast-path block
            const auto raw = current_page_table->entries[vaddr >> LICHII_PAGEBITS].Raw();
            if (auto pointer = Common::PageTable::PageEntryData::ExtractPointer(raw); pointer) [[likely]] {
                return reinterpret_cast<u8*>(pointer + vaddr);
            } else {
                switch (static_cast<Common::PageType>(raw.type)) {
                case Common::PageType::Memory:
                    ASSERT_MSG(false, "Mapped memory page without a pointer @ {:#016x}", vaddr);
                    return nullptr;
                case Common::PageType::DebugMemory:
                    return GetPointerFromDebugMemory(vaddr);
                case Common::PageType::RasterizerCachedMemory: {
                    u8* const host_ptr{GetPointerFromRasterizerCachedMemory(vaddr)};
                    if constexpr (std::is_invocable_v<G&, u8*>) {
                        on_rasterizer(host_ptr);
                    } else {
                        on_rasterizer();
                    }
                    return host_ptr;
                }
                case Common::PageType::Unmapped: [[unlikely]] {
                    on_unmapped();
                    return nullptr;
                }
                default:
                    UNREACHABLE();
                }
                return nullptr;
            }
        } else {
            on_unmapped();
            return nullptr;
        }
    }

    [[nodiscard]] u8* GetPointer(const Common::ProcessAddress vaddr) const {
        return GetPointerImpl(
            GetInteger(vaddr),
            [vaddr]() {
                LOG_ERROR(HW_Memory, "Unmapped GetPointer @ {:#016x}", GetInteger(vaddr));
            },
            []() {});
    }

    [[nodiscard]] u8* GetPointerSilent(const Common::ProcessAddress vaddr) const {
        return GetPointerImpl(
            GetInteger(vaddr), []() {}, []() {});
    }

    /// @brief Reads a particular data type out of memory at the given virtual address.
    /// @param vaddr The virtual address to read the data type from.
    /// @tparam T The data type to read out of memory.
    /// @returns The instance of T read from the specified virtual address.
    template <typename T>
    inline T Read(Common::ProcessAddress vaddr) noexcept requires(std::is_trivially_copyable_v<T>) {
        const u64 addr = GetInteger(vaddr);
        if (auto const ptr = GetPointerImpl(addr, [addr]() {
            // A guest spinning on a bad pointer reads unmapped memory tens of thousands of times
            // a second: keep the first ones and then a sample.
            static std::atomic<u64> unmapped_reads{};
            if (const u64 count = unmapped_reads.fetch_add(1); count < 1000 || count % 100000 == 0) {
                LOG_ERROR(HW_Memory, "Unmapped Read{} @ {:#016x} (#{})", sizeof(T) * 8, addr, count);
            }
            ++UnmappedReadFlag();
        }, [&](u8* host_ptr) {
            if (!ReadTrapsEnabled() || ReadTrapArmed(addr & 0xffffffffffffULL, sizeof(T))) {
                HandleRasterizerDownload(addr, sizeof(T), host_ptr);
            }
        }); ptr) [[likely]] {
            // It may be tempting to rewrite this particular section to use "reinterpret_cast";
            // afterall, it's trivially copyable so surely it can be copied ov- Alignment.
            // Remember, alignment. memcpy() will deal with all the alignment extremely fast.
            T result{};
            std::memcpy(&result, ptr, sizeof(T));
            return result;
        }
        return T{};
    }

    /// @brief Writes a particular data type to memory at the given virtual address.
    /// @param vaddr The virtual address to write the data type to.
    /// @tparam T The data type to write to memory.
    template <typename T>
    inline void Write(Common::ProcessAddress vaddr, const T data) noexcept requires(std::is_trivially_copyable_v<T>) {
        const u64 addr = GetInteger(vaddr);
        bool rasterizer_write = false;
        if (auto const ptr = GetPointerImpl(addr, [addr, data]() {
            // As with unmapped reads, a guest spinning on a bad pointer writes unmapped memory
            // tens of thousands of times a second (#1340's fill loop): keep the first ones and
            // then a sample.
            static std::atomic<u64> unmapped_writes{};
            if (const u64 count = unmapped_writes.fetch_add(1); count < 1000 || count % 100000 == 0) {
                LOG_ERROR(HW_Memory, "Unmapped Write{} @ {:#016x} = {:#016x}", sizeof(T) * 8, addr, u64(data));
            }
        }, [&](u8* host_ptr) {
            HandleRasterizerWrite(addr, sizeof(T), host_ptr);
            rasterizer_write = true;
        }); ptr) [[likely]] {
            std::memcpy(ptr, &data, sizeof(T));
            if (rasterizer_write) [[unlikely]] {
                VideoCommon::GpuTrace::NoteCpuWrite(ptr, sizeof(T));
            }
        }
        if (rasterizer_write) [[unlikely]] {
            EndRasterizerWrite();
        }
    }

    template <typename T>
    bool WriteExclusive(Common::ProcessAddress vaddr, const T data, const T expected) {
        bool rasterizer_write = false;
        u8* const ptr = GetPointerImpl(
            GetInteger(vaddr),
            [vaddr, data]() {
                LOG_ERROR(HW_Memory, "Unmapped WriteExclusive{} @ {:#016x} = {:#016x}",
                          sizeof(T) * 8, GetInteger(vaddr), static_cast<u64>(data));
            },
            [&]() {
                HandleRasterizerWrite(GetInteger(vaddr), sizeof(T));
                rasterizer_write = true;
            });
        SCOPE_EXIT {
            if (rasterizer_write) {
                EndRasterizerWrite();
            }
        };
        if (ptr) {
            const bool stored = Common::AtomicCompareAndSwap(reinterpret_cast<T*>(ptr), data, expected);
            VideoCommon::GpuTrace::NoteCpuWrite(ptr, sizeof(T));
            return stored;
        }
        return true;
    }

    bool WriteExclusive128(Common::ProcessAddress vaddr, const u128 data, const u128 expected) {
        bool rasterizer_write = false;
        u8* const ptr = GetPointerImpl(
            GetInteger(vaddr),
            [vaddr, data]() {
                LOG_ERROR(HW_Memory, "Unmapped WriteExclusive128 @ {:#016x} = {:#016x}{:016X}",
                          GetInteger(vaddr), static_cast<u64>(data[1]), static_cast<u64>(data[0]));
            },
            [&]() {
                HandleRasterizerWrite(GetInteger(vaddr), sizeof(u128));
                rasterizer_write = true;
            });
        SCOPE_EXIT {
            if (rasterizer_write) {
                EndRasterizerWrite();
            }
        };
        if (ptr) {
            const bool stored = Common::AtomicCompareAndSwap(reinterpret_cast<u64*>(ptr), data, expected);
            VideoCommon::GpuTrace::NoteCpuWrite(ptr, sizeof(u128));
            return stored;
        }
        return true;
    }

    /// A rasterizer-cached page whose host pointer is outside the emulated physical memory has no
    /// device address to flush or invalidate (its lookup used to read far out of bounds).
    void ReportForeignPointer(VAddr v_address, const u8* p) const {
        static std::atomic<u32> reported{};
        if (reported.fetch_add(1, std::memory_order_relaxed) >= 16) {
            return;
        }
        const auto raw =
            current_page_table->entries[(v_address & 0xffffffffffffULL) >> LICHII_PAGEBITS].Raw();
        LOG_ERROR(HW_Memory,
                  "Rasterizer access at {:#x}: host pointer {} is outside the emulated physical "
                  "memory at {} (page type {}, block {})",
                  v_address, fmt::ptr(p),
                  fmt::ptr(system.DeviceMemory().buffer.BackingBasePointer()),
                  static_cast<u32>(raw.type), static_cast<u32>(raw.block));
    }

    void HandleRasterizerDownload(VAddr v_address, size_t size, const u8* known_pointer = nullptr) {
        if (!Kernel::Nx2ThreadStats::g_enabled) {
            DownloadFromRasterizer(v_address, size, known_pointer);
            return;
        }
        auto& timing = system.CoreTiming();
        const u64 start = timing.GetClockTicks();
        const u64 reads = VideoCore::AsyncReadback::t_reads;
        DownloadFromRasterizer(v_address, size, known_pointer);
        Kernel::Nx2ThreadStats::CountMemoryRead(Kernel::Nx2ThreadStats::t_run, v_address, size);
        Kernel::Nx2ThreadStats::CountMemory(Kernel::Nx2ThreadStats::t_run,
                                            timing.GetClockTicks() - start,
                                            VideoCore::AsyncReadback::t_reads != reads);
    }

    void DownloadFromRasterizer(VAddr v_address, size_t size, const u8* known_pointer) {
        const bool fast = TrapFastpathEnabled();
        const u8* const p = fast && known_pointer != nullptr
                                ? known_pointer
                                : GetPointerImpl(
                                      v_address, []() {}, []() {});
        if (!gpu_device_memory) [[unlikely]] {
            gpu_device_memory = &system.Host1x().MemoryManager();
        }
        if (!gpu_device_memory->IsPhysicalPointer(p)) [[unlikely]] {
            ReportForeignPointer(v_address, p);
            return;
        }
        const size_t core = system.GetCurrentHostThreadID();
        if (core >= Core::Hardware::NUM_CPU_CORES) {
            // A service thread has no slot in the arrays below, and it does not use a slot of a
            // core. It keeps no area, so it asks on each read.
            if (static std::atomic_flag logged; !logged.test_and_set(std::memory_order_relaxed)) {
                LOG_INFO(HW_Memory, "Read of cached guest memory from a thread that is not a core");
            }
            Common::ScratchBuffer<u32> scratch;
            gpu_device_memory->ApplyOpOnPointer(p, scratch, [&](DAddr address) {
                DisarmReadTraps(v_address, size);
                (void)system.GPU().OnCPURead(address, size);
            });
            return;
        }
        auto& areas = rasterizer_read_areas[core];
        if (const u64 generation = read_trap_generation.load(std::memory_order_acquire);
            read_area_generations[core] != generation) {
            areas = {};
            read_area_generations[core] = generation;
        }
        gpu_device_memory->ApplyOpOnPointer(p, scratch_buffers[core], [&](DAddr address) {
            const DAddr end_address = address + size;
            if (areas.Contains(address, end_address)) [[likely]] {
                return;
            }
            DisarmReadTraps(v_address, size);
            areas.Insert(system.GPU().OnCPURead(address, size), fast);
        });
    }

    /// The write tracking slot of the calling thread, and whether it is shared (sys_core_guard).
    std::pair<size_t, bool> WriteSlot() const {
        constexpr size_t num_cores = Core::Hardware::NUM_CPU_CORES;
        const size_t thread_id = system.GetCurrentHostThreadID();
        if (SysSlotEnabled() && gpu_dirty_managers.size() > num_cores) {
            return {(std::min)(thread_id, num_cores), thread_id >= num_cores};
        }
        // Any other thread goes to the last core's slot.
        const size_t last_core = (std::min)(thread_id, num_cores - 1);
        return {last_core, last_core == num_cores - 1};
    }

    /// Callers store the bytes after this and call EndRasterizerWrite once they landed.
    void HandleRasterizerWrite(VAddr v_address, size_t size, const u8* known_pointer = nullptr) {
        VideoCommon::Nx2FastDraw::BeginMemoryChange();
        if (!Kernel::Nx2ThreadStats::g_enabled) {
            WriteToRasterizer(v_address, size, known_pointer);
            return;
        }
        auto& timing = system.CoreTiming();
        const u64 start = timing.GetClockTicks();
        WriteToRasterizer(v_address, size, known_pointer);
        Kernel::Nx2ThreadStats::CountMemory(Kernel::Nx2ThreadStats::t_run,
                                            timing.GetClockTicks() - start, false);
    }

    void EndRasterizerWrite() {
        VideoCommon::Nx2FastDraw::EndMemoryChange();
    }

    void WriteToRasterizer(VAddr v_address, size_t size, const u8* known_pointer) {
        const bool fast = TrapFastpathEnabled();
        const u8* const p = fast && known_pointer != nullptr
                                ? known_pointer
                                : GetPointerImpl(
                                      v_address, []() {}, []() {});
        const std::pair<size_t, bool> slot = WriteSlot();
        const size_t core = slot.first;
        const bool shared = slot.second;
        if (!gpu_device_memory) [[unlikely]] {
            gpu_device_memory = &system.Host1x().MemoryManager();
        }
        if (!gpu_device_memory->IsPhysicalPointer(p)) [[unlikely]] {
            ReportForeignPointer(v_address, p);
            return;
        }
        if (shared) [[unlikely]] {
            sys_core_guard.lock();
        }
        SCOPE_EXIT {
            if (shared) [[unlikely]] {
                sys_core_guard.unlock();
            }
        };
        const auto on_device_address = [&](DAddr address) {
            auto& current_area = rasterizer_write_areas[core];
            PAddr subaddress = address >> LICHII_PAGEBITS;
            // Performance note:
            // It may not be a good idea to assume accesses are within the same subaddress (i.e same page)
            // It is often the case the games like to access wildly different addresses. Hence why I propose
            // we should let the compiler just do it's thing...
            if (current_area.last_address != subaddress) {
                // Short circuit the need to check for address/size
                auto const do_collection = (address != 0 && size != 0)
                    && system.GPU().OnCPUWrite(address, size);
                if (do_collection) {
                    current_area.last_address = subaddress;
                } else {
                    return;
                }
            }
            gpu_dirty_managers[core].Collect(address, size);
            // A download writing to guest memory here may have looked at the collected writes
            // before this one: its bytes would land over the ones stored after this returns.
            VideoCore::DownloadLanding::Await(address, size);
        };
        if (!fast) {
            gpu_device_memory->ApplyOpOnPointer(p, scratch_buffers[core], on_device_address);
            return;
        }
        // Most trapped writes land on the page the core already collects into: remember the
        // device page of the last host page while the device mappings stay the same.
        auto& translation = write_translations[core];
        const uintptr_t host_address = reinterpret_cast<uintptr_t>(p);
        const uintptr_t host_page = host_address >> LICHII_PAGEBITS;
        const u64 mapping_generation = gpu_device_memory->MappingGeneration();
        if (translation.host_page == host_page && translation.generation == mapping_generation)
            [[likely]] {
            on_device_address((DAddr{translation.device_page} << LICHII_PAGEBITS) |
                              DAddr{host_address & LICHII_PAGEMASK});
            return;
        }
        u32 count = 0;
        DAddr last_address = 0;
        gpu_device_memory->ApplyOpOnPointer(p, scratch_buffers[core], [&](DAddr address) {
            ++count;
            last_address = address;
            on_device_address(address);
        });
        if (count == 1) {
            translation = WriteTranslation{
                .host_page = host_page,
                .device_page = last_address >> LICHII_PAGEBITS,
                .generation = mapping_generation,
            };
        } else {
            translation = WriteTranslation{};
        }
    }

    struct GPUDirtyState {
        PAddr last_address;
    };

    void InvalidateGPUMemory(u8* p, size_t size) {
        // NCE stores the bytes once the trap returns: flagged before they land (pages it
        // untracks are flagged once unwatched).
        VideoCommon::Nx2FastDraw::BeginMemoryChange();
        VideoCommon::Nx2FastDraw::EndMemoryChange();
        const std::pair<size_t, bool> slot = WriteSlot();
        const size_t core = slot.first;
        const bool shared = slot.second;
        if (!gpu_device_memory) [[unlikely]] {
            gpu_device_memory = &system.Host1x().MemoryManager();
        }
        if (shared) [[unlikely]] {
            sys_core_guard.lock();
        }
        SCOPE_EXIT {
            if (shared) [[unlikely]] {
                sys_core_guard.unlock();
            }
        };
        auto& gpu = system.GPU();
        gpu_device_memory->ApplyOpOnPointer(
            p, scratch_buffers[core], [&](DAddr address) { gpu.InvalidateRegion(address, size, true); });
    }

#ifdef HAS_NATIVE_PAGE_PROTECTION
    static constexpr u32 NceBaseMask = 0x7;
    static constexpr u32 NceCached = 1u << 3;
    static constexpr u32 NceReadReady = 1u << 4;
    static constexpr u32 NceCacheGeneration = 1u << 5;

    static Common::MemoryPermission NceHostPermission(u32 state) {
        const auto base = static_cast<Common::MemoryPermission>(state & NceBaseMask);
        if ((state & NceCached) == 0) {
            return base;
        }
        auto mask = Common::MemoryPermission::Execute;
        if ((state & NceReadReady) != 0) {
            mask |= Common::MemoryPermission::Read;
        }
        return base & mask;
    }

    template <typename Update>
    void UpdateNceProtection(u64 address, u64 size, Update update) {
        const u64 first = address >> LICHII_PAGEBITS;
        const u64 end = first + (size >> LICHII_PAGEBITS);
        u64 run_start = first;
        auto run_permission = Common::MemoryPermission{};
        const auto finish_run = [&](u64 page) {
            if (page > run_start) {
#ifdef HAS_HYPERVISOR
                hv_vm->Protect(run_start << LICHII_PAGEBITS,
                               (page - run_start) << LICHII_PAGEBITS, run_permission);
#else
                host_buffer->Protect(run_start << LICHII_PAGEBITS,
                                     (page - run_start) << LICHII_PAGEBITS, run_permission);
#endif
            }
            run_start = page;
        };
        nce_pages->CommitRegion(first, end);
        for (u64 page = first; page < end; ++page) {
            auto& state = nce_pages->GetUnchecked(page);
            const u32 previous = state;
            state = update(state);
            const auto permission = NceHostPermission(state);
            if (permission == NceHostPermission(previous)) {
                finish_run(page);
                run_start = page + 1;
            } else if (permission != run_permission) {
                finish_run(page);
                run_permission = permission;
            }
        }
        finish_run(end);
    }

    std::optional<u64> RecoverNceAccess(u64 fault_address, bool write,
                                        std::optional<u64> prior_trap, bool* guest_unmapped) {
        const u64 address = fault_address & ~LICHII_PAGEMASK;
        const u64 page = address >> LICHII_PAGEBITS;
        const auto access = write ? Common::MemoryPermission::Write : Common::MemoryPermission::Read;
        if (guest_unmapped) {
            *guest_unmapped = false;
        }
        if (!nce_pages || page >= nce_pages->size()) {
            return std::nullopt;
        }
        std::unique_lock lock{nce_page_mutex};
        const auto state = (*nce_pages)[page];
        const auto base = static_cast<Common::MemoryPermission>(state & NceBaseMask);
        const auto [ptr, type, block] = current_page_table->entries[page].PointerTypeBlock(true);
        if (guest_unmapped) {
            *guest_unmapped = ptr == 0;
        }
        const auto trap_key = [](u16 mapping, u32 page_state) {
            return (static_cast<u64>(mapping) << 32) | (page_state / NceCacheGeneration);
        };
        // A refused fault freezes the guest thread, and the guest's ESR looks the same for a page
        // it never mapped and a stage-1 mapping that went missing, so record what the page held.
        const auto refuse = [&](const char* reason) {
            static std::atomic<u64> refusals{};
            if (const u64 count = refusals.fetch_add(1); count < 32 || count % 1000 == 0) {
                LOG_WARNING(HW_Memory,
                            "Native fault refused ({}): address {:#x}, page pointer {:#x}, type "
                            "{}, base permissions {:#x}, cache state {:#x}, host permissions "
                            "{:#x} (#{})",
                            reason, fault_address, ptr, static_cast<int>(type),
                            static_cast<u32>(base), state,
                            static_cast<u32>(NceHostPermission(state)), count);
            }
            return std::nullopt;
        };
        if (ptr == 0 || !True(base & access) ||
            (type != Common::PageType::Memory && type != Common::PageType::RasterizerCachedMemory)) {
            return refuse("the guest does not map the page for this access");
        }
        if (True(NceHostPermission(state) & access)) {
            const u64 trap = trap_key(block, state);
            return state >= NceCacheGeneration && prior_trap != trap ? std::optional{trap}
                                                                    : refuse("stale trap");
        }
        if (type != Common::PageType::RasterizerCachedMemory) {
            return refuse("the host protection does not follow the guest's permission");
        }
        for (u32 attempt = 0;; ++attempt) {
            lock.unlock();
            if (write) {
                InvalidateGPUMemory(reinterpret_cast<u8*>(ptr + address), LICHII_PAGESIZE);
            } else {
                DownloadFromRasterizer(address, LICHII_PAGESIZE);
            }
            lock.lock();
            const auto [current_ptr, current_type, current_block] =
                current_page_table->entries[page].PointerTypeBlock(true);
            if (current_ptr != ptr || current_block != block) {
                return refuse("the page changed under the fault");
            }
            const auto current = (*nce_pages)[page];
            const auto current_base = static_cast<Common::MemoryPermission>(current & NceBaseMask);
            const bool rearmed = current / NceCacheGeneration != state / NceCacheGeneration;
            if (!write) {
                if (current_type == Common::PageType::RasterizerCachedMemory &&
                    True(current_base & access)) {
                    // The download may have been overtaken by a GPU write: retry against the
                    // trap the page carries now rather than trust the bytes that were copied.
                    if (rearmed) {
                        return trap_key(current_block, current);
                    }
                    UpdateNceProtection(address, LICHII_PAGESIZE, [](u32 previous) {
                        return previous | NceReadReady;
                    });
                }
            } else if ((current & NceCached) != 0 && True(current_base & access)) {
                // A cache-marked page is never host-writable, and stage 1 cannot express write
                // without read, so a guest write needs the page back. A page the GPU re-tracked
                // after the invalidation must not be taken: its new buffer would keep the data
                // the store changes.
                if (rearmed) {
                    if (attempt == 3) {
                        return refuse("the GPU kept re-tracking the page");
                    }
                    continue;
                }
                lock.unlock();
                RasterizerMarkRegionCached(address, LICHII_PAGESIZE, false);
                lock.lock();
            }
            const auto resolved = (*nce_pages)[page];
            if (!True(NceHostPermission(resolved) & access)) {
                return refuse("the recovered page still denies the access");
            }
            return trap_key(current_block, resolved);
        }
    }

    std::unique_ptr<Common::SparseLargeVector<u32>> nce_pages;
    std::mutex nce_page_mutex;
#endif
#ifdef HAS_HYPERVISOR
    std::shared_ptr<HvVm> hv_vm;
#endif

    Core::System& system;
    Tegra::MaxwellDeviceMemoryManager* gpu_device_memory{};
    Common::PageTable* current_page_table = nullptr;

    /// Areas where a core's reads of GPU-cached memory were found clean or were flushed, valid
    /// until read_trap_generation moves. EDEN_NX2_TRAP_FASTPATH fills four, otherwise only one.
    struct ReadAreaCache {
        std::array<VideoCore::RasterizerDownloadArea, 4> areas{};
        size_t next{};

        bool Contains(DAddr begin, DAddr end) const {
            for (const auto& area : areas) {
                if (area.start_address <= begin && end <= area.end_address) {
                    return true;
                }
            }
            return false;
        }

        void Insert(const VideoCore::RasterizerDownloadArea& area, bool many) {
            if (!many) {
                areas[0] = area;
                return;
            }
            areas[next] = area;
            next = (next + 1) % areas.size();
        }
    };

    /// A write slot's last host page and its only device page (EDEN_NX2_TRAP_FASTPATH).
    struct WriteTranslation {
        uintptr_t host_page{~uintptr_t{0}};
        DAddr device_page{};
        u64 generation{};
    };

    std::array<ReadAreaCache, Core::Hardware::NUM_CPU_CORES> rasterizer_read_areas{};
    std::array<u64, Core::Hardware::NUM_CPU_CORES> read_area_generations{};
    std::atomic<u64> read_trap_generation{};
    std::set<u64> armed_read_traps;
    std::atomic<size_t> armed_read_trap_count{};
    std::mutex read_trap_mutex;
    // One slot per guest core and one for every other thread (EDEN_NX2_SYS_SLOT).
    std::array<GPUDirtyState, Core::Hardware::NUM_CPU_CORES + 1> rasterizer_write_areas{};
    std::array<WriteTranslation, Core::Hardware::NUM_CPU_CORES + 1> write_translations{};
    std::array<Common::ScratchBuffer<u32>, Core::Hardware::NUM_CPU_CORES + 1> scratch_buffers{};
    std::span<Core::GPUDirtyMemoryManager> gpu_dirty_managers;
    std::mutex sys_core_guard;
#ifdef __ANDROID__
    std::optional<Common::HeapTracker> heap_tracker;
    Common::HeapTracker* host_buffer{};
#else
    Common::HostMemory* host_buffer{};
#endif
    std::atomic<u64> block_count = 0;
};

Memory::Memory(Core::System& system_) : system{system_} {
    Reset();
}

Memory::~Memory() = default;

void Memory::Reset() {
    impl = std::make_unique<Impl>(system);
}

void Memory::SetCurrentPageTable(Kernel::KProcess& process, Kernel::Svc::CreateProcessFlag flags) {
    impl->SetCurrentPageTable(process, flags);
}

#ifdef HAS_HYPERVISOR
std::shared_ptr<HvVm> Memory::GetHypervisor() const {
    return impl->hv_vm;
}

void Memory::ReleaseHypervisor() {
    std::scoped_lock lock{impl->nce_page_mutex};
    impl->nce_pages.reset();
    impl->hv_vm.reset();
}
#endif

void Memory::MapMemoryRegion(Common::PageTable& page_table, Common::ProcessAddress base, u64 size,
                             Common::PhysicalAddress target, Common::MemoryPermission perms,
                             bool separate_heap) {
    impl->MapMemoryRegion(page_table, base, size, target, perms, separate_heap);
}

void Memory::UnmapRegion(Common::PageTable& page_table, Common::ProcessAddress base, u64 size,
                         bool separate_heap) {
    impl->UnmapRegion(page_table, base, size, separate_heap);
}

void Memory::ProtectRegion(Common::PageTable& page_table, Common::ProcessAddress vaddr, u64 size,
                           Common::MemoryPermission perms) {
    impl->ProtectRegion(page_table, GetInteger(vaddr), size, perms);
}

bool Memory::IsValidVirtualAddress(const Common::ProcessAddress vaddr) const {
    const auto& page_table = *impl->current_page_table;
    const size_t page = vaddr >> LICHII_PAGEBITS;
    if (page >= page_table.entries.size()) {
        return false;
    }
    const auto [pointer, type, _] = page_table.entries[page].PointerTypeBlock();
    return pointer != 0 || type == Common::PageType::RasterizerCachedMemory ||
           type == Common::PageType::DebugMemory;
}

bool Memory::IsValidVirtualAddressRange(Common::ProcessAddress base, u64 size) const {
    Common::ProcessAddress end = base + size;
    if (end < base) {
        return false;
    }
    Common::ProcessAddress page = Common::AlignDown(GetInteger(base), LICHII_PAGESIZE);

    for (; page < end; page += LICHII_PAGESIZE) {
        if (!IsValidVirtualAddress(page)) {
            return false;
        }
    }

    return true;
}

u8* Memory::GetPointer(Common::ProcessAddress vaddr) {
    return impl->GetPointer(vaddr);
}

u8* Memory::GetPointerSilent(Common::ProcessAddress vaddr) {
    return impl->GetPointerSilent(vaddr);
}

const u8* Memory::GetPointer(Common::ProcessAddress vaddr) const {
    return impl->GetPointer(vaddr);
}

u8 Memory::Read8(const Common::ProcessAddress addr) {
    return impl->Read8(addr);
}

u16 Memory::Read16(const Common::ProcessAddress addr) {
    return impl->Read16(addr);
}

u32 Memory::Read32(const Common::ProcessAddress addr) {
    return impl->Read32(addr);
}

bool Memory::Read32Acquire(const Common::ProcessAddress addr, u32& value) {
    return impl->Read32Acquire(addr, value);
}

u64 Memory::Read64(const Common::ProcessAddress addr) {
    return impl->Read64(addr);
}

void Memory::Write8(Common::ProcessAddress addr, u8 data) {
    impl->Write8(addr, data);
}

void Memory::Write16(Common::ProcessAddress addr, u16 data) {
    impl->Write16(addr, data);
}

void Memory::Write32(Common::ProcessAddress addr, u32 data) {
    impl->Write32(addr, data);
}

void Memory::Write64(Common::ProcessAddress addr, u64 data) {
    impl->Write64(addr, data);
}

bool Memory::WriteExclusive8(Common::ProcessAddress addr, u8 data, u8 expected) {
    return impl->WriteExclusive8(addr, data, expected);
}

bool Memory::WriteExclusive16(Common::ProcessAddress addr, u16 data, u16 expected) {
    return impl->WriteExclusive16(addr, data, expected);
}

bool Memory::WriteExclusive32(Common::ProcessAddress addr, u32 data, u32 expected) {
    return impl->WriteExclusive32(addr, data, expected);
}

bool Memory::WriteExclusive64(Common::ProcessAddress addr, u64 data, u64 expected) {
    return impl->WriteExclusive64(addr, data, expected);
}

bool Memory::WriteExclusive128(Common::ProcessAddress addr, u128 data, u128 expected) {
    return impl->WriteExclusive128(addr, data, expected);
}

std::string Memory::ReadCString(Common::ProcessAddress vaddr, std::size_t max_length) {
    return impl->ReadCString(vaddr, max_length);
}

bool Memory::ReadBlock(const Common::ProcessAddress src_addr, void* dest_buffer,
                       const std::size_t size) {
    return impl->ReadBlockImpl(src_addr, dest_buffer, size, false);
}

bool Memory::ReadBlockUnsafe(const Common::ProcessAddress src_addr, void* dest_buffer,
                             const std::size_t size) {
    return impl->ReadBlockImpl(src_addr, dest_buffer, size, true);
}

const u8* Memory::GetSpan(const VAddr src_addr, const std::size_t size) const {
    return impl->GetSpan(src_addr, size);
}

u8* Memory::GetSpan(const VAddr src_addr, const std::size_t size) {
    return impl->GetSpan(src_addr, size);
}

bool Memory::WriteBlock(const Common::ProcessAddress dest_addr, const void* src_buffer,
                        const std::size_t size) {
    return impl->WriteBlockImpl(dest_addr, src_buffer, size, false);
}

bool Memory::WriteBlockUnsafe(const Common::ProcessAddress dest_addr, const void* src_buffer,
                              const std::size_t size) {
    return impl->WriteBlockImpl(dest_addr, src_buffer, size, true);
}

bool Memory::CopyBlock(Common::ProcessAddress dest_addr, Common::ProcessAddress src_addr,
                       const std::size_t size) {
    return impl->CopyBlock(dest_addr, src_addr, size);
}

bool Memory::ZeroBlock(Common::ProcessAddress dest_addr, const std::size_t size) {
    return impl->ZeroBlock(dest_addr, size);
}

void Memory::SetGPUDirtyManagers(std::span<Core::GPUDirtyMemoryManager> managers) {
    impl->gpu_dirty_managers = managers;
}

Result Memory::InvalidateDataCache(Common::ProcessAddress dest_addr, const std::size_t size) {
    return impl->InvalidateDataCache(dest_addr, size);
}

Result Memory::StoreDataCache(Common::ProcessAddress dest_addr, const std::size_t size) {
    return impl->StoreDataCache(dest_addr, size);
}

Result Memory::FlushDataCache(Common::ProcessAddress dest_addr, const std::size_t size) {
    return impl->FlushDataCache(dest_addr, size);
}

void Memory::RasterizerMarkRegionCached(Common::ProcessAddress vaddr, u64 size, bool cached) {
    impl->RasterizerMarkRegionCached(GetInteger(vaddr), size, cached);
}

void Memory::RasterizerArmReadTraps(Common::ProcessAddress vaddr, u64 size) {
    impl->RasterizerArmReadTraps(GetInteger(vaddr), size);
}

void Memory::MarkRegionDebug(Common::ProcessAddress vaddr, u64 size, bool debug) {
    impl->MarkRegionDebug(GetInteger(vaddr), size, debug);
}

bool Memory::InvalidateNCE(Common::ProcessAddress vaddr, size_t size) {
    [[maybe_unused]] bool mapped = true;
    [[maybe_unused]] bool rasterizer = false;

    u8* const ptr = impl->GetPointerImpl(
        GetInteger(vaddr),
        [&] {
            LOG_ERROR(HW_Memory, "Unmapped InvalidateNCE for {} bytes @ {:#x}", size,
                      GetInteger(vaddr));
            mapped = false;
        },
        [&] { rasterizer = true; });
    if (rasterizer) {
        impl->InvalidateGPUMemory(ptr, size);
    }

#ifdef __ANDROID__
    if (!rasterizer && mapped) {
        impl->host_buffer->DeferredMapSeparateHeap(GetInteger(vaddr));
    }
#endif

    return mapped && ptr != nullptr;
}

#ifdef HAS_NATIVE_PAGE_PROTECTION
std::optional<u64> Memory::RecoverNceAccess(u64 fault_address, bool write,
                                           std::optional<u64> prior_trap, bool* guest_unmapped) {
    return impl->RecoverNceAccess(fault_address, write, prior_trap, guest_unmapped);
}
#endif

bool Memory::InvalidateSeparateHeap(void* fault_address) {
#ifdef __ANDROID__
    return impl->host_buffer->DeferredMapSeparateHeap(static_cast<u8*>(fault_address));
#else
    return false;
#endif
}

} // namespace Core::Memory
