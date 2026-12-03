// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/common_funcs.h"
#include "common/game_presets.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/npln_patch_catalog.h"
#include "core/internal_network/local_redirect.h"
#include "common/npln_patch_manifest.h"
#include "common/lz4_compression.h"
#include "common/random.h"
#include "common/zbic_compression.h"
#include "common/settings.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/arm/dynarmic/window_trace.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/program_metadata.h"
#include "core/hle/kernel/code_set.h"
#include "core/hle/kernel/k_memory_manager.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#ifdef LICHII_ENABLE_VTX_HLE
#include "core/hle/nvn/bridge.h"
#include "core/hle/nvn/hle_call.h"
#include "core/hle/nvn/hle_running.h"
#endif
#include "core/loader/fps_target.h"
#include "core/loader/nso.h"
#include "core/memory.h"

#ifdef HAS_NCE
#include "core/arm/nce/patcher.h"
#endif

namespace Loader {
namespace {
struct MODHeader {
    u32_le magic;
    u32_le dynamic_offset;
    u32_le bss_start_offset;
    u32_le bss_end_offset;
    u32_le eh_frame_hdr_start_offset;
    u32_le eh_frame_hdr_end_offset;
    u32_le module_offset; // Offset to runtime-generated module object. typically equal to .bss base
};
static_assert(sizeof(MODHeader) == 0x1c, "MODHeader has incorrect size.");

constexpr u32 PageAlignSize(u32 size) {
    return static_cast<u32>((size + Core::Memory::LICHII_PAGEMASK) & ~Core::Memory::LICHII_PAGEMASK);
}
} // Anonymous namespace

bool NSOHeader::IsSegmentCompressed(size_t segment_num) const {
    ASSERT_MSG(segment_num < 3, "Invalid segment {}", segment_num);
    return ((flags >> segment_num) & 1) != 0;
}

AppLoader_NSO::AppLoader_NSO(FileSys::VirtualFile file_) : AppLoader(std::move(file_)) {}

FileType AppLoader_NSO::IdentifyType(const FileSys::VirtualFile& in_file) {
    u32 magic = 0;
    if (in_file->ReadObject(&magic) != sizeof(magic)) {
        return FileType::Error;
    }

    if (Common::MakeMagic('N', 'S', 'O', '0') != magic) {
        return FileType::Error;
    }

    return FileType::NSO;
}

std::optional<VAddr> AppLoader_NSO::LoadModule(
    Kernel::KProcess& process, Core::System& system, const FileSys::VfsFile& nso_file,
    VAddr load_base, bool should_pass_arguments, bool load_into_process,
    std::optional<FileSys::PatchManager> pm, std::vector<Core::NCE::Patcher>* patches,
    s32 patch_index, std::string_view module) {
    if (nso_file.GetSize() < sizeof(NSOHeader))
        return std::nullopt;
    NSOHeader nso_header{};
    if (sizeof(NSOHeader) != nso_file.ReadObject(&nso_header))
        return std::nullopt;
    if (nso_header.magic != Common::MakeMagic('N', 'S', 'O', '0'))
        return std::nullopt;
    if (nso_header.segments.empty())
        return std::nullopt;

    // Allocate some space at the beginning if we are patching in PreText mode.
    const size_t module_start = [&]() -> size_t {
#ifdef HAS_NCE
        if (patches && load_into_process) {
            auto* patch = &patches->operator[](patch_index);
            if (patch->GetPatchMode() == Core::NCE::PatchMode::PreText) {
                return patch->GetSectionSize();
            } else if (patch->GetPatchMode() == Core::NCE::PatchMode::Split) {
                return patch->GetPreSectionSize();
            }
        }
#endif
        return 0;
    }();

    // Each segment is read from the file at the offset and size its header gives, and must lie
    // inside the file; a raw one is copied from those bytes, and an LZ4 one must decompress to
    // exactly its size, which LZ4 cannot make larger than 255 times the bytes it reads. All of it
    // is checked from the header, in 64-bit arithmetic, before anything is allocated: the loader
    // used to allocate the image and buffers for the largest segment and stored size first, so a
    // damaged or crafted .nso could make it allocate gigabytes before finding the file too short.
    // The image ends where the furthest segment ends. The header gives the segments in order, but
    // it comes from the file: sizing the image by the last one let an earlier segment be copied
    // past its end.
    constexpr u64 MaxLz4Expansion = 255;
    const u64 file_size = nso_file.GetSize();
    u64 segments_end = 0;
    for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
        const auto& segment = nso_header.segments[i];
        const u64 stored = nso_header.segments_compressed_size[i];
        // A segment with no stored bytes reads nothing, wherever its offset points.
        if (stored != 0 && u64{segment.offset} + stored > file_size) {
            LOG_ERROR(Loader, "{}: segment {} is past the end of the file", nso_file.GetName(),
                      i);
            return std::nullopt;
        }
        segments_end = std::max<u64>(segments_end, u64{segment.location} + segment.size);
        const bool compressed = nso_header.IsSegmentCompressed(i);
        // The console's loader refuses a segment, or a compressed one's stored bytes, larger than
        // INT32_MAX (Atmosphere's ldr, LoadAutoLoadModuleSegment); this does the same, a deliberate
        // tightening: a raw segment that large, or a ZBIC one with a small stream, used to load.
        // An LZ4 one never could: its decompressor counts in int.
        constexpr u64 MaxSegmentSize = std::numeric_limits<s32>::max();
        if (segment.size > MaxSegmentSize || (compressed && stored > MaxSegmentSize)) {
            LOG_ERROR(Loader, "{}: segment {} is larger than the console loads",
                      nso_file.GetName(), i);
            return std::nullopt;
        }
        if (!compressed) {
            // A stored segment is copied from the bytes read for it.
            if (segment.size > stored) {
                LOG_ERROR(Loader, "{}: stored segment {} is larger than its data",
                          nso_file.GetName(), i);
                return std::nullopt;
            }
        } else if (!nso_header.IsZBICCompressed() && segment.size > stored * MaxLz4Expansion) {
            LOG_ERROR(Loader, "{}: segment {} is larger than its compressed data can hold",
                      nso_file.GetName(), i);
            return std::nullopt;
        }
    }
    // One copy, taken once: the setting can be assigned from the UI thread while this runs, and
    // the block is sized from the same bytes it is filled with.
    const std::string arg_data = Settings::values.program_args.GetValue();
    // Sized as the console's loader sizes it, which also refuses longer arguments: the block,
    // its header included, then always holds them, and libnx has the room it needs after them
    // to split them into argv. Longer arguments are left out rather than cut, which could fall
    // inside one and change what the program gets: it starts with an empty argv. The setting
    // applies to every title, so refusing to load would make each one fail.
    const bool arguments_fit = arg_data.size() < NSO_ARGUMENT_BUFFER_SIZE;
    if (should_pass_arguments && !arguments_fit) {
        LOG_ERROR(Loader,
                  "{}: starting without its program arguments: they are {:#x} bytes, the console "
                  "accepts less than {:#x}",
                  nso_file.GetName(), arg_data.size(), NSO_ARGUMENT_BUFFER_SIZE);
    }
    const bool pass_arguments = should_pass_arguments && !arg_data.empty() && arguments_fit;
    const u32 argument_block_size =
        pass_arguments
            ? static_cast<u32>(Common::AlignUp(2 * sizeof(u32) + 2 * arg_data.size() +
                                                   NSO_ARGUMENT_BUFFER_SIZE,
                                               Core::Memory::LICHII_PAGESIZE))
            : 0;
    // A Split or PostData patch appends its section after the image when it is copied in, and
    // the image size is narrowed to u32 after that: count the section too.
    const size_t post_patch_size = [&]() -> size_t {
#ifdef HAS_NCE
        if (patches && load_into_process) {
            auto* patch = &patches->operator[](patch_index);
            if (patch->GetPatchMode() == Core::NCE::PatchMode::Split ||
                patch->GetPatchMode() == Core::NCE::PatchMode::PostData) {
                return patch->GetSectionSize();
            }
        }
#endif
        return 0;
    }();
    // The whole image, the argument block and .bss included, is sized and aligned in u32 below:
    // check its extent in 64 bits before allocating, so a segment near the top of the address
    // space can neither wrap that arithmetic nor ask for gigabytes.
    const u64 aligned_extent =
        (u64{module_start} + segments_end + argument_block_size +
         nso_header.segments[2].bss_size + Core::Memory::LICHII_PAGEMASK) &
        ~u64{Core::Memory::LICHII_PAGEMASK};
    const u64 image_extent = aligned_extent + post_patch_size;
    if (image_extent > std::numeric_limits<u32>::max()) {
        LOG_ERROR(Loader, "{}: segments end at {:#x}, past a 32-bit image", nso_file.GetName(),
                  image_extent);
        return std::nullopt;
    }
    // Nor more than the memory of the largest pool a process can be created in: the metadata,
    // which picks the pool, is applied once every module's size is known. Every caller loads
    // modules into a kernel it has initialized.
    u64 largest_pool = 0;
    for (const auto pool :
         {Kernel::KMemoryManager::Pool::Application, Kernel::KMemoryManager::Pool::Applet,
          Kernel::KMemoryManager::Pool::System, Kernel::KMemoryManager::Pool::SystemNonSecure}) {
        largest_pool = std::max<u64>(largest_pool, system.Kernel().MemoryManager().GetSize(pool));
    }
    if (image_extent > largest_pool) {
        LOG_ERROR(Loader, "{}: needs a {:#x} byte image, which no process can hold",
                  nso_file.GetName(), image_extent);
        return std::nullopt;
    }
    // The console's loader refuses an NSO whose segments are not laid out as a linker lays out a
    // module (Atmosphere's ldr, CheckAutoLoad): each one starts on a page, .text at 0, and .text,
    // .rodata and .data come in that order without overlapping. Gaps between them are allowed
    // and stay zero. This does the same, a deliberate tightening: such a layout used to load, and
    // a crafted one could place a segment far out and make the image as large as the checks above
    // allow.
    const auto& text_segment = nso_header.segments[0];
    const auto& rodata_segment = nso_header.segments[1];
    const auto& data_segment = nso_header.segments[2];
    const bool page_aligned = std::all_of(
        nso_header.segments.begin(), nso_header.segments.end(), [](const NSOSegmentHeader& s) {
            return (s.location & Core::Memory::LICHII_PAGEMASK) == 0;
        });
    if (!page_aligned || text_segment.location != 0 ||
        u64{text_segment.location} + text_segment.size > rodata_segment.location ||
        u64{rodata_segment.location} + rodata_segment.size > data_segment.location) {
        LOG_ERROR(Loader, "{}: segments are not laid out as the console loads them",
                  nso_file.GetName());
        return std::nullopt;
    }
    Kernel::CodeSet codeset;
    // The image grows in place below, the argument block, .bss and a patch section appended, up
    // to the extent checked above: reserved now, as growing a vector past its capacity doubles
    // it, and an image near the largest pool asked for twice that.
    codeset.memory.reserve(static_cast<size_t>(image_extent));
    codeset.memory.resize(module_start + segments_end);
    // Each segment is read inside this loop, from extents the header checks found inside the
    // file: a raw one straight into the image, a compressed one's stored bytes into one buffer,
    // left uninitialized, as large as the largest of them, which the file bounds. A ZBIC segment
    // may decompress to fewer bytes than its size, the rest left zero, as the loader always took,
    // so its size is bounded only by the image.
    u64 largest_stored = 0;
    for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
        if (nso_header.IsSegmentCompressed(i)) {
            largest_stored = std::max<u64>(largest_stored, nso_header.segments_compressed_size[i]);
        }
    }
    const auto stored_buffer =
        std::make_unique_for_overwrite<u8[]>(static_cast<size_t>(largest_stored));
    for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
        const auto& segment = nso_header.segments[i];
        const std::span<u8> target{codeset.memory.data() + module_start + segment.location,
                                   segment.size};
        // Only a compressed segment's stored bytes go through the buffer.
        const std::span<u8> stored{stored_buffer.get(), nso_header.IsSegmentCompressed(i)
                                                            ? nso_header.segments_compressed_size[i]
                                                            : 0};
        const auto read = [&](std::span<u8> into) {
            // An empty one has nothing to read.
            if (!into.empty() &&
                nso_file.Read(into.data(), into.size(), segment.offset) != into.size()) {
                LOG_ERROR(Loader, "{}: short read of segment {}", nso_file.GetName(), i);
                return false;
            }
            return true;
        };
        if (!nso_header.IsSegmentCompressed(i)) {
            if (!read(target)) {
                return std::nullopt;
            }
        } else if (nso_header.IsZBICCompressed()) {
            if (!read(stored)) {
                return std::nullopt;
            }
            const int r = Common::Compression::DecompressDataZBIC(target, stored);
            // A failed segment would boot a corrupt image that hangs without presenting; refuse
            // to load instead.
            if (r <= 0) {
                LOG_ERROR(Loader, "{}: segment {} failed ZBIC decompression", nso_file.GetName(),
                          i);
                return std::nullopt;
            }
            if (static_cast<u32>(r) != segment.size) {
                LOG_WARNING(Loader, "{}: segment {} decompressed to {:#x} of {:#x} bytes",
                            nso_file.GetName(), i, r, segment.size);
                std::fill(target.begin() + r, target.end(), u8{0});
            }
        } else {
            if (!read(stored)) {
                return std::nullopt;
            }
            // An image with nothing in it (every segment empty, no arguments, no .bss) has no
            // storage, so an empty segment's target is null there, and lz4 does arithmetic on its
            // destination even when it writes nothing: give it a byte it never writes. The empty
            // segment's rule is lz4's, as before.
            u8 nowhere;
            const int r = Common::Compression::DecompressDataLZ4(
                target.empty() ? &nowhere : target.data(), target.size(), stored.data(),
                stored.size());
            // As for ZBIC: a segment that does not decompress to its size would boot corrupt.
            if (r != static_cast<int>(segment.size)) {
                LOG_ERROR(Loader, "{}: segment {} decompressed to {} of {:#x} bytes",
                          nso_file.GetName(), i, r, segment.size);
                return std::nullopt;
            }
        }
        codeset.segments[i].addr = module_start + segment.location;
        codeset.segments[i].offset = module_start + segment.location;
        codeset.segments[i].size = segment.size;
    }

    if (pass_arguments) {
        codeset.DataSegment().size += argument_block_size;
        NSOArgumentHeader args_header{argument_block_size, static_cast<u32_le>(arg_data.size()), {}};
        const auto end_offset = codeset.memory.size();
        codeset.memory.resize(u32(codeset.memory.size()) + argument_block_size);
        std::memcpy(codeset.memory.data() + end_offset, &args_header, sizeof(NSOArgumentHeader));
        std::memcpy(codeset.memory.data() + end_offset + sizeof(NSOArgumentHeader), arg_data.data(), arg_data.size());
    }

    codeset.DataSegment().size += nso_header.segments[2].bss_size;
    u32 image_size = PageAlignSize(u32(codeset.memory.size()) + nso_header.segments[2].bss_size);
    codeset.memory.resize(image_size);

    for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
        codeset.segments[i].size = PageAlignSize(codeset.segments[i].size);
    }

    // Apply patches if necessary
    const auto name = nso_file.GetName();
    bool frame_rate_unlocked = false;
    if (pm && (pm->HasNSOPatch(nso_header.build_id, name) || Settings::values.dump_nso)) {
        std::span<u8> patchable_section(codeset.memory.data() + module_start, codeset.memory.size() - module_start);
        std::vector<u8> pi_header(sizeof(NSOHeader) + patchable_section.size());
        std::memcpy(pi_header.data(), &nso_header, sizeof(NSOHeader));
        std::memcpy(pi_header.data() + sizeof(NSOHeader), patchable_section.data(),
                    patchable_section.size());

        pi_header = pm->PatchNSO(pi_header, name, &frame_rate_unlocked);

        std::copy(pi_header.begin() + sizeof(NSOHeader), pi_header.end(), patchable_section.data());
    }

    // The signed Nextendo patch fixed for this launch, applied after mods as citron-nextendo does.
    static_assert(sizeof(NSOHeader) == Common::NplnPatchCatalog::NsoHeaderSize);
    if (pm && !Network::LocalRedirect::Isolated()) {
        const auto build_id = Common::HexToString(nso_header.build_id);
        if (const auto applied = Common::NplnPatchCatalog::Apply(
                pm->GetTitleID(), build_id, name,
                std::span(codeset.memory).subspan(module_start))) {
            LOG_INFO(Loader, "Nextendo: NPLN patch {} v{} applied to {} build {}", applied->id,
                     applied->version, name, build_id);
        }
    }

    // Mario Kart World selects a 1- or 2-vblank frame mode in its main loop. Force its native
    // 30 FPS mode, or let it choose dynamically. In dynamic mode the game keeps a time account
    // (frame cost - interval * 16.67 ms) and advances 1 or 2 steps per frame, so it stays in real
    // time as long as the cost it reads is the real frame time: use the whole frame time and skip
    // the game's own wait for the second vblank, or every 2-step frame reads as 33 ms and the game
    // never leaves 30 FPS (found by SerkiGohan). Presents are then paced with interval 1.
    // Match the instruction sequences instead of relying on a title-version-specific address.
    // 60 FPS forces mode 1 (one 1/60 s step a frame): a slow frame plays in slow motion. With the
    // 30 FPS fallback, the mode load becomes a call to `ldr w8, <word>; ret` in the padding after
    // .text, a word nx2:vi2 switches between 1 and 2 (one 1/30 s step a frame) at runtime: 60
    // while frames make it, 30 at full speed while they don't.
    const bool mkw_dynamic = Settings::values.mkw_dynamic_fps.GetValue();
    const bool mkw_60 = !mkw_dynamic && Settings::values.mkw_60fps.GetValue();
    const bool mkw_60_switching = mkw_60 && Settings::values.mkw_60fps_fallback.GetValue();
    bool mkw_dynamic_fps_patch_applied = false;
    u64 mkw_mode_word_offset = 0;
    if ((mkw_dynamic || mkw_60 || Settings::values.mkw_30fps.GetValue()) && name == "main" &&
        process.GetProgramId() == Settings::MarioKartWorldProgramId) {
        constexpr u32 ModeLoadInsn = 0xB9421268; // ldr w8, [x19, #0x210]
        const u32 mode = mkw_dynamic ? 0U : mkw_60 ? 1U : 2U;
        const u32 mode_instruction = 0x52800008U | (mode << 5); // mov w8, #mode
        const auto& text = nso_header.segments[0];
        u8* const code = codeset.memory.data() + module_start + text.location;
        const size_t count = text.size / sizeof(u32);
        const auto word = [code](size_t index) {
            u32 value;
            std::memcpy(&value, code + index * sizeof(u32), sizeof(value));
            return value;
        };
        size_t mode_site = 0;
        size_t mode_matches = 0;
        for (size_t i = 2; i + 8 < count; ++i) {
            if (word(i) != ModeLoadInsn || word(i - 2) != 0x6B01013F || // cmp w9, w1
                (word(i - 1) & 0xFF00001F) != 0x54000001 ||             // b.ne
                (word(i + 1) & 0xFF00001F) != 0x35000008) {             // cbnz w8
                continue;
            }
            for (size_t j = i + 2; j < i + 8; ++j) {
                if (word(j) == 0x52A84E08) { // mov w8, #60.0f
                    mode_site = i;
                    ++mode_matches;
                    break;
                }
            }
        }

        size_t frame_time_site = 0;
        size_t frame_time_matches = 0;
        if (mode_matches == 1 && mkw_dynamic) {
            for (size_t i = mode_site + 1; i < mode_site + 32 && i < count; ++i) {
                if ((word(i) & 0xFFFFFFE0) == 0xF9409660) { // ldr xN, [x19, #0x128]
                    frame_time_site = i;
                    ++frame_time_matches;
                }
            }
        }

        // The vsync function waits until 0.99 * interval / 60 s after the frame start:
        // ldr w8, [x19, #0x88] ; cmp w8, #2 ; b.lo <done> ; ucvtf ; mov w8, #60.0f
        size_t vblank_wait_site = 0;
        size_t vblank_wait_matches = 0;
        if (mkw_dynamic) {
            for (size_t i = 0; i + 4 < count; ++i) {
                if (word(i) == 0xB9408A68 && word(i + 1) == 0x7100091F &&
                    (word(i + 2) & 0xFF00001F) == 0x54000003 && word(i + 4) == 0x52A84E08) {
                    vblank_wait_site = i + 2;
                    ++vblank_wait_matches;
                }
            }
        }

        // The padding between .text and the next segment is mapped with .text and is zero.
        const size_t cave = Common::AlignUp(text.location + text.size, sizeof(u32));
        const bool cave_fits =
            nso_header.segments.size() > 1 && cave + 12 <= nso_header.segments[1].location &&
            std::all_of(code + (cave - text.location), code + (cave - text.location) + 12,
                        [](u8 byte) { return byte == 0; });

        if (mode_matches == 1 && mkw_60_switching && cave_fits) {
            const std::array<u32, 3> stub{0x18000048U, // ldr w8, #8 (the mode word below)
                                          0xD65F03C0U, // ret
                                          1U};         // mode, switched by nx2:vi2
            std::memcpy(code + (cave - text.location), stub.data(), sizeof(stub));
            const s64 delta = (static_cast<s64>(cave) -
                               static_cast<s64>(text.location + mode_site * sizeof(u32))) / 4;
            const u32 call = 0x94000000U | (static_cast<u32>(delta) & 0x03FFFFFFU); // bl stub
            std::memcpy(code + mode_site * sizeof(u32), &call, sizeof(call));
            mkw_mode_word_offset = cave + 8;
            LOG_INFO(Loader, "Mario Kart World: 60 FPS mode enabled, 30 at full speed when slow "
                             "(main+{:#x}, mode word main+{:#x})",
                     text.location + mode_site * sizeof(u32), cave + 8);
        } else if (mode_matches == 1 && !mkw_60_switching &&
                   (!mkw_dynamic || (frame_time_matches == 1 && vblank_wait_matches == 1))) {
            std::memcpy(code + mode_site * sizeof(u32), &mode_instruction,
                        sizeof(mode_instruction));
            if (mkw_dynamic) {
                const u32 whole_frame_time = 0xF9407660 | (word(frame_time_site) & 0x1F);
                std::memcpy(code + frame_time_site * sizeof(u32), &whole_frame_time,
                            sizeof(whole_frame_time));
                // b.lo -> b to the same target.
                const s32 offset = static_cast<s32>(word(vblank_wait_site) << 8) >> 13;
                const u32 branch = 0x14000000U | (static_cast<u32>(offset) & 0x03FFFFFFU);
                std::memcpy(code + vblank_wait_site * sizeof(u32), &branch, sizeof(branch));
                mkw_dynamic_fps_patch_applied = true;
            }
            LOG_INFO(Loader, "Mario Kart World: {} FPS mode enabled (main+{:#x})",
                     mkw_dynamic ? "dynamic" : mkw_60 ? "60" : "30",
                     text.location + mode_site * sizeof(u32));
        } else {
            LOG_WARNING(Loader,
                        "Mario Kart World FPS patch skipped (mode matches {}, frame-time matches "
                        "{}, vblank-wait matches {}, room after .text {})",
                        mode_matches, frame_time_matches, vblank_wait_matches, cave_fits);
        }
    }

    // Hyrule Warriors' frame interval (core/hle/service/nx2_frame_interval.h). Its only copy into
    // the global is
    //   adrp x9, got; ...; ldr x9, [x9, #got]; ...; adrp x8, global; add x8, x8, #global;
    //   ldr w19, [x9]; str w19, [x8]
    // Nothing is patched; the present path writes both words with hyrule_dynamic_fps or
    // hyrule_30fps.
    u64 frame_interval_offset = 0;
    u64 frame_interval_source_offset = 0;
    if (name == "main" && process.GetProgramId() == Settings::HyruleWarriorsProgramId) {
        const auto& text = nso_header.segments[0];
        const u8* const image = codeset.memory.data() + module_start;
        const u64 image_end = codeset.memory.size() - module_start;
        const auto word = [image](u64 offset) {
            u32 value;
            std::memcpy(&value, image + offset, sizeof(value));
            return value;
        };
        const auto fits = [image_end](u64 offset, u64 size) {
            return image_end >= size && offset <= image_end - size;
        };
        const auto adrp_page = [](u64 pc, u32 insn) {
            s64 pages = static_cast<s64>((((insn >> 5) & 0x7FFFF) << 2) | ((insn >> 29) & 3));
            if (pages & (s64{1} << 20)) {
                pages -= s64{1} << 21;
            }
            return (pc & ~u64{0xFFF}) + static_cast<u64>(pages * 0x1000);
        };
        size_t matches = 0;
        for (u64 pc = text.location + 32; pc + 8 <= text.location + text.size; pc += 4) {
            if (word(pc) != 0xB9400133 || word(pc + 4) != 0xB9000113) { // ldr w19, [x9]; str w19, [x8]
                continue;
            }
            const u32 adrp_global = word(pc - 8);
            const u32 add_global = word(pc - 4);
            const u32 adrp_got = word(pc - 32);
            const u32 ldr_got = word(pc - 24);
            if ((adrp_global & 0x9F00001F) != 0x90000008 || (add_global & 0xFFC003FF) != 0x91000108 ||
                (adrp_got & 0x9F00001F) != 0x90000009 || (ldr_got & 0xFFC003FF) != 0xF9400129) {
                continue;
            }
            ++matches;
            frame_interval_offset = adrp_page(pc - 8, adrp_global) + ((add_global >> 10) & 0xFFF);
            const u64 got = adrp_page(pc - 32, adrp_got) + ((ldr_got >> 10) & 0xFFF) * 8;
            frame_interval_source_offset = 0;
            if (fits(got, sizeof(u64))) {
                // Not relocated yet: the entry still holds the module-relative address.
                std::memcpy(&frame_interval_source_offset, image + got, sizeof(u64));
            }
        }
        if (matches == 1 && fits(frame_interval_offset, sizeof(u32)) &&
            frame_interval_source_offset != 0 && fits(frame_interval_source_offset, sizeof(u32))) {
            LOG_INFO(Loader, "Hyrule Warriors frame interval at main+{:#x} (from main+{:#x})",
                     frame_interval_offset, frame_interval_source_offset);
        } else {
            LOG_WARNING(Loader, "Hyrule Warriors frame interval not found ({} matches)", matches);
            frame_interval_offset = frame_interval_source_offset = 0;
        }
    }

    // Fire Emblem: Fortune's Weave's target frame rate (nx2_gsv.h). Its graphics object is a global
    // pointer; the object holds the rate its logic steps by (60 / target) and its present asks for
    // (display / target). The title and menus set 60 and gameplay sets 30. The field is found by its
    // readers, as nxnative does, so a game update with the same engine keeps working; on the build
    // the offsets were verified on, they are preferred over the scan's result.
    u64 frame_target_offset = 0;
    u32 frame_target_field = 0;
    bool frame_target_above_60_patched = false;
    u64 talk_text_word_offset = 0;
    if (name == "main" && process.GetProgramId() == Settings::FortuneWeaveProgramId) {
        const auto& text = nso_header.segments[0];
        const auto& data = nso_header.segments[2];
        const std::span<const u8> image{codeset.memory.data() + module_start,
                                        codeset.memory.size() - module_start};
        auto target = FpsTarget::Find(image, text.location, text.size, data.location);
        const auto build_id = Common::HexToString(std::span{nso_header.build_id}.first(8));
        if (build_id == "DB93B0125F485060") {
            const FpsTarget::Target known{.global_offset = 0x21E60D8,
                                           .field_offset = 0x1DC,
                                           .readers = target ? target->readers : 0,
                                           .stores_of_thirty =
                                               target ? target->stores_of_thirty : 0};
            if (target && (target->global_offset != known.global_offset ||
                           target->field_offset != known.field_offset)) {
                LOG_WARNING(Loader,
                            "Fire Emblem: Fortune's Weave: scan found main+{:#x} +{:#x}, using "
                            "the known main+{:#x} +{:#x} for build {}",
                            target->global_offset, target->field_offset, known.global_offset,
                            known.field_offset, build_id);
            }
            target = known;

            // Above 60 FPS the target's step 60 / target is below 1, and one of the field's
            // readers truncates it to an integer of at least 1 (the result lists' count step,
            // FpsTarget::PatchResultStep); the talk window reveals 3 characters a frame whatever
            // the target (FpsTarget::PatchTalkText). Only above 60; without both patches the
            // emulator writes no target above 60 (FpsTarget::Limit). Both leave the game as it
            // was at 30 and 60.
            constexpr u64 ResultStepSite = 0x17885F8;
            if (FpsTarget::Mode(Settings::values.fe_dynamic_fps.GetValue()).top > 60) {
                const std::span<u8> code{codeset.memory.data() + module_start,
                                         codeset.memory.size() - module_start};
                const bool result_step =
                    FpsTarget::PatchResultStep(code, ResultStepSite, text.location, text.size);
                if (result_step) {
                    LOG_INFO(Loader,
                             "Fire Emblem: Fortune's Weave: result list step kept fractional "
                             "(main+{:#x})",
                             ResultStepSite);
                } else {
                    LOG_WARNING(Loader,
                                "Fire Emblem: Fortune's Weave: result list step not found at "
                                "main+{:#x}, left as is: targets stay at 60 or below",
                                ResultStepSite);
                }
                const u64 text_end = text.location + text.size;
                // The stub must be executable: inside the code segment's page-aligned mapping
                // (KProcess::LoadModule) as well as before the next segment.
                const auto& code_segment = codeset.CodeSegment();
                const u64 cave_end = (std::min)(
                    u64{nso_header.segments[1].location},
                    GetInteger(code_segment.addr) - module_start + u64{code_segment.size});
                const char* why = "";
                if (const auto talk =
                        FpsTarget::PatchTalkText(code, text.location, text_end, cave_end, &why)) {
                    talk_text_word_offset = talk->word;
                    LOG_INFO(Loader,
                             "Fire Emblem: Fortune's Weave: talk text reveal follows the target "
                             "(main+{:#x}, main+{:#x}: stub main+{:#x}, characters word "
                             "main+{:#x})",
                             FpsTarget::TalkText::FirstCall + 4,
                             FpsTarget::TalkText::SecondCall + 8, talk->stub, talk->word);
                } else {
                    LOG_WARNING(Loader,
                                "Fire Emblem: Fortune's Weave: talk text reveal at main+{:#x} left "
                                "as is: {} (.text end main+{:#x}, next segment main+{:#x}): "
                                "targets stay at 60 or below",
                                FpsTarget::TalkText::NormalSpeed, why, text_end, cave_end);
                }
                frame_target_above_60_patched = result_step && talk_text_word_offset != 0;
            }
        }
        if (target) {
            frame_target_offset = target->global_offset;
            frame_target_field = target->field_offset;
            LOG_INFO(Loader,
                     "Fire Emblem: Fortune's Weave target frame rate at main+{:#x} +{:#x} "
                     "({} readers of 60 / target, {} stores of 30)",
                     frame_target_offset, frame_target_field, target->readers,
                     target->stores_of_thirty);
        } else {
            LOG_WARNING(Loader,
                        "Fire Emblem: Fortune's Weave target frame rate not found (build {})",
                        build_id);
        }
    }

#ifdef HAS_NCE
    // If we are computing the process code layout and using nce backend, patch.
    const auto& code = codeset.CodeSegment();
    auto* patch = patches ? &patches->operator[](patch_index) : nullptr;
    if (patch && !load_into_process) {
        //Set module ID using build_id from the NSO header
        patch->SetModuleID(nso_header.build_id);
        // Patch SVCs and MRS calls in the guest code
        while (!patch->PatchText(codeset.memory, code)) {
            patch = &patches->emplace_back();
            patch->SetModuleID(nso_header.build_id);  // In case the patcher is changed for big modules, the new patcher should also have the build_id
        }
    } else if (patch) {
        // Relocate code patch and copy to the program image.
        // Save size before RelocateAndCopy (which may resize)
        const size_t size_before_relocate = codeset.memory.size();
        if (patch->RelocateAndCopy(load_base, code, codeset.memory, &process.GetPostHandlers())) {
            // Update patch section.
            auto& patch_segment = codeset.PatchSegment();
            auto& post_patch_segment = codeset.PostPatchSegment();
            const auto patch_mode = patch->GetPatchMode();
            if (patch_mode == Core::NCE::PatchMode::PreText) {
                patch_segment.addr = 0;
                patch_segment.size = static_cast<u32>(patch->GetSectionSize());
            } else if (patch_mode == Core::NCE::PatchMode::Split) {
                // For Split-mode, we are using pre-patch buffer at start, post-patch buffer at end
                patch_segment.addr = 0;
                patch_segment.size = static_cast<u32>(patch->GetPreSectionSize());
                post_patch_segment.addr = size_before_relocate;
                post_patch_segment.size = static_cast<u32>(patch->GetSectionSize());
            } else {
                patch_segment.addr = image_size;
                patch_segment.size = static_cast<u32>(patch->GetSectionSize());
            }
        }

        // Refresh image_size to take account the patch section if it was added by RelocateAndCopy
        image_size = static_cast<u32>(codeset.memory.size());
    }
#endif

#ifdef LICHII_ENABLE_VTX_HLE
    const auto nvn_config = Core::NvnHle::ConfigFromEnvironment();
    std::optional<Core::NvnHle::StandaloneBootstrap> standalone_nvn;
    if (name == "main" && nvn_config.hle && Settings::CurrentProgramIsSwitch2()) {
        standalone_nvn = Core::NvnHle::FindStandaloneBootstrap(
            codeset.memory, text_segment.location, text_segment.size);
    }
    const u32 nvn_offset = image_size;
    const bool reserve_nvn = (name == "sdk" && nvn_config.AnyEnabled()) || standalone_nvn;
    if (reserve_nvn) {
        const u64 extended_size = u64{image_size} + Core::NvnHle::Thunk::RegionBytes;
        if (extended_size > std::numeric_limits<u32>::max() || extended_size > largest_pool) {
            LOG_ERROR(Loader, "{}: image with NVN thunks is too large", name);
            return std::nullopt;
        }
        image_size = static_cast<u32>(extended_size);
    }
#endif

    // If we aren't actually loading (i.e. just computing the process code layout), we are done
    if (!load_into_process) {
#ifdef HAS_NCE
        // Ok, so for Split mode, we need to account for pre-patch and post-patch space
        // which will be added during RelocateAndCopy in the second pass. Where it crashed
        // in Android Studio at PreText. May be a better way. Works for now.
        if (patch && patch->GetPatchMode() == Core::NCE::PatchMode::Split) {
            return load_base + patch->GetPreSectionSize() + image_size + patch->GetSectionSize();
        } else if (patch && patch->GetPatchMode() == Core::NCE::PatchMode::PreText) {
            return load_base + patch->GetSectionSize() + image_size;
        } else if (patch && patch->GetPatchMode() == Core::NCE::PatchMode::PostData) {
            return load_base + image_size + patch->GetSectionSize();
        }
#endif
        return load_base + image_size;
    }

    // Apply cheats if they exist and the program has a valid title ID
    if (pm) {
        // TODO(Maufeat): Check if there is a better way to check
        if (name == "main")
            system.SetApplicationProcessBuildID(nso_header.build_id);

        const auto cheats = pm->CreateCheatList(nso_header.build_id);
        if (!cheats.empty()) {
            system.RegisterCheatList(cheats, nso_header.build_id, load_base, image_size);
        }
    }

    // Load codeset for current process
    if (name == "sdk") {
        const bool matching_sdk =
            Core::WindowTrace::Enabled() && process.GetProgramId() == Core::WindowTrace::ProgramId &&
            Common::HexToString(std::span{nso_header.build_id}.first(20)) ==
                "41D4DE4A3B78214AD20C896960DF0E5EA0ED595F";
        Core::WindowTrace::sessions.Reset(&process, matching_sdk ? load_base : 0);
        if (Core::WindowTrace::Enabled()) {
            const auto session = Core::WindowTrace::sessions.Find(&process);
            LOG_INFO(Loader, "Star Fox window trace: matching SDK={} base={:#x} session={}",
                     matching_sdk, matching_sdk ? load_base : 0, session ? session->id : 0);
        }
    }
#ifdef LICHII_ENABLE_VTX_HLE
    const bool install_nvn = reserve_nvn && process.IsApplication() &&
                             !Core::NvnHle::HleRenderEntryReady() &&
                             (standalone_nvn || nvn_config.census ||
                              Core::NvnHle::HasRenderEntry(codeset.memory));
    if (install_nvn) {
        codeset.memory.resize(image_size);
        codeset.DataSegment().size += Core::NvnHle::Thunk::RegionBytes;
        auto& bridge = Core::NvnHle::Bridge::Instance();
        bridge.SetHle(nvn_config.hle);
        if (nvn_config.hle) {
            Core::NvnHle::Hle::RegisterAll(bridge);
        }
        bridge.PrepareSdk({codeset.memory, nvn_offset, load_base,
                           Common::HexToString(nso_header.build_id), standalone_nvn});
    }
#endif
    LOG_INFO(Loader, "Module {} loaded at {:#x} (size {:#x})", nso_file.GetName(), load_base, image_size);
    process.LoadModule(system.Kernel(), std::move(codeset), load_base, module, text_segment.size);
#ifdef LICHII_ENABLE_VTX_HLE
    if (install_nvn) {
        Core::NvnHle::Bridge::Instance().Activate(&process, load_base + nvn_offset,
                                                  process.GetProgramId());
    }
#endif
    if (name == "main" && process.GetProgramId() == Settings::MarioKartWorldProgramId) {
        process.SetMkwDynamicFpsPatchApplied(mkw_dynamic_fps_patch_applied);
        process.SetMkwFrameModeAddress(
            mkw_mode_word_offset != 0 ? load_base + module_start + mkw_mode_word_offset : 0);
    }
    if (frame_rate_unlocked) {
        process.SetFrameRateUnlocked(true);
    }
    if (frame_interval_offset != 0) {
        process.SetFrameIntervalAddresses(load_base + module_start + frame_interval_offset,
                                          load_base + module_start + frame_interval_source_offset);
    }
    if (frame_target_offset != 0) {
        process.SetFrameTarget(load_base + module_start + frame_target_offset,
                               frame_target_field);
        process.SetFrameTargetAbove60Patched(frame_target_above_60_patched);
        if (talk_text_word_offset != 0) {
            process.SetTalkTextWordAddress(load_base + module_start + talk_text_word_offset);
        }
    }
    return load_base + image_size;
}

AppLoader_NSO::LoadResult AppLoader_NSO::Load(Kernel::KProcess& process, Core::System& system) {
    if (is_loaded) {
        return {ResultStatus::ErrorAlreadyLoaded, {}};
    }

    modules.clear();

    const auto code_size = LoadModule(process, system, *file, 0, true, false);
    if (!code_size || *code_size == 0) {
        return {ResultStatus::ErrorLoadingNSO, {}};
    }

    const auto metadata = FileSys::ProgramMetadata::GetDefault();
    const auto seed = Settings::values.rng_seed_enabled.GetValue()
                          ? Settings::values.rng_seed.GetValue()
                          : Common::Random::Random64(0);
    const auto aslr_offset = (seed << 12) & 0xfff000;
    if (process.LoadFromMetadata(system.Kernel(), metadata, *code_size, 0, aslr_offset).IsError()) {
        return {ResultStatus::ErrorUnableToParseKernelMetadata, {}};
    }

    const VAddr base_address = GetInteger(process.GetEntryPoint());
    if (!LoadModule(process, system, *file, base_address, true, true)) {
        return {ResultStatus::ErrorLoadingNSO, {}};
    }

    modules.insert_or_assign(base_address, file->GetName());
    LOG_DEBUG(Loader, "loaded module {} @ {:#x}", file->GetName(), base_address);

    is_loaded = true;
    return {ResultStatus::Success,
            LoadParameters{metadata.GetMainThreadPriority(), metadata.GetMainThreadStackSize()}};
}

ResultStatus AppLoader_NSO::ReadNSOModules(Modules& out_modules) {
    out_modules = this->modules;
    return ResultStatus::Success;
}

ResultStatus AppLoader_NSO::ReadMainBuildId(Core::System& system,
                                            std::array<u8, 0x20>& build_id) {
    NSOHeader header{};
    if (!file || file->ReadObject(&header) != sizeof(header) ||
        header.magic != Common::MakeMagic('N', 'S', 'O', '0')) {
        return ResultStatus::ErrorLoadingNSO;
    }
    build_id = header.build_id;
    return ResultStatus::Success;
}

} // namespace Loader
