// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QCoreApplication>
#include <QDialog>

class QAbstractButton;

namespace Spotlight {

/// A confirmation card over the dimmed window: title, text, Cancel and an accent action pill.
/// exec() returns Accepted for the action. Enter confirms, Escape cancels and the arrow keys move
/// between the pills, so controller navigation can drive it with key events.
class ConfirmDialog final : public QDialog {
    Q_DECLARE_TR_FUNCTIONS(Spotlight::ConfirmDialog)

public:
    ConfirmDialog(QWidget* parent, const QString& title, const QString& text, const QString& action,
                  const QString& action_icon);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;

private:
    /// Covers the parent's window, never smaller than the card.
    void FitParent();

    QWidget* card;
    QAbstractButton* cancel_button;
    QAbstractButton* action_button;
};

} // namespace Spotlight
