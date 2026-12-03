// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging.h"
#include "core/frontend/applets/error.h"

namespace Core::Frontend {
namespace {

std::string FormatError(ErrorCode error) {
    if (error.result) {
        return fmt::format("{:04}-{:04} (raw={:08X})", error.category, error.number,
                           error.result->raw);
    }
    return fmt::format("{:04}-{:04}", error.category, error.number);
}

} // namespace

ErrorApplet::~ErrorApplet() = default;

void DefaultErrorApplet::Close() const {}

void DefaultErrorApplet::ShowError(ErrorCode error, FinishedCallback finished) const {
    LOG_CRITICAL(Service_Fatal, "Application requested error display: {}", FormatError(error));
}

void DefaultErrorApplet::ShowErrorWithTimestamp(ErrorCode error, std::chrono::seconds time,
                                                FinishedCallback finished) const {
    LOG_CRITICAL(Service_Fatal, "Application requested error display: {} with timestamp={:016X}",
                 FormatError(error), time.count());
}

void DefaultErrorApplet::ShowCustomErrorText(ErrorCode error, std::string main_text,
                                             std::string detail_text,
                                             FinishedCallback finished) const {
    LOG_CRITICAL(Service_Fatal, "Application requested custom error with error_code={}",
                 FormatError(error));
    LOG_CRITICAL(Service_Fatal, "    Main Text: {}", main_text);
    LOG_CRITICAL(Service_Fatal, "    Detail Text: {}", detail_text);
}

} // namespace Core::Frontend
