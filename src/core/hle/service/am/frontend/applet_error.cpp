// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include "common/assert.h"
#include "common/logging.h"
#include "common/string_util.h"
#include "core/core.h"
#include "core/frontend/applets/error.h"
#include "core/hle/service/am/am.h"
#include "core/hle/service/am/frontend/applet_error.h"
#include "core/hle/service/am/service/storage.h"
#include "core/reporter.h"

namespace Service::AM::Frontend {

#pragma pack(push, 4)
struct ShowError {
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(4);
    bool use_64bit_error_code;
    INSERT_PADDING_BYTES_NOINIT(1);
    u64 error_code_64;
    u32 error_code_32;
};
static_assert(sizeof(ShowError) == 0x14, "ShowError has incorrect size.");
#pragma pack(pop)

struct ShowErrorPctl {
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    u32 result;
};
static_assert(sizeof(ShowErrorPctl) == 0xC);

struct ShowErrorRecord {
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    u64 error_code_64;
    u64 posix_time;
};
static_assert(sizeof(ShowErrorRecord) == 0x18, "ShowErrorRecord has incorrect size.");

struct SystemErrorArg {
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    u64 error_code_64;
    std::array<char, 8> language_code;
    std::array<char, 0x800> main_text;
    std::array<char, 0x800> detail_text;
};
static_assert(sizeof(SystemErrorArg) == 0x1018, "SystemErrorArg has incorrect size.");
static_assert(sizeof(SystemErrorArg) == ErrorAppletArgumentMaxSize);

struct ApplicationErrorArg {
    u8 mode;
    bool jump;
    INSERT_PADDING_BYTES_NOINIT(6);
    u32 error_code;
    std::array<char, 8> language_code;
    std::array<char, 0x800> main_text;
    std::array<char, 0x800> detail_text;
};
static_assert(sizeof(ApplicationErrorArg) == 0x1014, "ApplicationErrorArg has incorrect size.");

union Error::ErrorArguments {
    ShowError error;
    ShowErrorPctl pctl_error;
    ShowErrorRecord error_record;
    SystemErrorArg system_error;
    ApplicationErrorArg application_error;
    std::array<u8, 0x1018> raw{};
};

namespace {
template <typename T>
void CopyArgumentData(std::span<const u8> data, T& variable) {
    ASSERT(data.size() >= sizeof(T));
    std::memcpy(&variable, data.data(), sizeof(T));
}

std::string FormatErrorCode(const Core::Frontend::ErrorCode& code) {
    return fmt::format("{:04}-{:04}", code.category, code.number);
}

std::string StringFromFixedText(std::span<const char> text) {
    return Common::StringFromFixedZeroTerminatedBuffer(std::string_view{text.data(), text.size()},
                                                       text.size());
}

} // Anonymous namespace

std::string DescribeErrorAppletArgument(std::span<const u8> data) {
    using Core::Frontend::ErrorCode;

    if (data.empty()) {
        return "empty";
    }
    const auto mode = static_cast<ErrorAppletMode>(data[0]);
    const auto read = [&data]<typename T>(T& out) {
        if (data.size() < sizeof(T)) {
            return false;
        }
        std::memcpy(&out, data.data(), sizeof(T));
        return true;
    };

    switch (mode) {
    case ErrorAppletMode::ShowError: {
        ShowError arg{};
        if (!read(arg)) {
            break;
        }
        const auto code = arg.use_64bit_error_code ? ErrorCode::FromU64(arg.error_code_64)
                                                   : ErrorCode::FromResult(Result(arg.error_code_32));
        return fmt::format("ShowError {} ({})", FormatErrorCode(code),
                           arg.use_64bit_error_code
                               ? fmt::format("code {:#018x}", arg.error_code_64)
                               : fmt::format("result {:#010x}", arg.error_code_32));
    }
    case ErrorAppletMode::ShowSystemError: {
        auto arg = std::make_unique<SystemErrorArg>();
        if (!read(*arg)) {
            break;
        }
        return fmt::format("ShowSystemError {} (code {:#018x}), language \"{}\", main \"{}\", "
                           "detail \"{}\"",
                           FormatErrorCode(ErrorCode::FromU64(arg->error_code_64)),
                           arg->error_code_64, StringFromFixedText(arg->language_code),
                           StringFromFixedText(arg->main_text),
                           StringFromFixedText(arg->detail_text));
    }
    case ErrorAppletMode::ShowApplicationError: {
        auto arg = std::make_unique<ApplicationErrorArg>();
        if (!read(*arg)) {
            break;
        }
        return fmt::format("ShowApplicationError {} (result {:#010x}), language \"{}\", main "
                           "\"{}\", detail \"{}\"",
                           FormatErrorCode(ErrorCode::FromResult(Result(arg->error_code))),
                           arg->error_code, StringFromFixedText(arg->language_code),
                           StringFromFixedText(arg->main_text),
                           StringFromFixedText(arg->detail_text));
    }
    case ErrorAppletMode::ShowErrorPctl: {
        ShowErrorPctl arg{};
        if (!read(arg)) {
            break;
        }
        return fmt::format("ShowErrorPctl {} (result {:#010x})",
                           FormatErrorCode(ErrorCode::FromResult(Result(arg.result))), arg.result);
    }
    case ErrorAppletMode::ShowErrorRecord: {
        ShowErrorRecord arg{};
        if (!read(arg)) {
            break;
        }
        return fmt::format("ShowErrorRecord {} (code {:#018x}), posix time {}",
                           FormatErrorCode(ErrorCode::FromU64(arg.error_code_64)),
                           arg.error_code_64, arg.posix_time);
    }
    default:
        return fmt::format("mode {}, {} bytes", data[0], data.size());
    }
    return fmt::format("mode {}, truncated to {} bytes", data[0], data.size());
}

Error::Error(Core::System& system_, std::shared_ptr<Applet> applet_, LibraryAppletMode applet_mode_,
             const Core::Frontend::ErrorApplet& frontend_)
    : FrontendApplet{system_, applet_, applet_mode_}, frontend{frontend_} {}

Error::~Error() = default;

void Error::Initialize() {
    using Core::Frontend::ErrorCode;

    FrontendApplet::Initialize();
    args = std::make_unique<ErrorArguments>();
    complete = false;

    const std::shared_ptr<IStorage> storage = PopInData();
    ASSERT(storage != nullptr);
    const auto data = storage->GetData();

    ASSERT(!data.empty());
    std::memcpy(&mode, data.data(), sizeof(ErrorAppletMode));

    switch (mode) {
    case ErrorAppletMode::ShowError:
        CopyArgumentData(data, args->error);
        if (args->error.use_64bit_error_code) {
            error_code = ErrorCode::FromU64(args->error.error_code_64);
        } else {
            error_code = ErrorCode::FromResult(Result(args->error.error_code_32));
        }
        break;
    case ErrorAppletMode::ShowSystemError:
        CopyArgumentData(data, args->system_error);
        error_code = ErrorCode::FromU64(args->system_error.error_code_64);
        break;
    case ErrorAppletMode::ShowApplicationError:
        CopyArgumentData(data, args->application_error);
        error_code = ErrorCode::FromResult(Result(args->application_error.error_code));
        break;
    case ErrorAppletMode::ShowErrorPctl:
        CopyArgumentData(data, args->pctl_error);
        error_code = ErrorCode::FromResult(Result(args->pctl_error.result));
        break;
    case ErrorAppletMode::ShowErrorRecord:
        CopyArgumentData(data, args->error_record);
        error_code = ErrorCode::FromU64(args->error_record.error_code_64);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented LibAppletError mode={:02X}!", mode);
        return;
    }

    LOG_INFO(Service_AM, "Error applet: {:04}-{:04}, mode={}, {}", error_code.category,
             error_code.number, static_cast<u8>(mode), error_code.result ? "Result" : "ErrorCode");
}

Result Error::GetStatus() const {
    return ResultSuccess;
}

void Error::ExecuteInteractive() {
    ASSERT_MSG(false, "Unexpected interactive applet data!");
}

void Error::Execute() {
    if (complete) {
        return;
    }

    const auto callback = [this] { DisplayCompleted(); };
    const auto title_id = system.GetApplicationProcessProgramID();
    const auto& reporter{system.GetReporter()};

    switch (mode) {
    case ErrorAppletMode::ShowError:
    case ErrorAppletMode::ShowErrorPctl:
        reporter.SaveErrorReport(title_id, error_code);
        frontend.ShowError(error_code, callback);
        break;
    case ErrorAppletMode::ShowSystemError:
    case ErrorAppletMode::ShowApplicationError: {
        const auto is_system = mode == ErrorAppletMode::ShowSystemError;
        const auto& main_text =
            is_system ? args->system_error.main_text : args->application_error.main_text;
        const auto& detail_text =
            is_system ? args->system_error.detail_text : args->application_error.detail_text;

        const auto main_text_string = StringFromFixedText(main_text);
        const auto detail_text_string = StringFromFixedText(detail_text);

        reporter.SaveErrorReport(title_id, error_code, main_text_string, detail_text_string);
        frontend.ShowCustomErrorText(error_code, main_text_string, detail_text_string, callback);
        break;
    }
    case ErrorAppletMode::ShowErrorRecord:
        reporter.SaveErrorReport(title_id, error_code,
                                 fmt::format("{:016X}", args->error_record.posix_time));
        frontend.ShowErrorWithTimestamp(
            error_code, std::chrono::seconds{args->error_record.posix_time}, callback);
        break;
    default:
        UNIMPLEMENTED_MSG("Unimplemented LibAppletError mode={:02X}!", mode);
        DisplayCompleted();
    }
}

void Error::DisplayCompleted() {
    complete = true;
    PushOutData(std::make_shared<IStorage>(system, std::vector<u8>(0x1000)));
    Exit();
}

Result Error::RequestExit() {
    frontend.Close();
    R_SUCCEED();
}

} // namespace Service::AM::Frontend
