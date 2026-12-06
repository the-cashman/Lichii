// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/file_sys/registered_cache.h"
#include "core/file_sys/vfs/vfs_vector.h"
#include "core/hle/service/am/am_types.h"
#include "core/hle/service/am/applet_system_data.h"
#include "core/hle/service/am/frontend/applet_error.h"
#include "core/hle/service/filesystem/filesystem.h"
#include "tests/core/system_test_context.h"

namespace {

constexpr u64 ErrorMessage = 0x0100000000000801;
constexpr u64 ControllerIcon = 0x010000000000081E;
constexpr auto ErrorApplet = static_cast<u64>(Service::AM::AppletProgramId::Error);
constexpr auto MiiEditApplet = static_cast<u64>(Service::AM::AppletProgramId::MiiEdit);

void Install(FileSys::ManualContentProvider& content, u64 data_id) {
    content.AddEntry(FileSys::TitleType::SystemDataArchive, FileSys::ContentRecordType::Data, data_id,
                     std::make_shared<FileSys::VectorVfsFile>());
}

} // namespace

TEST_CASE("The error applet falls back to HLE without its system archives", "[core][am][applets]") {
    ScopedSystemTestContext environment;
    Core::System system;
    Service::FileSystem::FileSystemController fsc{system};
    FileSys::ManualContentProvider content;

    CHECK(Service::AM::FindMissingAppletSystemData(content, fsc, ErrorApplet) == ErrorMessage);

    Install(content, ErrorMessage);
    CHECK(Service::AM::FindMissingAppletSystemData(content, fsc, ErrorApplet) == ControllerIcon);

    Install(content, ControllerIcon);
    CHECK_FALSE(Service::AM::FindMissingAppletSystemData(content, fsc, ErrorApplet).has_value());
}

TEST_CASE("An applet that failed to open a system archive falls back to HLE",
          "[core][am][applets]") {
    ScopedSystemTestContext environment;
    Core::System system;
    Service::FileSystem::FileSystemController fsc{system};
    FileSys::ManualContentProvider content;

    CHECK_FALSE(Service::AM::FindMissingAppletSystemData(content, fsc, MiiEditApplet).has_value());

    fsc.NoteMissingSystemData(MiiEditApplet, ControllerIcon);
    CHECK(Service::AM::FindMissingAppletSystemData(content, fsc, MiiEditApplet) == ControllerIcon);
    CHECK_FALSE(Service::AM::FindMissingAppletSystemData(content, fsc, ErrorApplet - 1).has_value());
}

TEST_CASE("The error applet input names the error code and texts", "[core][am][applets]") {
    std::vector<u8> application(0x1014);
    application[0] = 2;
    const u32 result = 0x00147431;
    std::memcpy(application.data() + 8, &result, sizeof(result));
    std::memcpy(application.data() + 0xC, "en-US", 5);
    std::memcpy(application.data() + 0x14, "Main", 4);
    std::memcpy(application.data() + 0x814, "Detail", 6);
    CHECK(Service::AM::Frontend::DescribeErrorAppletArgument(application) ==
          "ShowApplicationError 2049-2618 (result 0x00147431), language \"en-US\", main "
          "\"Main\", detail \"Detail\"");

    std::vector<u8> error(0x14);
    error[0] = 0;
    error[6] = 1;
    const u64 code = 0x0000020100000A3A;
    std::memcpy(error.data() + 8, &code, sizeof(code));
    CHECK(Service::AM::Frontend::DescribeErrorAppletArgument(error) ==
          "ShowError 2618-0513 (code 0x0000020100000a3a)");

    CHECK(Service::AM::Frontend::DescribeErrorAppletArgument(std::vector<u8>(0x10, 0)) ==
          "mode 0, truncated to 16 bytes");
}

TEST_CASE("The error applet input stops at the end of texts without a terminator",
          "[core][am][applets]") {
    std::vector<u8> application(0x1014, 0);
    application[0] = 2;
    std::memset(application.data() + 0xC, 'L', 8);
    std::memset(application.data() + 0x14, 'M', 0x800);
    std::memset(application.data() + 0x814, 'D', 0x800);

    const auto described = Service::AM::Frontend::DescribeErrorAppletArgument(application);
    CHECK(described == "ShowApplicationError 2000-0000 (result 0x00000000), language \"" +
                           std::string(8, 'L') + "\", main \"" + std::string(0x800, 'M') +
                           "\", detail \"" + std::string(0x800, 'D') + "\"");
}
