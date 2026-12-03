// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/common_funcs.h"
#include "common/game_presets.h"
#include "common/hex_util.h"
#include "common/logging.h"
#include "common/npln_patch_catalog.h"
#include "common/npln_patch_manifest.h"
#include "common/lz4_compression.h"
#include "common/zbic_compression.h"
#include "common/settings.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/arm/dynarmic/window_trace.h"
#include "core/file_sys/patch_manager.h"
#include "core/hle/kernel/code_set.h"
#include "core/hle/kernel/k_page_table.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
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

std::optional<VAddr> AppLoader_NSO::LoadModule(Kernel::KProcess& process, Core::System& system, const FileSys::VfsFile& nso_file, VAddr load_base, bool should_pass_arguments, bool load_into_process, std::optional<FileSys::PatchManager> pm, std::vector<Core::NCE::Patcher>* patches, s32 patch_index) {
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

    // The image ends where the furthest segment ends. The header gives the segments in order, but
    // it comes from the file: sizing the image by the last one let an earlier segment be copied
    // past its end.
    u64 segments_end = 0;
    for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
        const auto& segment = nso_header.segments[i];
        segments_end = std::max<u64>(segments_end, u64{segment.location} + segment.size);
        // A stored segment is copied from the bytes read for it.
        if (!nso_header.IsSegmentCompressed(i) &&
            segment.size > nso_header.segments_compressed_size[i]) {
            LOG_ERROR(Loader, "{}: stored segment {} is larger than its data", nso_file.GetName(),
                      i);
            return std::nullopt;
        }
    }
    // The whole image, the argument block and .bss included, is sized and aligned in u32 below:
    // check its extent in 64 bits before allocating, so a segment near the top of the address
    // space can neither wrap that arithmetic nor ask for gigabytes.
    const bool pass_arguments =
        should_pass_arguments && !Settings::values.program_args.GetValue().empty();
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
    const u64 aligned_extent =
        (u64{module_start} + segments_end + (pass_arguments ? NSO_ARGUMENT_DATA_ALLOCATION_SIZE : 0) +
         nso_header.segments[2].bss_size + Core::Memory::LICHII_PAGEMASK) &
        ~u64{Core::Memory::LICHII_PAGEMASK};
    const u64 image_extent = aligned_extent + post_patch_size;
    if (image_extent > std::numeric_limits<u32>::max()) {
        LOG_ERROR(Loader, "{}: segments end at {:#x}, past a 32-bit image", nso_file.GetName(),
                  image_extent);
        return std::nullopt;
    }
    // Build program image directly in codeset memory :)
    Kernel::CodeSet codeset;
    codeset.memory.resize(module_start + segments_end);
    {
        std::vector<u8> compressed_data(*std::ranges::max_element(nso_header.segments_compressed_size));
        std::vector<u8> decompressed_size(std::ranges::max_element(nso_header.segments, [](auto const& a, auto const& b) {
            return a.size < b.size;
        })->size);
        for (std::size_t i = 0; i < nso_header.segments.size(); ++i) {
            // A short read would leave the previous segment's bytes in the buffer, as below.
            if (nso_file.Read(compressed_data.data(), nso_header.segments_compressed_size[i],
                              nso_header.segments[i].offset) !=
                nso_header.segments_compressed_size[i]) {
                LOG_ERROR(Loader, "{}: segment {} is past the end of the file", nso_file.GetName(),
                          i);
                return std::nullopt;
            }
            if (nso_header.IsSegmentCompressed(i)) {
                const u32 segment_size = nso_header.segments[i].size;
                if (nso_header.IsZBICCompressed()) {
                    // ZBIC compression
                    const int r = Common::Compression::DecompressDataZBIC(
                        std::span<u8>{decompressed_size}.first(segment_size),
                        std::span<const u8>{compressed_data}.first(nso_header.segments_compressed_size[i])
                    );
                    // A failed segment would leave the previous segment's bytes in the buffer and
                    // boot a corrupt image that hangs without presenting; refuse to load instead.
                    if (r <= 0) {
                        LOG_ERROR(Loader, "{}: segment {} failed ZBIC decompression",
                                  nso_file.GetName(), i);
                        return std::nullopt;
                    }
                    if (static_cast<u32>(r) != segment_size) {
                        LOG_WARNING(Loader, "{}: segment {} decompressed to {:#x} of {:#x} bytes",
                                    nso_file.GetName(), i, r, segment_size);
                        std::fill(decompressed_size.begin() + r,
                                  decompressed_size.begin() + segment_size, u8{0});
                    }
                } else {
                    // LZ4 compression
                    int r = Common::Compression::DecompressDataLZ4(
                        decompressed_size.data(),
                        segment_size,
                        compressed_data.data(),
                        nso_header.segments_compressed_size[i]
                    );
                    // As for ZBIC: a segment that does not decompress to its size would boot with
                    // the previous segment's bytes in its place.
                    if (r != int(segment_size)) {
                        LOG_ERROR(Loader, "{}: segment {} decompressed to {} of {:#x} bytes",
                                  nso_file.GetName(), i, r, segment_size);
                        return std::nullopt;
                    }
                }

                std::memcpy(
                    codeset.memory.data() + module_start + nso_header.segments[i].location,
                    decompressed_size.data(),
                    nso_header.segments[i].size
                );
            } else {
                // Not compressed
                std::memcpy(
                    codeset.memory.data() + module_start + nso_header.segments[i].location,
                    compressed_data.data(),
                    nso_header.segments[i].size
                );
            }
            codeset.segments[i].addr = module_start + nso_header.segments[i].location;
            codeset.segments[i].offset = module_start + nso_header.segments[i].location;
            codeset.segments[i].size = nso_header.segments[i].size;
        }
    }

    if (pass_arguments) {
        const auto arg_data{Settings::values.program_args.GetValue()};

        codeset.DataSegment().size += NSO_ARGUMENT_DATA_ALLOCATION_SIZE;
        NSOArgumentHeader args_header{NSO_ARGUMENT_DATA_ALLOCATION_SIZE, static_cast<u32_le>(arg_data.size()), {}};
        const auto end_offset = codeset.memory.size();
        codeset.memory.resize(u32(codeset.memory.size()) + NSO_ARGUMENT_DATA_ALLOCATION_SIZE);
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
    if (pm) {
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
    LOG_INFO(Loader, "Module {} loaded at {:#x} (size {:#x})", nso_file.GetName(), load_base, image_size);
    process.LoadModule(system.Kernel(), std::move(codeset), load_base);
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

    // Load module
    const VAddr base_address = GetInteger(process.GetEntryPoint());
    if (!LoadModule(process, system, *file, base_address, true, true)) {
        return {ResultStatus::ErrorLoadingNSO, {}};
    }

    modules.insert_or_assign(base_address, file->GetName());
    LOG_DEBUG(Loader, "loaded module {} @ {:#x}", file->GetName(), base_address);

    is_loaded = true;
    return {ResultStatus::Success, LoadParameters{Kernel::KThread::DefaultThreadPriority,
                                                  Core::Memory::DEFAULT_STACK_SIZE}};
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
