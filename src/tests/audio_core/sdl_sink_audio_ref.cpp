// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include "audio_core/sink/sdl3_sink.h"

// RenHDrum's DualSense audio started SDL audio before the sink and quit its reference when the
// pad disconnected, which shut SDL audio down under the game's stream (Star Fox, error 2153-0002).
TEST_CASE("SDL sink holds its own SDL audio reference", "[audio_core][sdl_sink]") {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    const bool up_before = SDL_WasInit(SDL_INIT_AUDIO) != 0;
    // Another user starts SDL audio first.
    REQUIRE(SDL_InitSubSystem(SDL_INIT_AUDIO));
    {
        AudioCore::Sink::SDLSink sink{""};
        // ... and gives its reference back while the sink lives.
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
        // Listing devices takes and gives back a reference of its own.
        (void)AudioCore::Sink::ListSDLSinkDevices(false);
        CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
    }
    // The sink gave its reference back.
    CHECK((SDL_WasInit(SDL_INIT_AUDIO) != 0) == up_before);
    SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
}
