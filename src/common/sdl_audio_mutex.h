// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <mutex>

namespace Common {

/// Held around every SDL_InitSubSystem/SDL_QuitSubSystem(SDL_INIT_AUDIO) (and the SDL_WasInit
/// checks that go with them) in the process: the audio sink, its device listing and the DualSense
/// haptics each take and give back SDL audio references from their own threads, and SDL's
/// subsystem reference counts are plain counters that SDL documents as not thread safe.
/// Lock order: taken after InputCommon's haptics_mutex, never the other way round.
[[nodiscard]] std::mutex& SdlAudioMutex();

} // namespace Common
