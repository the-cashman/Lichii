// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/common_funcs.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/core_timing.h"
#include "core/file_sys/content_archive.h"
#include "core/file_sys/fssystem/fssystem_nca_header.h"
#include "core/file_sys/nca_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/ipc.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_scoped_resource_reservation.h"
#include "core/hle/kernel/k_server_session.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/kernel/kernel.h"
#include "core/hle/service/am/am_types.h"
#include "core/hle/service/am/applet_manager.h"
#include "core/hle/service/am/process_creation.h"
#include "core/hle/service/am/service/application_creator.h"
#include "core/hle/service/am/service/storage.h"
#include "core/hle/service/am/window_system.h"
#include "core/hle/service/ns/application_manager_interface.h"
#include "core/hle/service/ns/game_list_applications.h"
#include "core/hle/service/os/process.h"
#include "core/hle/service/server_manager.h"
#include "core/loader/deconstructed_rom_directory.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"

using Service::AM::AppletProgramId;
using Service::AM::IsAppletProgramId;

namespace {

template <typename T>
void Put(std::vector<u8>& out, size_t offset, const T& value) {
    if (out.size() < offset + sizeof(T)) {
        out.resize(offset + sizeof(T));
    }
    std::memcpy(out.data() + offset, &value, sizeof(T));
}

// An NPDM with its ACID at 0x100 and its ACI0 after it, in the Switch 1 or the Switch 2 layout.
std::vector<u8> MakeNpdm(bool switch2, u64 program_id = 0) {
    const u32 shift = switch2 ? 0x100 : 0;
    std::vector<u8> bytes(0x480 + shift);
    std::memcpy(bytes.data(), "META", 4);
    Put(bytes, 0x70, u32{0x400 + shift});
    Put(bytes, 0x74, u32{0x40});
    Put(bytes, 0x78, u32{0x100});
    Put(bytes, 0x7C, u32{0x240 + shift});
    std::memcpy(bytes.data() + 0x300 + shift, "ACID", 4);
    Put(bytes, 0x320 + shift, u32{0x240 + shift});
    Put(bytes, 0x324 + shift, u32{0x2C});
    std::memcpy(bytes.data() + 0x400 + shift, "ACI0", 4);
    Put(bytes, 0x420 + shift, u32{0x40});
    Put(bytes, 0x424 + shift, u32{0x1C});
    Put(bytes, 0x430 + shift, u32{0x60});
    Put(bytes, 0x434 + shift, u32{8});
    Put(bytes, 0x410 + shift, program_id);
    return bytes;
}

// An ExeFS partition holding main and the NPDM.
std::vector<u8> MakeExeFS(bool switch2, u64 program_id) {
    const std::vector<std::pair<std::string, std::vector<u8>>> files{
        {"main", std::vector<u8>(0x10)}, {"main.npdm", MakeNpdm(switch2, program_id)}};
    std::vector<u8> exefs;
    Put(exefs, 0, Common::MakeMagic('P', 'F', 'S', '0'));
    Put(exefs, 4, u32{2});
    Put(exefs, 8, u32{16});
    u64 offset = 0;
    u32 name_offset = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        Put(exefs, 0x10 + i * 0x18, offset);
        Put(exefs, 0x10 + i * 0x18 + 8, u64{files[i].second.size()});
        Put(exefs, 0x10 + i * 0x18 + 0x10, name_offset);
        offset += files[i].second.size();
        name_offset += static_cast<u32>(files[i].first.size() + 1);
    }
    exefs.resize(0x40);
    const std::string strtab{"main\0main.npdm\0", 16};
    exefs.insert(exefs.end(), strtab.begin(), strtab.end());
    for (const auto& file : files) {
        exefs.insert(exefs.end(), file.second.begin(), file.second.end());
    }
    return exefs;
}

// A decrypted program NCA whose ExeFS holds main and the NPDM. An update also gets a patch RomFS
// section, which makes it unreadable without a base.
FileSys::VirtualFile MakeProgramNca(u64 title_id, bool switch2, bool update, u64 program_id = 0) {
    using namespace FileSys;
    const auto exefs = MakeExeFS(switch2, program_id);

    NcaHeader header{};
    header.magic = NcaHeader::MagicDecrypted;
    header.content_type = NcaHeader::ContentType::Program;
    header.program_id = title_id;
    header.sdk_addon_version = 0x000C0000;
    header.fs_info[0].start_sector = 6;
    header.fs_info[0].end_sector = 6 + static_cast<u32>((exefs.size() + 0x1FF) / 0x200);
    NcaFsHeader fs{};
    fs.version = 2;
    fs.fs_type = NcaFsHeader::FsType::PartitionFs;
    fs.hash_type = NcaFsHeader::HashType::None;
    fs.encryption_type = NcaFsHeader::EncryptionType::None;
    std::vector<u8> bytes(0xC00);
    Put(bytes, NcaHeader::Size, fs);
    u32 end_sector = header.fs_info[0].end_sector;
    if (update) {
        header.fs_info[1].start_sector = end_sector;
        header.fs_info[1].end_sector = ++end_sector;
        fs.fs_type = NcaFsHeader::FsType::RomFs;
        fs.encryption_type = NcaFsHeader::EncryptionType::AesCtrEx;
        Put(bytes, NcaHeader::Size + sizeof(fs), fs);
    }
    Put(bytes, 0, header);
    bytes.insert(bytes.end(), exefs.begin(), exefs.end());
    bytes.resize(size_t{end_sector} * 0x200);
    return std::make_shared<FileSys::VectorVfsFile>(std::move(bytes), "program.nca");
}

FileSys::VirtualDir MakeHomeExeFS(bool switch2, u64 title_id, FileSys::PoolPartition pool) {
    const u32 shift = switch2 ? 0x100 : 0;
    auto npdm = MakeNpdm(switch2);
    Put(npdm, 0xC, u8{7});
    Put(npdm, 0xE, u8{0x2C});
    Put(npdm, 0x1C, u32{0x4000});
    Put(npdm, 0x30C + shift, static_cast<u32>(pool) << 2);
    Put(npdm, 0x410 + shift, title_id);
    Put(npdm, 0x460 + shift, u32{0x030043F7});
    Put(npdm, 0x464 + shift, u32{0xFFFFFFFF});

    std::vector<u8> main(0x130);
    Put(main, 0, Common::MakeMagic('N', 'S', 'O', '0'));
    for (u32 segment = 0; segment < 3; ++segment) {
        Put(main, 0x10 + segment * 0x10, 0x100U + segment * 0x10);
        Put(main, 0x14 + segment * 0x10, segment * 0x1000);
        Put(main, 0x18 + segment * 0x10, 0x10U);
        Put(main, 0x60 + segment * 4, 0x10U);
    }
    Put(main, 0x100, u32{0x14000000});

    return std::make_shared<FileSys::VectorVfsDirectory>(std::vector<FileSys::VirtualFile>{
        std::make_shared<FileSys::VectorVfsFile>(std::move(npdm), "main.npdm"),
        std::make_shared<FileSys::VectorVfsFile>(std::move(main), "main"),
    });
}

class CountingContentProvider final : public FileSys::ManualContentProvider {
public:
    FileSys::VirtualFile GetEntryRaw(u64 title_id,
                                     FileSys::ContentRecordType type) const override {
        ++lookups;
        return ManualContentProvider::GetEntryRaw(title_id, type);
    }

    mutable size_t lookups{};
};

} // namespace

TEST_CASE("Applet program ids cover the HOME Menu, overlayDisp and the LLE applets only",
          "[core][am][home_menu]") {
    CHECK(IsAppletProgramId(static_cast<u64>(AppletProgramId::QLaunch)));
    CHECK(IsAppletProgramId(static_cast<u64>(AppletProgramId::OverlayDisplay)));
    CHECK(IsAppletProgramId(static_cast<u64>(AppletProgramId::Starter)));
    CHECK(IsAppletProgramId(static_cast<u64>(AppletProgramId::MaxProgramId)));
    CHECK_FALSE(IsAppletProgramId(0x0100000000000FFFULL));
    CHECK_FALSE(IsAppletProgramId(0x0100000000002000ULL));
    CHECK_FALSE(IsAppletProgramId(0x0100152000022000ULL));
    CHECK_FALSE(IsAppletProgramId(0x0400C3F00006E000ULL));
}

TEST_CASE("A HOME Menu launch in a new session reaches the frontend that can boot it",
          "[core][am][home_menu]") {
    ScopedSystemTestContext environment;
    Core::System system;
    constexpr u64 Switch2Title = 0x0400C3F00006E000ULL;

    CHECK_FALSE(system.LaunchInNewSession({.program_id = Switch2Title}));

    std::optional<u64> launched;
    system.RegisterLaunchInNewSessionCallback(
        [&](Core::System::NewSessionLaunch launch) { launched = launch.program_id; });
    CHECK(system.LaunchInNewSession({.program_id = Switch2Title}));
    CHECK(launched == Switch2Title);
}

TEST_CASE("An installed Switch 2 update is detected without its base RomFS",
          "[core][am][home_menu]") {
    constexpr u64 Title = 0x0400C3F00006E000ULL;
    const bool switch2_update = GENERATE(true, false);
    ScopedSystemTestContext environment;
    Core::System system;
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    FileSys::ManualContentProvider installed;
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program, Title,
                       MakeProgramNca(Title, !switch2_update, false));
    installed.AddEntry(FileSys::TitleType::Update, FileSys::ContentRecordType::Program,
                       FileSys::GetUpdateTitleID(Title),
                       MakeProgramNca(FileSys::GetUpdateTitleID(Title), switch2_update, true));
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &installed);

    CHECK(Service::AM::IsSwitch2Application(system, Title) == switch2_update);
}

TEST_CASE("A Switch 2 Edition update boots and lists its Switch 1 base as Switch 2",
          "[core][file_sys][switch2]") {
    // Metroid Prime 4: Beyond, whose Switch 2 Edition update declares the 04 program.
    constexpr u64 Base = 0x010019A01E2F2000ULL;
    constexpr u64 Edition = 0x040019A01E2F2000ULL;
    const auto update_id = FileSys::GetUpdateTitleID(Base);
    ScopedSystemTestContext environment;
    Core::System system;
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    FileSys::ManualContentProvider installed;
    const auto base = MakeProgramNca(Base, false, false, Base);
    installed.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program, Base,
                       base);
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &installed);
    const FileSys::PatchManager patch{Base, system.GetFileSystemController(),
                                      system.GetContentProvider()};

    CHECK_FALSE(Core::FindSwitch2Program(system, base, Base, 0));
    CHECK(patch.GetSwitch2ProgramId(Edition) == Edition);

    const bool switch2_update = GENERATE(true, false);
    installed.AddEntry(FileSys::TitleType::Update, FileSys::ContentRecordType::Program, update_id,
                       MakeProgramNca(update_id, switch2_update, true,
                                      switch2_update ? Edition : Base));

    const auto expected = switch2_update ? std::optional{Edition} : std::nullopt;
    CHECK(Core::FindSwitch2Program(system, base, Base, 0) == expected);
    CHECK(patch.GetSwitch2ProgramId(std::nullopt) == expected);
    CHECK_FALSE(Core::FindSwitch2Program(base, Base, 0));
    CHECK(Service::AM::IsSwitch2Application(system, Base) == switch2_update);
    // An extracted NSP boots its own ExeFS, not the update's.
    const auto extracted =
        std::make_shared<FileSys::VectorVfsFile>(MakeExeFS(false, Base), "extracted.nsp");
    CHECK_FALSE(Core::FindSwitch2Program(system, extracted, Base, 0));

    Settings::values.disabled_addons[Base] = {"Update"};
    SCOPE_EXIT {
        Settings::values.disabled_addons.erase(Base);
    };
    CHECK_FALSE(Core::FindSwitch2Program(system, base, Base, 0));
    CHECK_FALSE(Service::AM::IsSwitch2Application(system, Base));
}

TEST_CASE("HOME forwards an application only after Start through its CMIF accessor",
          "[core][am][home_menu]") {
    using namespace FileSys;
    constexpr u64 NativeHome = 0x0400000000001000ULL;
    constexpr u64 Forwarder = 0x0400486024DEC000ULL;
    ScopedSystemTestContext environment;
    ManualContentProvider provider;
    Core::System system;
    REQUIRE(system.Initialize());
    provider.ReplaceApplicationPaths({{Forwarder, "forwarder.nup"}});
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &provider);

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

    auto [selection, loader] = Loader::AppLoader_DeconstructedRomDirectory::CreateNativeHomeExecutable(
        MakeHomeExeFS(true, NativeHome, PoolPartition::System));
    REQUIRE(selection == Loader::ResultStatus::Success);
    Service::Process process{system};
    Loader::ResultStatus load{};
    REQUIRE(process.Initialize(*loader, load));
    auto* const owner = process.GetHandle();
    Kernel::KScopedResourceReservation reservation{
        kernel, owner, Kernel::LimitableResource::ThreadCountMax};
    REQUIRE(reservation.Succeeded());
    auto* const client = Kernel::KThread::Create(kernel);
    REQUIRE(client != nullptr);
    REQUIRE(Kernel::KThread::InitializeUserThread(system, client, {}, 0, {}, 44, 0, owner)
                .IsSuccess());
    reservation.Commit();
    Kernel::KThread::Register(kernel, client);
    SCOPE_EXIT {
        kernel.GlobalSchedulerContext().RemoveThread(client);
        client->Close(kernel);
    };

    Service::AM::WindowSystem window{system};
    Service::ServerManager server{system};
    server.SkipLoop();
    auto manager = std::make_shared<Service::SessionRequestManager>(kernel, server);
    manager->SetSessionHandler(std::make_shared<Service::AM::IApplicationCreator>(system, window));
    manager->ConvertToDomain();
    Kernel::KServerSession session{kernel};
    auto& memory = owner->GetMemory();
    const auto tls = client->GetTlsAddress();
    const auto request = [&](u32 object, u32 command, std::span<const u32> raw = {},
                             u32 input_object = 0) {
        std::array<u32_le, IPC::COMMAND_BUFFER_LENGTH> words{};
        IPC::CommandHeader header{};
        header.type.Assign(IPC::CommandType::Request);
        header.data_size.Assign(static_cast<u32>(12 + raw.size() + (input_object != 0)));
        std::memcpy(words.data(), &header, sizeof(header));
        IPC::DomainMessageHeader domain{};
        domain.command.Assign(IPC::DomainMessageHeader::CommandType::SendMessage);
        domain.input_object_count.Assign(input_object != 0);
        domain.size.Assign(static_cast<u32>((4 + raw.size()) * sizeof(u32)));
        domain.object_id = object;
        std::memcpy(words.data() + 4, &domain, sizeof(domain));
        words[8] = 0x49434653;
        words[10] = command;
        std::copy(raw.begin(), raw.end(), words.begin() + 12);
        if (input_object != 0) {
            words[12 + raw.size()] = input_object;
        }
        memory.WriteBlock(tls, words.data(), sizeof(words));
        Service::HLERequestContext ctx{kernel, memory, &session, client};
        ctx.SetSessionRequestManager(manager);
        REQUIRE(ctx.PopulateFromIncomingCommandBuffer(words.data()).IsSuccess());
        REQUIRE(manager->CompleteSyncRequest(&session, ctx).IsSuccess());
        REQUIRE(ctx.WriteToOutgoingCommandBuffer().IsSuccess());
        memory.ReadBlock(tls, words.data(), sizeof(words));
        REQUIRE(words[8] == 0x4f434653);
        return words;
    };

    std::vector<u64> launches;
    std::vector<std::vector<u8>> launch_parameters;
    std::function<void()> reject_launch;
    const std::array id{static_cast<u32>(Forwarder), static_cast<u32>(Forwarder >> 32)};
    const auto create = [&](std::span<const u32> title) {
        const auto reply = request(1, 0, title);
        REQUIRE(reply[10] == ResultSuccess.raw);
        const u32 accessor = reply[12];
        REQUIRE(accessor > 1);
        REQUIRE_FALSE(manager->DomainHandler(accessor - 1).expired());
        return accessor;
    };
    const u32 accessor = create(id);
    CHECK(launches.empty());
    const auto app_id = request(accessor, 120);
    CHECK(app_id[10] == ResultSuccess.raw);
    CHECK(app_id[12] == id[0]);
    CHECK(app_id[13] == id[1]);
    CHECK(request(accessor, 20)[10] == ResultSuccess.raw);
    CHECK(launches.empty());
    CHECK(request(accessor, 10)[10] != ResultSuccess.raw);
    const std::vector<u8> account_parameter{0x1b, 0x27};
    const auto storage = manager->AppendDomainHandler(
        std::make_shared<Service::AM::IStorage>(system, std::vector<u8>{account_parameter}));
    const std::array account_kind{static_cast<u32>(Service::AM::LaunchParameterKind::AccountPreselectedUser)};
    CHECK(request(accessor, 121, account_kind, static_cast<u32>(storage))[10] ==
          ResultSuccess.raw);
    system.RegisterLaunchInNewSessionCallback([&](Core::System::NewSessionLaunch launch) {
        launches.push_back(launch.program_id);
        launch_parameters = std::move(launch.preselected_user_parameters);
        reject_launch = std::move(launch.on_rejected);
    });
    CHECK(request(accessor, 10)[10] == ResultSuccess.raw);
    CHECK(request(accessor, 10)[10] == ResultSuccess.raw);
    CHECK(request(accessor, 20)[10] == ResultSuccess.raw);
    CHECK(launches == std::vector<u64>{Forwarder});
    REQUIRE(launch_parameters.size() == 1);
    CHECK(launch_parameters.front() == account_parameter);
    REQUIRE(reject_launch);
    reject_launch();
    CHECK(request(accessor, 1)[12] == 1);
    CHECK(request(accessor, 30)[10] == ResultUnknown.raw);
    CHECK(request(accessor, 10)[10] != ResultSuccess.raw);

    const u32 cancelled = create(id);
    CHECK(request(cancelled, 25)[10] == ResultSuccess.raw);
    CHECK(request(cancelled, 1)[12] == 1);
    CHECK(request(cancelled, 10)[10] != ResultSuccess.raw);
    CHECK(launches == std::vector<u64>{Forwarder});
}

TEST_CASE("A HOME account parameter identifies a selected user only with a valid payload",
          "[core][am][home_menu]") {
    const Common::UUID uid{std::array<u8, 16>{1, 2, 3}};
    std::vector<u8> parameter(0x88);
    Put(parameter, 0, u32_le{0xC79497CA});
    Put(parameter, 4, u32_le{1});
    Put(parameter, 8, uid);
    CHECK(Service::AM::ReadPreselectedUser(parameter) == uid);
    CHECK_FALSE(Service::AM::ReadPreselectedUser(std::span{parameter}.first(0x18)));
    Put(parameter, 4, u32_le{0});
    CHECK_FALSE(Service::AM::ReadPreselectedUser(parameter));
    Put(parameter, 4, u32_le{1});
    Put(parameter, 8, Common::UUID{});
    CHECK_FALSE(Service::AM::ReadPreselectedUser(parameter));
}

TEST_CASE("The HOME Menu lists game list applications next to installed ones",
          "[core][ns][home_menu]") {
    ScopedSystemTestContext environment;
    Core::System system;
    REQUIRE(system.Initialize());
    std::optional<Kernel::KThread> thread;
    thread.emplace(system.Kernel());
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*thread, nullptr).IsSuccess());
    system.Kernel().SetCurrentEmuThread(&*thread);
    system.Kernel().Initialize();

    constexpr u64 Installed = 0x0100152000022000ULL;
    constexpr u64 InstalledSubProgram = 0x0100152000022001ULL;
    constexpr u64 Switch2Game = 0x0400C3F00006E000ULL;
    constexpr u64 Switch2Edition = 0x04004D300C5AE001ULL;

    FileSys::ManualContentProvider provider;
    const auto file = std::make_shared<FileSys::VectorVfsFile>();
    provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                      Installed, file);
    provider.AddEntry(FileSys::TitleType::Application, FileSys::ContentRecordType::Program,
                      InstalledSubProgram, file);
    provider.ReplaceApplicationPaths({{Installed, "installed.nsp"},
                                      {Switch2Game, "first.nup"},
                                      {Switch2Edition, "edition.nx"}});
    system.SetContentProvider(std::make_unique<FileSys::ContentProviderUnion>());
    system.RegisterContentProvider(FileSys::ContentProviderUnionSlot::FrontendManual, &provider);

    CHECK(Service::NS::GetGameListApplicationPath(system, Switch2Game) == "first.nup");
    CHECK_FALSE(Service::NS::GetGameListApplicationPath(system, 0x0400000000000000ULL));

    std::vector<u64> listed;
    {
        Service::NS::IApplicationManagerInterface ns{system};
        std::array<Service::NS::ApplicationRecord, 8> records{};
        s32 count{};
        REQUIRE(ns.ListApplicationRecord(std::span<Service::NS::ApplicationRecord>{records}, &count, 0).IsSuccess());
        for (s32 i = 0; i < count; ++i) {
            listed.push_back(records[i].application_id);
        }
    }
    std::ranges::sort(listed);
    CHECK(listed == std::vector<u64>{Installed, Switch2Edition, Switch2Game});

    FileSys::GameListApplicationPaths next_scan{{Switch2Edition, "moved.nx"}};
    provider.ClearAllEntries();
    CHECK(Service::NS::GetGameListApplicationPath(system, Switch2Game) == "first.nup");
    CHECK(Service::NS::GetGameListApplicationPath(system, Switch2Edition) == "edition.nx");
    provider.ReplaceApplicationPaths(std::move(next_scan));
    CHECK_FALSE(Service::NS::GetGameListApplicationPath(system, Switch2Game));
    CHECK(Service::NS::GetGameListApplicationPath(system, Switch2Edition) == "moved.nx");

    system.CoreTiming().ClearPendingEvents();
    system.ShutdownMainProcess();
    system.Kernel().SetCurrentEmuThread(nullptr);
    system.Kernel().UnregisterKernelObject(&*thread);
    thread.reset();
}

TEST_CASE("The native HOME executable ignores a conflicting shared update",
          "[core][loader][native_home_exact_exefs]") {
    using namespace FileSys;
    using Loader::AppLoader_DeconstructedRomDirectory;
    using Loader::ResultStatus;
    constexpr u64 NativeHome = 0x0400000000001000ULL;
    auto selected = MakeHomeExeFS(true, NativeHome, PoolPartition::System);

    ScopedSystemTestContext environment;
    CountingContentProvider shared;
    Core::System system;
    REQUIRE(system.Initialize());
    const auto update_id = GetUpdateTitleID(NativeHome);
    shared.AddEntry(TitleType::Update, ContentRecordType::Program, update_id,
                    MakeProgramNca(update_id, false, false));
    system.RegisterContentProvider(ContentProviderUnionSlot::FrontendManual, &shared);

    const PatchManager patches{NativeHome, system.GetFileSystemController(),
                               system.GetContentProvider()};
    const auto replacement = patches.PatchExeFS(selected);
    REQUIRE(replacement != nullptr);
    ProgramMetadata conflicting;
    REQUIRE(conflicting.Load(replacement->GetFile("main.npdm")) == ResultStatus::Success);
    REQUIRE_FALSE(conflicting.IsSwitch2());
    REQUIRE(shared.lookups > 0);
    shared.lookups = 0;

    auto [selection, loader] =
        AppLoader_DeconstructedRomDirectory::CreateNativeHomeExecutable(selected);
    REQUIRE(selection == ResultStatus::Success);
    REQUIRE(loader != nullptr);
    u64 selected_id{};
    REQUIRE(loader->ReadProgramId(selected_id) == ResultStatus::Success);
    CHECK(selected_id == NativeHome);
    REQUIRE(selected->DeleteFile("main.npdm"));
    REQUIRE(selected->DeleteFile("main"));
    selected.reset();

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

    Service::Process process{system};
    ResultStatus load{};
    REQUIRE(process.Initialize(*loader, load));
    CHECK(load == ResultStatus::Success);
    REQUIRE(process.GetHandle() != nullptr);
    CHECK(process.GetProgramId() == NativeHome);
    CHECK(process.GetHandle()->IsSwitch2());
    CHECK_FALSE(process.GetHandle()->IsApplication());
    CHECK(process.GetHandle()->GetMemory().Read32(
              GetInteger(process.GetHandle()->GetEntryPoint())) == 0x14000000);
    CHECK(shared.lookups == 0);
}

TEST_CASE("Native HOME executable selection rejects mismatched NPDM",
          "[core][loader][native_home_exact_exefs]") {
    using FileSys::PoolPartition;
    using Loader::AppLoader_DeconstructedRomDirectory;
    using Loader::ResultStatus;
    constexpr u64 NativeHome = 0x0400000000001000ULL;
    const auto exefs = GENERATE(MakeHomeExeFS(false, NativeHome, PoolPartition::System),
                                MakeHomeExeFS(true, 0x0100000000001000ULL, PoolPartition::System),
                                MakeHomeExeFS(true, NativeHome, PoolPartition::Application),
                                MakeHomeExeFS(true, NativeHome, static_cast<PoolPartition>(4)));
    const auto [status, loader] =
        AppLoader_DeconstructedRomDirectory::CreateNativeHomeExecutable(exefs);
    CHECK(status == ResultStatus::ErrorNativeHomeProgramMismatch);
    CHECK(loader == nullptr);
}
