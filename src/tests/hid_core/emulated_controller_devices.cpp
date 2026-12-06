// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include "common/input.h"
#include "common/logging.h"
#include "common/param_package.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "hid_core/frontend/emulated_controller.h"

namespace {

using namespace std::chrono_literals;
using Core::HID::EmulatedController;
using Core::HID::NpadIdType;

constexpr char Engine[] = "device_lifetime_test";

// A device call that the test holds open until it lets it go, and a record of which devices were
// destroyed meanwhile. Devices get a serial number; the test arms one device, and the gate holds
// only the first call into it: any later call, such as the test's own probe, passes through, so
// nothing but that first call ever waits for the test.
struct Gate {
    std::atomic<int> next_serial{0};
    std::atomic<int> armed{-1};
    std::atomic<int> entered{-1};
    std::atomic<bool> release{false};
    /// Taken by the first call into the armed device.
    std::atomic<bool> held{false};
    std::atomic<int> destroyed_while_inside{0};
    /// The device that a call last entered, armed or not.
    std::atomic<int> last_called{-1};

    void Enter(int serial) {
        last_called = serial;
        if (armed.load() != serial || held.exchange(true)) {
            return;
        }
        entered = serial;
        while (!release.load()) {
            std::this_thread::sleep_for(1ms);
        }
        entered = -1;
    }
    void Destroyed(int serial) {
        if (entered.load() == serial) {
            destroyed_while_inside.fetch_add(1);
        }
    }
};

Gate gate;

class TestOutput final : public Common::Input::OutputDevice {
public:
    TestOutput() : serial{gate.next_serial.fetch_add(1)} {}
    ~TestOutput() override {
        gate.Destroyed(serial);
    }
    bool IsVibrationEnabled() override {
        gate.Enter(serial);
        return true;
    }
    const int serial;
};

class TestInput final : public Common::Input::InputDevice {
public:
    TestInput() : serial{gate.next_serial.fetch_add(1)} {}
    ~TestInput() override {
        gate.Destroyed(serial);
    }
    void ForceUpdate() override {
        gate.Enter(serial);
    }
    const int serial;
};

std::atomic<int> last_output_left{-1};
std::atomic<TestInput*> last_motion{nullptr};

struct OutputFactory final : Common::Input::Factory<Common::Input::OutputDevice> {
    std::unique_ptr<Common::Input::OutputDevice> Create(const Common::ParamPackage& params) override {
        auto device = std::make_unique<TestOutput>();
        if (params.Get("side", "") == "left") {
            last_output_left = device->serial;
        }
        return device;
    }
};

struct InputFactory final : Common::Input::Factory<Common::Input::InputDevice> {
    std::unique_ptr<Common::Input::InputDevice> Create(const Common::ParamPackage& params) override {
        auto device = std::make_unique<TestInput>();
        if (params.Has("motion")) {
            last_motion = device.get();
        }
        return device;
    }
};

struct Fixture {
    Fixture() : saved{Settings::values.players.GetValue()[0]} {
        Common::Input::RegisterOutputFactory(Engine, std::make_shared<OutputFactory>());
        Common::Input::RegisterInputFactory(Engine, std::make_shared<InputFactory>());
        auto& player = Settings::values.players.GetValue()[0];
        player.connected = true;
        player.controller_type = Settings::ControllerType::ProController;
        player.vibration_enabled = true;
        for (auto& button : player.buttons) {
            button = fmt::format("engine:{}", Engine);
        }
        // The left side's output device is made from this button's params.
        player.buttons[Settings::NativeButton::DRight] = fmt::format("engine:{},side:left", Engine);
        for (auto& motion : player.motions) {
            motion = fmt::format("engine:{},motion:1", Engine);
        }
        gate.armed = -1;
        gate.held = false;
        gate.release = false;
        gate.destroyed_while_inside = 0;
    }
    ~Fixture() {
        Settings::values.players.GetValue()[0] = saved;
        Common::Input::UnregisterOutputFactory(Engine);
        Common::Input::UnregisterInputFactory(Engine);
    }
    Settings::PlayerInput saved;
};

bool WaitFor(const auto& predicate) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!predicate()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// Lets a held call go and joins its thread, also when a REQUIRE fails first. A thread that has
// not finished 10 s later is stuck (a broken wait): abort with a message instead of hanging.
struct Joiner {
    Joiner(std::thread& thread_, const std::atomic<bool>& finished_)
        : thread{thread_}, finished{finished_} {}
    ~Joiner() {
        gate.release = true;
        if (!thread.joinable()) {
            return;
        }
        if (!WaitFor([&] { return finished.load(); })) {
            std::fputs("emulated_controller_devices: a thread did not finish in 10 s\n", stderr);
            std::abort();
        }
        thread.join();
    }
    std::thread& thread;
    const std::atomic<bool>& finished;
};

// Bounds a whole test case: if it has not ended 60 s after it began (a wait that never returns,
// on any thread, the test's own included), abort with a message instead of hanging the runner.
// Declared first in a case, so it outlives the case's Joiners and covers their waits too.
class CaseDeadline {
public:
    explicit CaseDeadline(const char* name_) : name{name_} {
        watchdog = std::thread{[this] {
            const auto deadline = std::chrono::steady_clock::now() + 60s;
            while (!done.load()) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    std::fprintf(stderr,
                                 "emulated_controller_devices: \"%s\" did not end in 60 s\n", name);
                    std::abort();
                }
                std::this_thread::sleep_for(10ms);
            }
        }};
    }
    ~CaseDeadline() {
        done = true;
        watchdog.join();
    }

private:
    const char* name;
    std::atomic<bool> done{false};
    std::thread watchdog;
};

// Runs `call` on one thread until it is inside the armed device, then runs `replace` (a reload or
// an unload) on another, and checks that the device is not destroyed, nor `replace` finished,
// before the call returns. `reached` tells when `replace` has got as far as the old devices:
// without the protection they are destroyed right after it.
void CheckReplaceWaitsForCall(int serial, const auto& call, const auto& replace,
                              const auto& reached) {
    gate.held = false;
    gate.armed = serial;
    std::atomic<bool> called{false};
    std::atomic<bool> replaced{false};
    std::thread caller{[&] {
        call();
        called = true;
    }};
    std::thread replacer;
    const Joiner join_replacer{replacer, replaced};
    const Joiner join_caller{caller, called};
    REQUIRE(WaitFor([&] { return gate.entered.load() == serial; }));

    replacer = std::thread{[&] {
        replace();
        replaced = true;
    }};
    REQUIRE(WaitFor(reached));
    // Unprotected, the old device goes within microseconds of that point: give it 2 s, and stop at
    // the first sign of it.
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline && gate.destroyed_while_inside.load() == 0 &&
           !replaced.load()) {
        std::this_thread::sleep_for(1ms);
    }
    CHECK(gate.destroyed_while_inside.load() == 0);
    CHECK_FALSE(replaced.load());

    gate.release = true;
    REQUIRE(WaitFor([&] { return called.load() && replaced.load(); }));
    caller.join();
    replacer.join();
    CHECK(gate.destroyed_while_inside.load() == 0);
}

} // namespace

TEST_CASE("Reloading a controller waits for a call into its output device",
          "[hid][emulated_controller]") {
    const CaseDeadline deadline{"Reloading a controller waits for a call into its output device"};
    const Fixture fixture;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    const int serial = last_output_left.load();
    REQUIRE(serial >= 0);

    // Reached once a probe from this thread enters the new device: by then the old one is out of
    // reach (swapped out, its release waiting for the held call; unprotected, already replaced and
    // being destroyed). The probe never blocks: the held call took the gate, so a probe that still
    // lands in the old device passes through.
    CheckReplaceWaitsForCall(
        serial, [&] { controller.IsVibrationEnabled(0); },
        [&] { controller.ReloadFromSettings(); },
        [&] {
            controller.IsVibrationEnabled(0);
            const int called = gate.last_called.load();
            return called != serial && called > serial;
        });
    controller.UnloadInput();
}

TEST_CASE("Reloading a controller waits for a motion refresh in progress",
          "[hid][emulated_controller]") {
    const CaseDeadline deadline{"Reloading a controller waits for a motion refresh in progress"};
    const Fixture fixture;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    TestInput* const motion = last_motion.load();
    REQUIRE(motion != nullptr);
    // A button-type motion sample asks StatusUpdate to refresh the device every update.
    motion->TriggerOnChange({.type = Common::Input::InputType::Button});
    const int serial = motion->serial;

    // Reached once a refresh from this thread enters the new motion device: by then the old one is
    // out of reach, as in the output case. The refresh never blocks: the held call took the gate.
    CheckReplaceWaitsForCall(
        serial, [&] { controller.StatusUpdate(); }, [&] { controller.ReloadFromSettings(); },
        [&] {
            controller.StatusUpdate();
            const int called = gate.last_called.load();
            return called != serial && called > serial;
        });
    controller.UnloadInput();
}

TEST_CASE("Unloading a controller waits for a call into its output device",
          "[hid][emulated_controller]") {
    const CaseDeadline deadline{"Unloading a controller waits for a call into its output device"};
    const Fixture fixture;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    const int serial = last_output_left.load();
    REQUIRE(serial >= 0);
    // The motion devices are swapped out together with the output devices, and a refresh reaches
    // them whatever is_initialized says (unloading clears it first): once a refresh from this
    // thread calls no device, the old ones are out of reach.
    TestInput* const motion = last_motion.load();
    REQUIRE(motion != nullptr);
    motion->TriggerOnChange({.type = Common::Input::InputType::Button});
    gate.last_called = -1;
    controller.StatusUpdate();
    REQUIRE(gate.last_called.load() == motion->serial);

    CheckReplaceWaitsForCall(
        serial, [&] { controller.IsVibrationEnabled(0); }, [&] { controller.UnloadInput(); },
        [&] {
            gate.last_called = -1;
            controller.StatusUpdate();
            return gate.last_called.load() == -1;
        });
}

TEST_CASE("A controller's devices can be called while it is unloaded and reloaded",
          "[hid][emulated_controller]") {
    const CaseDeadline deadline{
        "A controller's devices can be called while it is unloaded and reloaded"};
    // For the sanitizers: device calls on one thread while the devices are dropped and remade on
    // another. Not StatusUpdate or a reload from the settings, whose turbo and polling mode
    // fields this change does not guard.
    const Fixture fixture;
    EmulatedController controller(NpadIdType::Player1);
    controller.ReloadFromSettings();
    // Each round would log the polling mode change and the virtual devices' engines, which this
    // test does not register.
    Common::Log::Filter quiet{Common::Log::Level::Critical};
    Common::Log::SetGlobalFilter(quiet);
    // Put back for the cases that follow, also when a REQUIRE below fails.
    SCOPE_EXIT {
        Common::Log::SetGlobalFilter(Common::Log::Filter{});
    };
    std::atomic<bool> stop{false};
    std::atomic<bool> stopped{false};
    std::atomic<u64> calls{0};
    std::thread caller{[&] {
        while (!stop.load()) {
            controller.IsVibrationEnabled(0);
            controller.SetPollingMode(Core::HID::EmulatedDeviceIndex::AllDevices,
                                      Common::Input::PollingMode::Active);
            controller.HasNfc();
            controller.SetLedPattern();
            calls.fetch_add(1);
        }
        stopped = true;
    }};
    const Joiner join_caller{caller, stopped};
    // Declared after the Joiner, so that when a REQUIRE below fails it runs first: the caller
    // stops and the Joiner joins it, keeping its 10 s abort for a caller that stays stuck.
    SCOPE_EXIT {
        stop = true;
    };
    // The rounds below must overlap the calls: start them once the caller runs.
    REQUIRE(WaitFor([&] { return calls.load() != 0; }));
    // Every round waits for a whole call of the caller's loop after the unload and after the
    // reload, so each round meets calls however the threads are scheduled.
    const auto after_a_call = [&] {
        const u64 before = calls.load();
        return WaitFor([&] { return calls.load() >= before + 2; });
    };
    for (int round = 0; round < 200; ++round) {
        controller.UnloadInput();
        REQUIRE(after_a_call());
        controller.ReloadInput();
        REQUIRE(after_a_call());
    }
    stop = true;
    REQUIRE(WaitFor([&] { return stopped.load(); }));
    caller.join();
    Common::Log::SetGlobalFilter(Common::Log::Filter{});
    controller.UnloadInput();
}
