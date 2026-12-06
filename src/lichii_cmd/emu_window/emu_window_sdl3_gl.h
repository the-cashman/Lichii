// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <mutex>
#include <SDL3/SDL.h>
#include "core/frontend/emu_window.h"
#include "lichii_cmd/emu_window/emu_window_sdl3.h"

namespace Core {
class System;
}

namespace InputCommon {
class InputSubsystem;
}

class EmuWindow_SDL3_GL final : public EmuWindow_SDL3 {
public:
    explicit EmuWindow_SDL3_GL(InputCommon::InputSubsystem* input_subsystem_, Core::System& system_,
                               bool fullscreen, int display_index);
    ~EmuWindow_SDL3_GL();

    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override;

private:
    /// Whether the GPU and driver supports the OpenGL extension required
    bool SupportsRequiredGLExtensions();

    /// The OpenGL context associated with the window
    SDL_GLContext window_context;

    /// The OpenGL context associated with the core
    std::unique_ptr<Core::Frontend::GraphicsContext> core_context;

    /// Serializes making contexts current on render_window and creating shared ones.
    /// CreateSharedContext borrows window_context on the calling thread, and wglMakeCurrent failed
    /// now and then (Windows, NVIDIA) when the shader workers made their contexts current on the
    /// window at the same time.
    mutable std::mutex make_current_mutex;
};
