// SPDX-FileCopyrightText: Copyright 2025 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <QDateTime>
#include "lichii/applets/qt_error.h"
#include "lichii/main_window.h"

using Core::Frontend::ErrorCode;

QtErrorDisplay::QtErrorDisplay(MainWindow& parent) {
    connect(this, &QtErrorDisplay::MainWindowDisplayError, &parent,
            &MainWindow::ErrorDisplayDisplayError, Qt::QueuedConnection);
    connect(this, &QtErrorDisplay::MainWindowRequestExit, &parent,
            &MainWindow::ErrorDisplayRequestExit, Qt::QueuedConnection);
    connect(&parent, &MainWindow::ErrorDisplayFinished, this,
            &QtErrorDisplay::MainWindowFinishedError, Qt::DirectConnection);
}

QtErrorDisplay::~QtErrorDisplay() = default;

void QtErrorDisplay::Close() const {
    callback = {};
    emit MainWindowRequestExit();
}

QString QtErrorDisplay::FormatErrorCode(ErrorCode error) const {
    const QChar zero = QChar::fromLatin1('0');
    if (error.result) {
        return tr("Error Code: %1-%2 (0x%3)")
            .arg(error.category, 4, 10, zero)
            .arg(error.number, 4, 10, zero)
            .arg(error.result->raw, 8, 16, zero);
    }
    return tr("Error Code: %1-%2").arg(error.category, 4, 10, zero).arg(error.number, 4, 10, zero);
}

void QtErrorDisplay::ShowError(ErrorCode error, FinishedCallback finished) const {
    callback = std::move(finished);
    emit MainWindowDisplayError(
        FormatErrorCode(error),
        tr("An error has occurred.\nPlease try again or contact the developer of the software."));
}

void QtErrorDisplay::ShowErrorWithTimestamp(ErrorCode error, std::chrono::seconds time,
                                            FinishedCallback finished) const {
    callback = std::move(finished);

    const QDateTime date_time = QDateTime::fromSecsSinceEpoch(time.count());
    emit MainWindowDisplayError(
        FormatErrorCode(error),
        tr("An error occurred on %1 at %2.\nPlease try again or contact the developer of the "
           "software.")
            .arg(date_time.toString(QStringLiteral("dddd, MMMM d, yyyy")))
            .arg(date_time.toString(QStringLiteral("h:mm:ss A"))));
}

void QtErrorDisplay::ShowCustomErrorText(ErrorCode error, std::string dialog_text,
                                         std::string fullscreen_text,
                                         FinishedCallback finished) const {
    callback = std::move(finished);
    emit MainWindowDisplayError(FormatErrorCode(error),
                                tr("An error has occurred.\n\n%1\n\n%2")
                                    .arg(QString::fromStdString(dialog_text))
                                    .arg(QString::fromStdString(fullscreen_text)));
}

void QtErrorDisplay::MainWindowFinishedError() {
    if (callback) {
        callback();
    }
}
