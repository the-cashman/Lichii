// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/sdl_audio_mutex.h"

namespace Common {

std::mutex& SdlAudioMutex() {
    static std::mutex mutex;
    return mutex;
}

} // namespace Common
