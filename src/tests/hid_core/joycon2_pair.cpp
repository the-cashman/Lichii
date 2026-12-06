// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <bit>
#include <memory>
#include <mutex>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/frontend/applets/controller.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/frontend/applet_controller.h"
#include "core/hle/service/kernel_helpers.h"
#include "hid_core/frontend/emulated_controller.h"
#include "hid_core/hid_core.h"
#include "hid_core/hid_util.h"
#include "hid_core/resources/applet_resource.h"
#include "hid_core/resources/npad/npad.h"
#include "hid_core/resources/shared_memory_format.h"
#include "tests/core/system_test_context.h"

TEST_CASE("Controller applet arguments can request just a Joy-Con 2 pair", "[hid][applet]") {
    using namespace Service::AM::Frontend;
    std::array<u8, 0x14> private_bytes{0x14, 0, 0, 0, 0x30, 0x04, 0, 0};
    std::array<u8, 0x430> user_bytes{1, 1, 1};
    const auto user_arg = std::bit_cast<ControllerSupportArgNew>(user_bytes);

    private_bytes[0xD] = 0x10;
    const auto pair_only = ConvertToFrontendParameters(
        std::bit_cast<ControllerSupportArgPrivate>(private_bytes), user_arg.header, false, {}, {});
    CHECK(pair_only.min_players == 1);
    CHECK(pair_only.max_players == 1);
    CHECK_FALSE(pair_only.enable_single_mode);
    CHECK(pair_only.allow_joycon_2_pair);
    CHECK(pair_only.AllowsJoyDual());
    CHECK_FALSE(pair_only.allow_dual_joycons);
    CHECK_FALSE(pair_only.allow_pro_controller);

    private_bytes[0xD] = 0;
    private_bytes[0xC] = 0x7;
    const auto legacy = ConvertToFrontendParameters(
        std::bit_cast<ControllerSupportArgPrivate>(private_bytes), user_arg.header, false, {}, {});
    CHECK_FALSE(legacy.allow_joycon_2_pair);
    CHECK(legacy.allow_dual_joycons);
    CHECK(legacy.allow_pro_controller);
    CHECK(legacy.allow_handheld);
}

TEST_CASE("A Joy-Con 2 pair request keeps the JoyDual layout and two connected sides",
          "[hid][npad]") {
    using namespace Service::HID;
    using Core::HID::NpadIdType;
    using Core::HID::NpadStyleIndex;
    using Core::HID::NpadStyleSet;

    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    kernel.Initialize();
    SCOPE_EXIT {
        system.CoreTiming().ClearPendingEvents();
        kernel.Shutdown();
        kernel.SetCurrentEmuThread(nullptr);
        kernel.UnregisterKernelObject(&bootstrap);
    };

    constexpr u64 aruid = 1;
    constexpr auto player = NpadIdType::Player1;
    Service::KernelHelpers::ServiceContext service_context{system, "joycon2-test"};
    auto applet_resource = std::make_shared<AppletResource>(system);
    std::recursive_mutex shared_mutex;
    NPad npad{system.HIDCore(), service_context};
    npad.SetNpadExternals(applet_resource, &shared_mutex, std::make_shared<HandheldConfig>(),
                          nullptr, nullptr, nullptr);
    REQUIRE(applet_resource->RegisterAppletResourceUserId(aruid, true).IsSuccess());
    REQUIRE(applet_resource->CreateAppletResource(aruid).IsSuccess());
    REQUIRE(npad.RegisterAppletResourceUserId(aruid).IsSuccess());
    REQUIRE(npad.ActivateNpadResource(aruid).IsSuccess());
    REQUIRE(npad.Activate().IsSuccess());
    REQUIRE(npad.Activate(aruid).IsSuccess());
    applet_resource->EnablePadInput(aruid, true);

    SharedMemoryFormat* shared_memory{};
    REQUIRE(applet_resource->GetSharedMemoryFormat(&shared_memory, aruid).IsSuccess());
    REQUIRE(shared_memory != nullptr);
    auto& state = shared_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;
    auto* controller = system.HIDCore().GetEmulatedController(player);
    controller->Disconnect();

    SECTION("A connected Fullkey can supply the pair") {
        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::Fullkey).IsSuccess());
        controller->SetNpadStyleIndex(NpadStyleIndex::Fullkey);
        controller->Connect();
        REQUIRE(controller->IsConnected());
        REQUIRE(state.style_tag.raw == NpadStyleSet::Fullkey);

        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::JoyDual2).IsSuccess());
        NpadStyleSet guest_request{};
        REQUIRE(npad.GetSupportedNpadStyleSet(kernel, aruid, guest_request).IsSuccess());
        CHECK(guest_request == NpadStyleSet::JoyDual2);
        REQUIRE(controller->IsConnected());
        CHECK(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
        CHECK(state.style_tag.raw == (NpadStyleSet::JoyDual | NpadStyleSet::JoyDual2));
        CHECK(state.joy_dual_lifo.ReadCurrentEntry().state.connection_status.raw == 0x15);
    }

    SECTION("An already configured pair tracks the requested tag without changing layout") {
        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::JoyDual).IsSuccess());
        controller->EnableConfiguration();
        controller->SetNpadStyleIndex(NpadStyleIndex::JoyconDual);
        controller->Connect(true);
        controller->DisableConfiguration();
        REQUIRE(controller->IsConnected());
        REQUIRE(state.style_tag.raw == NpadStyleSet::JoyDual);

        Kernel::KReadableEvent* style_event{};
        REQUIRE(npad.AcquireNpadStyleSetUpdateEventHandle(kernel, aruid, &style_event, player)
                    .IsSuccess());
        REQUIRE(style_event != nullptr);
        const auto is_style_event_signaled = [&] {
            Kernel::KScopedSchedulerLock lock{kernel};
            return style_event->IsSignaled(kernel);
        };
        REQUIRE(style_event->Clear(kernel).IsSuccess());
        const auto sample = state.joy_dual_lifo.ReadCurrentEntry().state.sampling_number;

        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::JoyDual2).IsSuccess());
        CHECK(is_style_event_signaled());
        CHECK(state.style_tag.raw == (NpadStyleSet::JoyDual | NpadStyleSet::JoyDual2));
        CHECK(state.joy_dual_lifo.ReadCurrentEntry().state.sampling_number == sample + 1);
        REQUIRE(style_event->Clear(kernel).IsSuccess());

        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::JoyDual2).IsSuccess());
        CHECK_FALSE(is_style_event_signaled());
        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::All).IsSuccess());
        CHECK(is_style_event_signaled());
        CHECK(state.style_tag.raw == NpadStyleSet::JoyDual);
        CHECK(state.joy_dual_lifo.ReadCurrentEntry().state.connection_status.raw == 0x15);
        CHECK(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
        CHECK(controller->IsConnected());
    }

    SECTION("A one-sided pair is completed only when takeover is accepted") {
        REQUIRE(npad.SetSupportedNpadStyleSet(
                         kernel, aruid, NpadStyleSet::JoyLeft | NpadStyleSet::JoyDual2)
                    .IsSuccess());
        controller->EnableConfiguration();
        controller->SetNpadStyleIndex(NpadStyleIndex::JoyconDual);
        controller->DisableConfiguration();
        controller->SetNpadStyleIndex(NpadStyleIndex::JoyconLeft);
        controller->Connect();
        auto new_id = player;
        npad.SetNpadMode(kernel, aruid, new_id, player, NpadJoyDeviceType::Left,
                         NpadJoyAssignmentMode::Dual);
        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::JoyDual2).IsSuccess());
        REQUIRE(controller->IsConnected());
        REQUIRE(controller->GetNpadStyleIndex() == NpadStyleIndex::JoyconDual);
        REQUIRE(state.style_tag.raw == NpadStyleSet::JoyDual);

        const Core::Frontend::DefaultControllerApplet frontend{system.HIDCore()};
        bool accepted = false;
        const auto complete_takeover = [&](bool success) {
            accepted = success && npad.CompleteJoyDualPairsForTakeover(kernel, aruid);
        };
        complete_takeover(false);
        CHECK_FALSE(accepted);
        CHECK(controller->IsConnected());
        CHECK(state.style_tag.raw == NpadStyleSet::JoyDual);

        frontend.ReconfigureControllers(complete_takeover,
                                        {.min_players = 1,
                                         .max_players = 1,
                                         .keep_controllers_connected = true,
                                         .allow_joycon_2_pair = true});
        CHECK(accepted);
        CHECK(controller->IsConnected());
        CHECK(state.style_tag.raw == (NpadStyleSet::JoyDual | NpadStyleSet::JoyDual2));
    }

    SECTION("Takeover publishes a connected pair for a caller not yet sampled") {
        constexpr u64 next_aruid = 2;
        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, aruid, NpadStyleSet::JoyDual2).IsSuccess());
        controller->EnableConfiguration();
        controller->SetNpadStyleIndex(NpadStyleIndex::JoyconDual);
        controller->Connect(true);
        controller->DisableConfiguration();
        REQUIRE(controller->IsConnected());

        REQUIRE(applet_resource->RegisterAppletResourceUserId(next_aruid, false).IsSuccess());
        REQUIRE(applet_resource->CreateAppletResource(next_aruid).IsSuccess());
        REQUIRE(npad.RegisterAppletResourceUserId(next_aruid).IsSuccess());
        REQUIRE(npad.ActivateNpadResource(next_aruid).IsSuccess());
        REQUIRE(npad.Activate(next_aruid).IsSuccess());
        REQUIRE(npad.SetSupportedNpadStyleSet(kernel, next_aruid, NpadStyleSet::JoyDual2)
                    .IsSuccess());

        SharedMemoryFormat* next_memory{};
        REQUIRE(applet_resource->GetSharedMemoryFormat(&next_memory, next_aruid).IsSuccess());
        REQUIRE(next_memory != nullptr);
        const auto& next_state = next_memory->npad.npad_entry[NpadIdTypeToIndex(player)].internal_state;
        REQUIRE(next_state.style_tag.raw == NpadStyleSet::None);
        REQUIRE(npad.CompleteJoyDualPairsForTakeover(kernel, next_aruid));
        CHECK(next_state.style_tag.raw == (NpadStyleSet::JoyDual | NpadStyleSet::JoyDual2));
        CHECK(controller->IsConnected());
    }
}
