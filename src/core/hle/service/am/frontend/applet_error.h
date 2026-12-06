// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <span>
#include <string>

#include "core/frontend/applets/error.h"
#include "core/hle/service/am/frontend/applets.h"

namespace Core {
class System;
}

namespace Service::AM::Frontend {

enum class ErrorAppletMode : u8 {
    ShowError = 0,
    ShowSystemError = 1,
    ShowApplicationError = 2,
    ShowEula = 3,
    ShowErrorPctl = 4,
    ShowErrorRecord = 5,
    ShowUpdateEula = 8,
};

/// The size of the largest error applet argument, SystemErrorArg.
inline constexpr std::size_t ErrorAppletArgumentMaxSize = 0x1018;

/// The error code, mode and texts of an error applet argument, for the log.
std::string DescribeErrorAppletArgument(std::span<const u8> data);

class Error final : public FrontendApplet {
public:
    explicit Error(Core::System& system_, std::shared_ptr<Applet> applet_,
                   LibraryAppletMode applet_mode_, const Core::Frontend::ErrorApplet& frontend_);
    ~Error() override;

    void Initialize() override;

    Result GetStatus() const override;
    void ExecuteInteractive() override;
    void Execute() override;
    Result RequestExit() override;

    void DisplayCompleted();

private:
    union ErrorArguments;

    const Core::Frontend::ErrorApplet& frontend;
    Core::Frontend::ErrorCode error_code = Core::Frontend::ErrorCode::FromResult(ResultSuccess);
    ErrorAppletMode mode = ErrorAppletMode::ShowError;
    std::unique_ptr<ErrorArguments> args;

    bool complete = false;
};

} // namespace Service::AM::Frontend
