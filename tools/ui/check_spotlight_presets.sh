#!/usr/bin/env bash
# SPDX-FileCopyrightText: Copyright 2026 Lichii Project
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail

binary=$(realpath "${1:?Usage: bash tools/ui/check_spotlight_presets.sh path/to/lichii}")
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
scratch=$(mktemp -d)
trap 'rm -rf "$scratch"' EXIT
mkdir -p "$scratch/user/config"
printf '[UI]\ntheme=lichii\nfirstStart=false\nfirstStart\\default=false\n' \
    >"$scratch/user/config/qt-config.ini"

read -r -a qt_flags <<<"$(pkg-config --cflags --libs Qt6Widgets)"
"${CXX:-c++}" -std=c++20 -shared -fPIC -x c++ - -I"$root/src" \
    "${qt_flags[@]}" -o "$scratch/check.so" <<'CPP'
#include <QAbstractButton>
#include <QApplication>
#include <QDialog>
#include <QLabel>
#include <QMouseEvent>
#include <QSettings>
#include <QTimer>
#include "lichii/spotlight/widgets.h"

QAbstractButton* Button(QWidget* parent, const QString& name) {
    const auto buttons = parent->findChildren<QAbstractButton*>();
    for (auto* button : buttons) {
        if (button->isVisible() && (button->text() == name || button->accessibleName() == name)) {
            return button;
        }
    }
    return nullptr;
}

void CheckPresets() {
    QAbstractButton* settings = nullptr;
    for (auto* window : QApplication::topLevelWidgets()) {
        if ((settings = Button(window, "Settings"))) {
            break;
        }
    }
    if (!settings) {
        qFatal("Spotlight Settings button not found");
    }
    bool saved_auto = true;
    for (int selection = 0; selection <= 4; ++selection) {
        QTimer::singleShot(0, qApp, [selection] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            auto* graphics = dialog ? Button(dialog, "Graphics") : nullptr;
            if (!graphics) {
                qFatal("Graphics settings not found");
            }
            graphics->click();
            Spotlight::SegmentedControl* preset = nullptr;
            for (auto* label : dialog->findChildren<QLabel*>()) {
                if (!label->isVisible() || label->text() != "Preset") {
                    continue;
                }
                for (auto* sibling : label->parentWidget()->findChildren<QWidget*>()) {
                    if (sibling->inherits("Spotlight::SegmentedControl")) {
                        preset = static_cast<Spotlight::SegmentedControl*>(sibling);
                    }
                }
            }
            if (!preset) {
                qFatal("Preset control not found");
            }
            if (selection > 0 && preset->CurrentIndex() != selection - 1) {
                qFatal("Preset %d was saved as %d", selection - 1, preset->CurrentIndex());
            }
            if (selection < 4) {
                const QPointF point((selection + 0.5) * preset->sizeHint().width() / 4,
                                    preset->QWidget::height() / 2);
                QMouseEvent press(QEvent::MouseButtonPress, point, preset->mapToGlobal(point),
                                  Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
                QApplication::sendEvent(preset, &press);
                if (preset->CurrentIndex() != selection) {
                    qFatal("Clicked preset %d but %d is selected", selection, preset->CurrentIndex());
                }
            }
            dialog->accept();
        });
        settings->click();
        const QSettings saved("user/config/qt-config.ini", QSettings::IniFormat);
        saved_auto &= saved.value("UI/spotlight_auto_graphics_preset", false).toBool() ==
                      (selection == 0);
    }
    if (!saved_auto) {
        qFatal("Auto can only be saved after an explicit Auto selection");
    }
    qInfo("Auto, Low, Mid and High each stay selected after clicking and reopening settings");
    qApp->quit();
}

void ScheduleCheck() {
    QTimer::singleShot(0, QCoreApplication::instance(), CheckPresets);
}

Q_COREAPP_STARTUP_FUNCTION(ScheduleCheck)
CPP

cd "$scratch"
LC_ALL=C.UTF-8 QT_QPA_PLATFORM="${QT_QPA_PLATFORM:-offscreen}" \
    LD_PRELOAD="$scratch/check.so" "$binary" 2>&1 | tee "$scratch/check.log"
grep -q 'Auto, Low, Mid and High each stay selected' "$scratch/check.log"
