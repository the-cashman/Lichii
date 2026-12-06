// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/common_types.h"
#include "core/file_sys/vfs/vfs_types.h"

namespace FileSys::SystemArchive {

VirtualFile SynthesizeSystemArchive(u64 title_id);

/// The name of a Switch 1 system data archive, or nullptr if Lichii does not know the id.
const char* GetSystemArchiveName(u64 title_id);

/// Whether Lichii can build the archive itself when the firmware does not provide it.
bool HasSystemArchiveSynthesizer(u64 title_id);

} // namespace FileSys::SystemArchive
