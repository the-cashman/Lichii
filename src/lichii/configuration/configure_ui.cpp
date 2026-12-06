// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lichii/configuration/configure_ui.h"

#include <array>
#include <cstdlib>
#include <set>
#include <string>
#include <utility>

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDirIterator>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPushButton>
#include <QString>
#include <QToolButton>
#include <QTranslator>
#include <QVariant>

#include "common/common_types.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "common/settings_enums.h"
#include "core/core.h"
#include "core/frontend/framebuffer_layout.h"
#include "lichii/configuration/iidb_key_dialog.h"
#include "ui_configure_ui.h"

#include "qt_common/config/uisettings.h"
#include "qt_common/qt_compat.h"

namespace {

constexpr std::array default_folder_icon_sizes{
    std::make_pair(0, QT_TRANSLATE_NOOP("ConfigureUI", "None")),
    std::make_pair(24, QT_TRANSLATE_NOOP("ConfigureUI", "Small (24x24)")),
    std::make_pair(48, QT_TRANSLATE_NOOP("ConfigureUI", "Standard (48x48)")),
    std::make_pair(72, QT_TRANSLATE_NOOP("ConfigureUI", "Large (72x72)")),
};

// clang-format off
constexpr std::array row_text_names{
    QT_TRANSLATE_NOOP("ConfigureUI", "Filename"),
    QT_TRANSLATE_NOOP("ConfigureUI", "Filetype"),
    QT_TRANSLATE_NOOP("ConfigureUI", "Title ID"),
    QT_TRANSLATE_NOOP("ConfigureUI", "Title Name"),
    QT_TRANSLATE_NOOP("ConfigureUI", "None"),
};
// clang-format on

QString GetTranslatedFolderIconSize(size_t index) {
    return QCoreApplication::translate("ConfigureUI", default_folder_icon_sizes[index].second);
}

QString GetTranslatedRowTextName(size_t index) {
    return QCoreApplication::translate("ConfigureUI", row_text_names[index]);
}

/// A language by its own name, as language lists show them ("Español", "Deutsch").
QString NativeLanguageName(const QLocale& language) {
    QString name = language.nativeLanguageName();
    if (name.isEmpty()) {
        return QLocale::languageToString(language.language());
    }
    // Qt names the locale's variant ("español de España" for es): keep the language.
    // " de <territory>" is how Spanish names a variant; of the 27 languages in dist/languages,
    // Spanish is the only one whose native name has a variant this way. A language added later
    // that names its variant otherwise keeps it.
    const QString variant = QStringLiteral(" de ") + language.nativeTerritoryName();
    if (name.endsWith(variant)) {
        name.chop(variant.size());
    }
    name[0] = name[0].toUpper();
    return name;
}

/// A translation's name in the language list, e.g. "Deutsch" for "de". The territory its locale
/// names is added only where another of `listed` would read the same (vi_VN beside vi): pt_BR and
/// pt_PT, zh_CN and zh_TW have their own names already.
QString LanguageName(const QString& locale, const QStringList& listed) {
    const QLocale language(locale);
    if (language.language() == QLocale::C) {
        return locale;
    }
    const QString name = NativeLanguageName(language);
    if (locale.contains(u'_')) {
        for (const QString& other : listed) {
            if (other != locale && NativeLanguageName(QLocale(other)) == name) {
                return QStringLiteral("%1 (%2)").arg(name, language.nativeTerritoryName());
            }
        }
    }
    return name;
}

/// The locales of the translations built in, from their files' names (de, pt_BR...).
QStringList BuiltInLanguages() {
    QStringList locales;
    QDirIterator it(QStringLiteral(":/languages"), QDirIterator::NoIteratorFlags);
    while (it.hasNext()) {
        QString locale = it.next();
        locale.truncate(locale.lastIndexOf(QLatin1Char{'.'}));
        locale.remove(0, locale.lastIndexOf(QLatin1Char{'/'}) + 1);
        locales.append(locale);
    }
    return locales;
}
} // Anonymous namespace

static float GetUpFactor(Settings::ResolutionSetup res_setup) {
    Settings::ResolutionScalingInfo info{};
    Settings::TranslateResolutionInfo(res_setup, info);
    return info.up_factor;
}

static void PopulateResolutionComboBox(QComboBox* screenshot_height, QWidget* parent) {
    screenshot_height->clear();

    const auto& enumeration =
        Settings::EnumMetadata<Settings::ResolutionSetup>::Canonicalizations();
    std::set<u32> resolutions{};
    for (const auto& [name, value] : enumeration) {
        const float up_factor = GetUpFactor(value);
        u32 height_undocked = Layout::ScreenUndocked::Height * up_factor;
        u32 height_docked = Layout::ScreenDocked::Height * up_factor;
        resolutions.emplace(height_undocked);
        resolutions.emplace(height_docked);
    }

    screenshot_height->addItem(parent->tr("Auto", "Screenshot height option"));
    for (const auto res : resolutions) {
        screenshot_height->addItem(QString::fromStdString(std::to_string(res)));
    }
}

static u32 ScreenshotDimensionToInt(const QString& height) {
    return std::strtoul(height.toUtf8(), nullptr, 0);
}

ConfigureUi::ConfigureUi(Core::System& system_, QWidget* parent)
    : QWidget(parent), ui{std::make_unique<Ui::ConfigureUi>()},
      ratio{Settings::values.aspect_ratio.GetValue()},
      resolution_setting{Settings::values.resolution_setup.GetValue()}, system{system_} {
    ui->setupUi(this);
    connect(ui->iidb_api_key, &QPushButton::clicked, this, [this] { IiDB::ConfigureKey(this); });

    // Banners and missing icons from SteamGridDB, through Lichii's proxy unless a key is set.
    {
        steamgriddb_auto_art = new QCheckBox(tr("Download artwork automatically"), this);
        steamgriddb_auto_art->setObjectName(QStringLiteral("steamgriddb_auto_art"));
        steamgriddb_auto_art->setToolTip(
            tr("Looks up a banner for every game, and an icon for games without one, on "
               "steamgriddb.com. Art you choose yourself is never replaced, and art already "
               "downloaded is kept when this is off."));
        ui->GeneralVerticalLayout->addWidget(steamgriddb_auto_art);

        auto* const key_layout = new QHBoxLayout;
        auto* const key_label = new QLabel(tr("SteamGridDB API key:"), this);
        steamgriddb_key_edit = new QLineEdit(this);
        steamgriddb_key_edit->setObjectName(QStringLiteral("steamgriddb_api_key"));
        steamgriddb_key_edit->setEchoMode(QLineEdit::Password);
        steamgriddb_key_edit->setPlaceholderText(tr("Optional"));
        steamgriddb_key_edit->setClearButtonEnabled(true);
        const QString tooltip =
            tr("Optional. Without a key, artwork comes through a shared proxy that needs none. "
               "With your own key, Lichii asks steamgriddb.com directly.");
        key_label->setToolTip(tooltip);
        steamgriddb_key_edit->setToolTip(tooltip);
        auto* const key_link = new QLabel(
            tr("<a href=\"%1\">Get a key</a>")
                .arg(QStringLiteral("https://www.steamgriddb.com/profile/preferences/api")),
            this);
        key_link->setOpenExternalLinks(true);
        key_link->setTextInteractionFlags(Qt::TextBrowserInteraction);
        key_layout->addWidget(key_label);
        key_layout->addWidget(steamgriddb_key_edit, 1);
        key_layout->addWidget(key_link);
        ui->GeneralVerticalLayout->addLayout(key_layout);
    }

    InitializeLanguageComboBox();

    for (const auto& theme : UISettings::themes) {
        ui->theme_combobox->addItem(QString::fromUtf8(theme.first),
                                    QString::fromUtf8(theme.second));
    }

    InitializeIconSizeComboBox();
    InitializeRowComboBoxes();

    PopulateResolutionComboBox(ui->screenshot_height, this);

    SetConfiguration();

    // Update text ComboBoxes after user interaction.
    connect(ui->row_1_text_combobox, QOverload<int>::of(&QComboBox::activated),
            [this] { ConfigureUi::UpdateSecondRowComboBox(); });
    connect(ui->row_2_text_combobox, QOverload<int>::of(&QComboBox::activated),
            [this] { ConfigureUi::UpdateFirstRowComboBox(); });

    // Set screenshot path to user specification.
    connect(ui->screenshot_path_button, &QToolButton::pressed, this, [this] {
        auto dir =
            QFileDialog::getExistingDirectory(this, tr("Select Screenshots Path..."),
                                              QString::fromStdString(Common::FS::GetEdenPathString(
                                                  Common::FS::EdenPath::ScreenshotsDir)));
        if (!dir.isEmpty()) {
            if (dir.back() != QChar::fromLatin1('/')) {
                dir.append(QChar::fromLatin1('/'));
            }

            ui->screenshot_path_edit->setText(dir);
        }
    });

    connect(ui->screenshot_height, &QComboBox::currentTextChanged, [this]() { UpdateWidthText(); });

    UpdateWidthText();
}

ConfigureUi::~ConfigureUi() = default;

void ConfigureUi::ApplyConfiguration() {
    UISettings::values.theme =
        ui->theme_combobox->itemData(ui->theme_combobox->currentIndex()).toString().toStdString();
    UISettings::values.show_add_ons = ui->show_add_ons->isChecked();
    UISettings::values.show_size = ui->show_size->isChecked();
    UISettings::values.show_types = ui->show_types->isChecked();
    UISettings::values.show_play_time = ui->show_play_time->isChecked();
    UISettings::values.folder_icon_size = ui->folder_icon_size_combobox->currentData().toUInt();
    UISettings::values.row_1_text_id = ui->row_1_text_combobox->currentData().toUInt();
    UISettings::values.row_2_text_id = ui->row_2_text_combobox->currentData().toUInt();
    UISettings::values.steamgriddb_api_key =
        steamgriddb_key_edit->text().trimmed().toStdString();
    UISettings::values.steamgriddb_auto_art = steamgriddb_auto_art->isChecked();

    UISettings::values.enable_screenshot_save_as = ui->enable_screenshot_save_as->isChecked();
    Common::FS::SetEdenPath(Common::FS::EdenPath::ScreenshotsDir,
                            ui->screenshot_path_edit->text().toStdString());

    const u32 height = ScreenshotDimensionToInt(ui->screenshot_height->currentText());
    UISettings::values.screenshot_height.SetValue(height);

    system.ApplySettings();
}

void ConfigureUi::SetConfiguration() {
    steamgriddb_key_edit->setText(
        QString::fromStdString(UISettings::values.steamgriddb_api_key.GetValue()));
    steamgriddb_auto_art->setChecked(UISettings::values.steamgriddb_auto_art.GetValue());
    ui->theme_combobox->setCurrentIndex(
        ui->theme_combobox->findData(QString::fromStdString(UISettings::values.theme)));
    const QString language = QString::fromStdString(UISettings::values.language.GetValue());
    if (ui->language_combobox->findData(language) == -1) {
        // A language the list doesn't have, listed so that the setting stays until another one is
        // chosen. It is marked missing only if the main window's load fails too: that load falls
        // back to the base language (de.qm for de_AT), and shows English without one.
        QTranslator probe;
        QString name = LanguageName(language, BuiltInLanguages());
        if (!probe.load(language, QStringLiteral(":/languages/"))) {
            name = tr("%1 - not in this build").arg(name);
        }
        ui->language_combobox->addItem(name, language);
    }
    ui->language_combobox->setCurrentIndex(ui->language_combobox->findData(language));
    ui->show_add_ons->setChecked(UISettings::values.show_add_ons.GetValue());
    ui->show_size->setChecked(UISettings::values.show_size.GetValue());
    ui->show_types->setChecked(UISettings::values.show_types.GetValue());
    ui->show_play_time->setChecked(UISettings::values.show_play_time.GetValue());
    ui->folder_icon_size_combobox->setCurrentIndex(
        ui->folder_icon_size_combobox->findData(UISettings::values.folder_icon_size.GetValue()));

    ui->enable_screenshot_save_as->setChecked(
        UISettings::values.enable_screenshot_save_as.GetValue());
    ui->screenshot_path_edit->setText(QString::fromStdString(
        Common::FS::GetEdenPathString(Common::FS::EdenPath::ScreenshotsDir)));

    const auto height = UISettings::values.screenshot_height.GetValue();
    if (height == 0) {
        ui->screenshot_height->setCurrentIndex(0);
    } else {
        ui->screenshot_height->setCurrentText(QStringLiteral("%1").arg(height));
    }
}

void ConfigureUi::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        RetranslateUI();
    }

    QWidget::changeEvent(event);
}

void ConfigureUi::RetranslateUI() {
    ui->retranslateUi(this);

    for (int i = 0; i < ui->folder_icon_size_combobox->count(); i++) {
        ui->folder_icon_size_combobox->setItemText(
            i, GetTranslatedFolderIconSize(static_cast<size_t>(i)));
    }

    // Each row list leaves names out (the first has no None, and neither lists the other row's
    // choice), so an item's name comes from its data, not its position.
    for (QComboBox* const combobox : {ui->row_1_text_combobox, ui->row_2_text_combobox}) {
        for (int i = 0; i < combobox->count(); i++) {
            combobox->setItemText(
                i, GetTranslatedRowTextName(static_cast<size_t>(combobox->itemData(i).toUInt())));
        }
    }
}

void ConfigureUi::InitializeLanguageComboBox() {
    ui->language_combobox->addItem(tr("<System>"), QString{});
    const QStringList locales = BuiltInLanguages();
    // By its own name, as the others are (Qt's native name for "en" is "American English").
    ui->language_combobox->addItem(QStringLiteral("English"), QStringLiteral("en"));
    for (const QString& locale : locales) {
        ui->language_combobox->addItem(LanguageName(locale, locales), locale);
    }

    // Unlike other configuration changes, interface language changes need to be reflected on the
    // interface immediately. This is done by passing a signal to the main window, and then
    // retranslating when passing back.
    connect(ui->language_combobox, qOverload<int>(&QComboBox::currentIndexChanged), this,
            &ConfigureUi::OnLanguageChanged);
}

void ConfigureUi::InitializeIconSizeComboBox() {
    for (size_t i = 0; i < default_folder_icon_sizes.size(); i++) {
        const auto size = default_folder_icon_sizes[i].first;
        ui->folder_icon_size_combobox->addItem(GetTranslatedFolderIconSize(i), size);
    }
}

void ConfigureUi::InitializeRowComboBoxes() {
    UpdateFirstRowComboBox(true);
    UpdateSecondRowComboBox(true);
}

void ConfigureUi::UpdateFirstRowComboBox(bool init) {
    const int currentIndex =
        init ? UISettings::values.row_1_text_id.GetValue()
             : ui->row_1_text_combobox->findData(ui->row_1_text_combobox->currentData());

    ui->row_1_text_combobox->clear();

    for (std::size_t i = 0; i < row_text_names.size(); i++) {
        const QString row_text_name = GetTranslatedRowTextName(i);
        ui->row_1_text_combobox->addItem(row_text_name, QVariant::fromValue(i));
    }

    ui->row_1_text_combobox->setCurrentIndex(ui->row_1_text_combobox->findData(currentIndex));

    ui->row_1_text_combobox->removeItem(4); // None
    ui->row_1_text_combobox->removeItem(
        ui->row_1_text_combobox->findData(ui->row_2_text_combobox->currentData()));
}

void ConfigureUi::UpdateSecondRowComboBox(bool init) {
    const int currentIndex =
        init ? UISettings::values.row_2_text_id.GetValue()
             : ui->row_2_text_combobox->findData(ui->row_2_text_combobox->currentData());

    ui->row_2_text_combobox->clear();

    for (std::size_t i = 0; i < row_text_names.size(); ++i) {
        const QString row_text_name = GetTranslatedRowTextName(i);
        ui->row_2_text_combobox->addItem(row_text_name, QVariant::fromValue(i));
    }

    ui->row_2_text_combobox->setCurrentIndex(ui->row_2_text_combobox->findData(currentIndex));

    ui->row_2_text_combobox->removeItem(
        ui->row_2_text_combobox->findData(ui->row_1_text_combobox->currentData()));
}

void ConfigureUi::OnLanguageChanged(int index) {
    if (index == -1)
        return;

    emit LanguageChanged(ui->language_combobox->itemData(index).toString());
}

void ConfigureUi::UpdateWidthText() {
    const u32 height = ScreenshotDimensionToInt(ui->screenshot_height->currentText());
    const u32 width = UISettings::CalculateWidth(height, ratio);
    if (height == 0) {
        const auto up_factor = GetUpFactor(resolution_setting);
        const u32 height_docked = Layout::ScreenDocked::Height * up_factor;
        const u32 width_docked = UISettings::CalculateWidth(height_docked, ratio);
        const u32 height_undocked = Layout::ScreenUndocked::Height * up_factor;
        const u32 width_undocked = UISettings::CalculateWidth(height_undocked, ratio);
        ui->screenshot_width->setText(tr("Auto (%1 x %2, %3 x %4)", "Screenshot width value")
                                          .arg(width_undocked)
                                          .arg(height_undocked)
                                          .arg(width_docked)
                                          .arg(height_docked));
    } else {
        ui->screenshot_width->setText(QStringLiteral("%1 x").arg(width));
    }
}

void ConfigureUi::UpdateScreenshotInfo(Settings::AspectRatio ratio_,
                                       Settings::ResolutionSetup resolution_setting_) {
    ratio = ratio_;
    resolution_setting = resolution_setting_;
    UpdateWidthText();
}
