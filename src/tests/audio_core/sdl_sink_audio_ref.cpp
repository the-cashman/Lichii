// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <mutex>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#include <catch2/catch_test_macros.hpp>

#include "audio_core/sink/sdl3_sink.h"
#include "common/sdl_audio_mutex.h"
#include "input_common/helpers/dualsense_haptics.h"

// One test case: the sink and the haptics keep their SDL audio references for the rest of the
// process (giving them back could run SDL_QuitAudio under the thread that pumps SDL events), so
// only the first part of the first test to use them can see SDL audio start down.
TEST_CASE("SDL sink and haptics hold their own SDL audio references", "[audio_core][sdl_sink]") {
    SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "dummy");

    // RenHDrum's DualSense audio started SDL audio before the sink and quit its reference when
    // the pad disconnected, which shut SDL audio down under the game's stream (Star Fox, error
    // 2153-0002). SDL_WasInit only says whether audio is up, not how many references it has, so
    // this part needs audio down at the start to see the sink's reference.
    if (SDL_WasInit(SDL_INIT_AUDIO) == 0) {
        // Another user starts SDL audio first.
        REQUIRE(SDL_InitSubSystem(SDL_INIT_AUDIO));
        {
            AudioCore::Sink::SDLSink sink{""};
            // ... and gives its reference back while the sink lives.
            SDL_QuitSubSystem(SDL_INIT_AUDIO);
            CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
            (void)AudioCore::Sink::ListSDLSinkDevices(false);
            CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
        }
        // Neither the sink going away nor a second sink and its own end stop SDL audio.
        CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
        { AudioCore::Sink::SDLSink sink{""}; }
        CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
    } else {
        WARN("SDL audio was already up: the single-thread part needs it down at the start");
    }

    // The sink (game), its device listing (settings dialogs) and the DualSense haptics (rumble)
    // take their references from different threads while other users take and give back theirs.
    // SDL's reference counts are plain counters, so all of them go through one lock
    // (Common::SdlAudioMutex), and the sink's and the haptics' references keep audio up.
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([t] {
            for (int i = 0; i < 100; ++i) {
                switch ((t + i) % 4) {
                case 0: {
                    AudioCore::Sink::SDLSink sink{""};
                    break;
                }
                case 1:
                    (void)AudioCore::Sink::ListSDLSinkDevices(false);
                    break;
                case 2: {
                    // No DualSense on the dummy driver: Open fails after taking its reference.
                    InputCommon::DualSenseHaptics haptics;
                    (void)haptics.Open();
                    break;
                }
                default: {
                    // Another user's reference, taken and given back.
                    std::scoped_lock lock{Common::SdlAudioMutex()};
                    if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
                        SDL_QuitSubSystem(SDL_INIT_AUDIO);
                    }
                    break;
                }
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
    REQUIRE(SDL_InitSubSystem(SDL_INIT_AUDIO));
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    CHECK(SDL_WasInit(SDL_INIT_AUDIO) != 0);
    SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
}
