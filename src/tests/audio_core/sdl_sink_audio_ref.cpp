// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include "audio_core/sink/sdl3_sink.h"
#include "input_common/helpers/dualsense_haptics.h"

// RenHDrum's DualSense audio started SDL audio before the sink and quit its reference when the
// pad disconnected, which shut SDL audio down under the game's stream (Star Fox, error 2153-0002).
TEST_CASE("SDL sink holds its own SDL audio reference", "[audio_core][sdl_sink]") {
    // SDL_WasInit only says whether audio is up, not how many references it has: a reference
    // leaked here would not show if audio were already up.
    if (SDL_WasInit(SDL_INIT_AUDIO) != 0) {
        SKIP("SDL audio is already initialized");
    }
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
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
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) == 0);
    SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
}

// The sink (game), its device listing (settings dialogs) and the DualSense haptics (rumble) take
// and give back SDL audio references from different threads. SDL's reference counts are plain
// counters, so all of them go through one lock (Common::SdlAudioMutex).
TEST_CASE("SDL audio references from several threads", "[audio_core][sdl_sink]") {
    if (SDL_WasInit(SDL_INIT_AUDIO) != 0) {
        SKIP("SDL audio is already initialized");
    }
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");
    const auto run_threads = [] {
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([t] {
                for (int i = 0; i < 100; ++i) {
                    switch ((t + i) % 3) {
                    case 0: {
                        AudioCore::Sink::SDLSink sink{""};
                        break;
                    }
                    case 1:
                        (void)AudioCore::Sink::ListSDLSinkDevices(false);
                        break;
                    default: {
                        // No DualSense on the dummy driver: Open takes and gives back its
                        // reference.
                        InputCommon::DualSenseHaptics haptics;
                        (void)haptics.Open();
                        break;
                    }
                    }
                }
            });
        }
        for (auto& thread : threads) {
            thread.join();
        }
    };
    // With a reference held here, the threads only count references: none may be lost.
    REQUIRE(SDL_InitSubSystem(SDL_INIT_AUDIO));
    run_threads();
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) == 0);
    // Without it, the threads also start and stop SDL audio.
    run_threads();
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) == 0);
    SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
}
