// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <QObject>

#include "core/frontend/applets/error.h"

class MainWindow;

class QtErrorDisplay final : public QObject, public Core::Frontend::ErrorApplet {
    Q_OBJECT

public:
    explicit QtErrorDisplay(MainWindow& parent);
    ~QtErrorDisplay() override;

    void Close() const override;
    void ShowError(Core::Frontend::ErrorCode error, FinishedCallback finished) const override;
    void ShowErrorWithTimestamp(Core::Frontend::ErrorCode error, std::chrono::seconds time,
                                FinishedCallback finished) const override;
    void ShowCustomErrorText(Core::Frontend::ErrorCode error, std::string dialog_text,
                             std::string fullscreen_text, FinishedCallback finished) const override;

signals:
    void MainWindowDisplayError(QString error_code, QString error_text) const;
    void MainWindowRequestExit() const;

private:
    QString FormatErrorCode(Core::Frontend::ErrorCode error) const;

    void MainWindowFinishedError();

    mutable FinishedCallback callback;
};
