// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <span>

#include "core/file_sys/registered_cache.h"
#include "core/file_sys/system_archive/system_archive.h"
#include "core/hle/service/am/am_types.h"
#include "core/hle/service/am/applet_system_data.h"
#include "core/hle/service/filesystem/filesystem.h"

namespace Service::AM {

namespace {

constexpr u64 ErrorMessage = 0x0100000000000801;
constexpr u64 ControllerIcon = 0x010000000000081E;

std::span<const u64> RequiredSystemData(u64 program_id) {
    static constexpr std::array error{ErrorMessage, ControllerIcon};

    switch (static_cast<AppletProgramId>(program_id)) {
    case AppletProgramId::Error:
        return error;
    default:
        return {};
    }
}

} // namespace

std::optional<u64> FindMissingAppletSystemData(const FileSys::ContentProvider& content_provider,
                                               const FileSystem::FileSystemController& fsc,
                                               u64 program_id) {
    for (const u64 data_id : RequiredSystemData(program_id)) {
        if (!content_provider.HasEntry(data_id, FileSys::ContentRecordType::Data) &&
            !FileSys::SystemArchive::HasSystemArchiveSynthesizer(data_id)) {
            return data_id;
        }
    }
    return fsc.GetMissingSystemData(program_id);
}

} // namespace Service::AM
