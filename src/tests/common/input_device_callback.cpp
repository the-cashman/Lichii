// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/input.h"

namespace {

class TestDevice final : public Common::Input::InputDevice {};

constexpr u64 Marker = 0x5a5a5a5a5a5a5a5aULL;

// Larger than any standard library's small-function buffer, so each callback lives on the heap and
// a call through a half-replaced callback would read freed or unrelated memory.
struct Payload {
    std::array<u64, 8> words{};
};

} // namespace

TEST_CASE("Input device callbacks can be replaced while another thread triggers them",
          "[common][input]") {
    TestDevice device;
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> calls{0};
    std::atomic<std::size_t> bad_calls{0};
    std::atomic<bool> polling{false};

    std::thread poller([&] {
        polling = true;
        const Common::Input::CallbackStatus status{.type = Common::Input::InputType::Button};
        while (!stop.load(std::memory_order_relaxed)) {
            device.TriggerOnChange(status);
        }
    });

    // Overlap the rounds with the poller even on a loaded machine.
    while (!polling.load()) {
        std::this_thread::yield();
    }
    for (int round = 0; round < 20000; ++round) {
        Payload payload;
        payload.words.fill(Marker);
        device.SetCallback({
            .on_change =
                [&calls, &bad_calls, payload](const Common::Input::CallbackStatus&) {
                    for (const u64 word : payload.words) {
                        if (word != Marker) {
                            bad_calls.fetch_add(1, std::memory_order_relaxed);
                            return;
                        }
                    }
                    calls.fetch_add(1, std::memory_order_relaxed);
                },
        });
    }
    // The last callback stays set: let the poller reach it at least once before stopping.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (calls.load() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    stop = true;
    poller.join();

    CHECK(bad_calls.load() == 0);
    CHECK(calls.load() > 0);
}

TEST_CASE("An input device callback may replace itself", "[common][input]") {
    TestDevice device;
    int first = 0;
    int second = 0;
    device.SetCallback({
        .on_change =
            [&](const Common::Input::CallbackStatus&) {
                ++first;
                device.SetCallback({
                    .on_change = [&](const Common::Input::CallbackStatus&) { ++second; },
                });
            },
    });

    const Common::Input::CallbackStatus status{};
    device.TriggerOnChange(status);
    device.TriggerOnChange(status);
    device.TriggerOnChange(status);

    CHECK(first == 1);
    CHECK(second == 2);
}
