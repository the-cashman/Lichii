// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <optional>
#include <string>

#include "core/frontend/applets/applet.h"
#include "core/hle/result.h"

namespace Core::Frontend {

struct ErrorCode {
    u32 category;
    u32 number;
    std::optional<Result> result;

    static constexpr ErrorCode FromU64(u64 code) {
        return {static_cast<u32>(code), static_cast<u32>(code >> 32), std::nullopt};
    }

    static constexpr ErrorCode FromResult(Result result) {
        return {2000 + static_cast<u32>(result.GetModule()), result.GetDescription(), result};
    }
};

class ErrorApplet : public Applet {
public:
    using FinishedCallback = std::function<void()>;

    virtual ~ErrorApplet();

    virtual void ShowError(ErrorCode error, FinishedCallback finished) const = 0;

    virtual void ShowErrorWithTimestamp(ErrorCode error, std::chrono::seconds time,
                                        FinishedCallback finished) const = 0;

    virtual void ShowCustomErrorText(ErrorCode error, std::string dialog_text,
                                     std::string fullscreen_text,
                                     FinishedCallback finished) const = 0;
};

class DefaultErrorApplet final : public ErrorApplet {
public:
    void Close() const override;
    void ShowError(ErrorCode error, FinishedCallback finished) const override;
    void ShowErrorWithTimestamp(ErrorCode error, std::chrono::seconds time,
                                FinishedCallback finished) const override;
    void ShowCustomErrorText(ErrorCode error, std::string main_text, std::string detail_text,
                             FinishedCallback finished) const override;
};

} // namespace Core::Frontend
