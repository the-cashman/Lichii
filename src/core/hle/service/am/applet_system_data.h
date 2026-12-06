// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>

#include "common/common_types.h"

namespace FileSys {
class ContentProvider;
}

namespace Service::FileSystem {
class FileSystemController;
}

namespace Service::AM {

/// A system data archive the firmware applet cannot run without: one it needs that neither the
/// installed firmware nor a Lichii synthesizer provides, or one it failed to open earlier.
std::optional<u64> FindMissingAppletSystemData(const FileSys::ContentProvider& content_provider,
                                               const FileSystem::FileSystemController& fsc,
                                               u64 program_id);

} // namespace Service::AM
