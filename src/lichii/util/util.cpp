// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2015 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <QPainter>

#include "applets/qt_profile_select.h"
#include "core/frontend/applets/profile_select.h"
#include "core/hle/service/acc/profile_manager.h"
#include "lichii/spotlight/theme.h"
#include "lichii/util/util.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/qt_common.h"

#ifdef _WIN32
#include <windows.h>
#include "common/fs/file.h"
#endif

QFont GetMonospaceFont() {
    QFont font(QStringLiteral("monospace"));
    // Automatic fallback to a monospace font on on platforms without a font called "monospace"
    font.setStyleHint(QFont::Monospace);
    font.setFixedPitch(true);
    return font;
}

bool RunningUnderGamescope() {
    static const bool gamescope =
        !qEnvironmentVariableIsEmpty("GAMESCOPE_WAYLAND_DISPLAY") ||
        qEnvironmentVariable("XDG_CURRENT_DESKTOP")
            .split(u':')
            .contains(QStringLiteral("gamescope"), Qt::CaseInsensitive);
    return gamescope;
}

QIcon MenuIcon(const char* name) {
    QIcon icon;
    if (!UISettings::IsLichiiTheme()) {
        return icon;
    }
    if (Spotlight::IsLight()) {
        const auto path = QStringLiteral(":/lichii/icons/menu_%1%2.png");
        for (const qreal ratio : {1.0, 2.0}) {
            QPixmap mask(
                path.arg(QLatin1String(name), ratio == 2.0 ? QStringLiteral("@2x") : QString{}));
            mask.setDevicePixelRatio(ratio);
            icon.addPixmap(Spotlight::TintPixmap(mask, Spotlight::Color::TextMuted()));
            icon.addPixmap(Spotlight::TintPixmap(mask, Spotlight::Color::MenuInk()), QIcon::Active);
        }
        return icon;
    }
    icon.addFile(QStringLiteral(":/lichii/icons/menu_%1.png").arg(QLatin1String(name)));
    icon.addFile(QStringLiteral(":/lichii/icons/menu_%1_white.png").arg(QLatin1String(name)), {},
                 QIcon::Active);
    return icon;
}

const std::optional<Common::UUID> GetProfileID() {
    // if there's only a single profile, the user probably wants to use that... right?
    const auto& profiles = QtCommon::system->GetProfileManager().FindExistingProfileUUIDs();
    if (profiles.size() == 1) {
        return profiles[0];
    }

    const auto select_profile = [] {
        const Core::Frontend::ProfileSelectParameters parameters{
            .mode = Service::AM::Frontend::UiMode::UserSelector,
            .invalid_uid_list = {},
            .display_options = {},
            .purpose = Service::AM::Frontend::UserSelectionPurpose::General,
        };
        QtProfileSelectionDialog dialog(*QtCommon::system, QtCommon::rootObject, parameters);
        dialog.setWindowFlags(Qt::Dialog | Qt::CustomizeWindowHint | Qt::WindowTitleHint |
                              Qt::WindowSystemMenuHint | Qt::WindowCloseButtonHint);
        dialog.setWindowModality(Qt::WindowModal);

        if (dialog.exec() == QDialog::Rejected) {
            return -1;
        }

        return dialog.GetIndex();
    };

    const auto index = select_profile();
    if (index == -1) {
        return std::nullopt;
    }

    const auto uuid =
        QtCommon::system->GetProfileManager().GetUser(static_cast<std::size_t>(index));
    ASSERT(uuid);

    return uuid;
}
std::string GetProfileIDString() {
    const auto uuid = GetProfileID();
    if (!uuid)
        return "";

    auto user_id = uuid->AsU128();

    return fmt::format("{:016X}{:016X}", user_id[1], user_id[0]);
}
