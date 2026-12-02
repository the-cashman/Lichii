// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>

#include <catch2/catch_test_macros.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_readable_event.h"
#include "core/hle/kernel/k_scheduler.h"
#include "core/hle/service/acc/acc.h"
#include "core/hle/service/acc/errors.h"
#include "core/hle/service/acc/profile_manager.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/service.h"
#include "tests/audio_core/sysmix_test_context.h"

#ifdef _WIN32
#undef GetObject
#endif

// A profile without a Nextendo account has no network service account. The licence context the
// game waits on is done at once and reports that, rather than an event that never fires.
TEST_CASE("acc licence kind context without a network service account", "[core][acc]") {
    const bool nextendo = Settings::values.nextendo_enabled.GetValue();
    Settings::values.nextendo_enabled.SetValue(false);
    SCOPE_EXIT {
        Settings::values.nextendo_enabled.SetValue(nextendo);
    };
    SysmixTests::Context context;
    auto& kernel = context.system.Kernel();
    auto& handles = context.process->GetHandleTable();
    REQUIRE(handles.Initialize(kernel, 16).IsSuccess());
    SCOPE_EXIT {
        handles.Finalize(kernel);
    };
    Kernel::KThread client{kernel};
    Kernel::KAutoObject::Create(&client);
    REQUIRE(Kernel::KThread::InitializeDummyThread(context.system, &client, &*context.process)
                .IsSuccess());
    SCOPE_EXIT {
        context.process->UnregisterThread(kernel, &client);
        context.process->Close(kernel);
        kernel.UnregisterKernelObject(&client);
    };

    Service::ServerManager server{context.system};
    server.SkipLoop();
    const auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    auto acc = std::make_shared<Service::Account::Module::Interface>(
        std::make_shared<Service::Account::Module>(),
        std::make_shared<Service::Account::ProfileManager>(
            Service::Account::ProfileStorage::Scratch),
        context.system, "acc:u0");
    manager->SetSessionHandler(std::shared_ptr<Service::ServiceFrameworkBase>{acc});
    manager->ConvertToDomain();

    using Reply = std::array<u32, IPC::COMMAND_BUFFER_LENGTH>;
    const auto call = [&](u32 id, u32 command, std::span<const u32> raw, const auto& invoke) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(16);
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::DomainMessageHeader domain{};
        domain.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
        domain.size.Assign(16 + static_cast<u32>(raw.size() * sizeof(u32)));
        domain.object_id = id;
        std::memcpy(words.data() + 4, &domain, sizeof(domain));
        words[8] = Common::MakeMagic('S', 'F', 'C', 'I');
        words[10] = command;
        std::copy(raw.begin(), raw.end(), words.begin() + 12);

        Service::HLERequestContext request{kernel, context.Memory(), nullptr, &client};
        request.SetSessionRequestManager(manager);
        REQUIRE(request.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        invoke(request);
        REQUIRE(request.WriteToOutgoingCommandBuffer().IsSuccess());
        Reply reply{};
        std::copy_n(request.CommandBuffer(), reply.size(), reply.begin());
        REQUIRE(reply[8] == Common::MakeMagic('S', 'F', 'C', 'O'));
        return reply;
    };
    const auto handler = [&](u32 id) {
        return std::static_pointer_cast<Service::ServiceFrameworkBase>(
            manager->DomainHandler(id - 1).lock());
    };
    const auto invoke_on = [&](u32 id) {
        return [service = handler(id)](Service::HLERequestContext& request) {
            service->InvokeRequest(request);
        };
    };

    const std::array<u32, 4> uid{1, 2, 3, 4};
    const Reply baas = call(1, 101, uid, [&](Service::HLERequestContext& request) {
        acc->GetBaasAccountManagerForApplication(request);
    });
    REQUIRE(baas[10] == ResultSuccess.raw);
    REQUIRE(manager->DomainHandlerCount() == 2);

    const Reply licence = call(2, 170, {}, invoke_on(2));
    REQUIRE(licence[10] == ResultSuccess.raw);
    REQUIRE(manager->DomainHandlerCount() == 3);

    const Reply event_reply = call(3, 0, {}, invoke_on(3));
    REQUIRE(event_reply[10] == ResultSuccess.raw);
    auto event = handles.GetObject<Kernel::KReadableEvent>(kernel, event_reply[3]);
    REQUIRE(event.IsNotNull());
    {
        Kernel::KScopedSchedulerLock lock{kernel};
        CHECK(event->IsSignaled(kernel));
    }
    const Reply done = call(3, 2, {}, invoke_on(3));
    CHECK(done[10] == ResultSuccess.raw);
    CHECK((done[12] & 0xff) == 1);
    CHECK(call(3, 3, {}, invoke_on(3))[10] ==
          Service::Account::ResultNetworkServiceAccountRegistrationRequired.raw);
    const Reply kind = call(3, 100, {}, invoke_on(3));
    CHECK(kind[10] == ResultSuccess.raw);
    CHECK(kind[12] == 0);
}
