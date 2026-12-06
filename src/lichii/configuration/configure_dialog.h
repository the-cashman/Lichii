// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <utility>
#include <vector>
#include <QDialog>
#include "qt_common/config/uisettings.h"
#include "qt_common/util/vk.h"

#ifdef Q_OS_WIN
#include "lichii/spotlight/top_bar.h"
#endif

namespace Core {
class System;
}

class ConfigureApplets;
class ConfigureAudio;
class ConfigureCpu;
class ConfigureDebugTab;
class ConfigureFilesystem;
class ConfigureGeneral;
class ConfigureGraphics;
class ConfigureGraphicsAdvanced;
class ConfigureGraphicsExtensions;
class ConfigureHotkeys;
class ConfigureInput;
class ConfigureMicrophone;
class ConfigureProfileManager;
class ConfigureSystem;
class ConfigureNetwork;
class ConfigureUi;
class ConfigureWeb;

class HotkeyRegistry;
class QAbstractButton;
class QCheckBox;
class QColor;
class QComboBox;
class QLabel;
class QSlider;
class QtConfig;
class QVBoxLayout;

namespace ConfigurationShared {
class Builder;
}

namespace Settings {
class BasicSetting;
}

namespace Spotlight {
class PresetCard;
class SettingsPage;
class ToggleSwitch;
}

namespace InputCommon {
class InputSubsystem;
}

namespace Ui {
class ConfigureDialog;
}

class ConfigureDialog : public QDialog {
    Q_OBJECT

public:
    explicit ConfigureDialog(QWidget* parent, HotkeyRegistry& registry_,
                             InputCommon::InputSubsystem* input_subsystem_,
                             std::vector<VkDeviceInfo::Record>& vk_device_records,
                             Core::System& system_, QtConfig& config_,
                             bool enable_web_config = true);
    ~ConfigureDialog() override;

    void ApplyConfiguration();

    /// Drop the controller edits that were not applied; the Controls tab changes them live.
    void RestoreInputConfiguration();

    /// A new interface language was applied: the dialog closed to be opened again translated.
    bool ReopenRequested() const {
        return reopen_requested;
    }

private slots:
    void OnLanguageChanged(const QString& locale);

signals:
    void LanguageChanged(const QString& locale);
    void FullscreenOnStartChanged(bool enabled);
    void OpenGameFolderRequested(const QString& folder);
    void GraphicsPresetChanged();
    /// The background brightness slider moved; Spotlight::BackgroundTone holds the preview.
    void BackgroundTonePreviewed();

private:
    void changeEvent(QEvent* event) override;
    void reject() override;
#ifdef Q_OS_WIN
    bool event(QEvent* event) override;
    bool nativeEvent(const QByteArray& event_type, void* message, qintptr* result) override;

    Spotlight::WindowsWindowFrame window_frame;
#endif
    struct PresetSources {
        QComboBox* resolution = nullptr;
        QComboBox* filter = nullptr;
        QComboBox* aa = nullptr;
        QCheckBox* frame_generation = nullptr;
        QComboBox* device = nullptr;

        bool CanApply() const;
    };

    void BuildSettings();
    void SetupGraphics(int graphics);
    void SetupControls(int controls);
    void BuildGeneral(int general, int controls);
    void BuildGraphics(int graphics);
    void BuildControls(int category);
    void BuildShortcuts(int general);
    void BuildSystem(int system_page);
    void RebuildProfiles();
    void EnsureInput();
    void AddSettingRow(QVBoxLayout* group, QWidget* page, const Settings::BasicSetting& setting,
                       const QString& title, const QString& detail, const QString& icon,
                       const QColor& color);
    PresetSources FindPresetSources() const;
    const VkDeviceInfo::Record* SelectedGpu(const PresetSources& sources) const;
    int CurrentPreset(const PresetSources& sources) const;
    void ApplyPreset(const PresetSources& sources, int selection);
    void BuildMicrophone(int category, ConfigureMicrophone* microphone);
    void RebuildGameFolders();
    QString GameFolderSummary() const;
    void AddGameFolder();
    void OpenGetStarted(int controls, const QList<Spotlight::PresetCard*>& presets);

    std::unique_ptr<Ui::ConfigureDialog> ui;
    HotkeyRegistry& registry;
    QtConfig& config;
    bool auto_preset = false;
    bool applying_preset = false;

    Core::System& system;
    const std::vector<VkDeviceInfo::Record>& devices;
    InputCommon::InputSubsystem* input_subsystem;
    int mapping_page = -1;
    QVBoxLayout* profile_rows = nullptr;
    QAbstractButton* add_profile = nullptr;
    bool input_initialized = false;
    QList<int> vibration_strength;
    /// Sliders moved (by the player, or by the Vibration dialog's changes) since the page was
    /// built or last applied: only these are written.
    QList<bool> vibration_touched;
    std::unique_ptr<ConfigurationShared::Builder> builder;

    template <typename T>
    class LazyTab {
    public:
        explicit LazyTab(std::function<std::unique_ptr<T>()> make_) : make{std::move(make_)} {}

        T* get() {
            if (!tab) {
                tab = std::exchange(make, {})();
                tab->hide();
            }
            return tab.get();
        }
        T* operator->() {
            return get();
        }
        T* Built() const {
            return tab.get();
        }

    private:
        std::function<std::unique_ptr<T>()> make;
        std::unique_ptr<T> tab;
    };

    bool expose_compute_option = false;

    LazyTab<ConfigureApplets> applets_tab;
    LazyTab<ConfigureAudio> audio_tab;
    LazyTab<ConfigureCpu> cpu_tab;
    LazyTab<ConfigureDebugTab> debug_tab_tab;
    LazyTab<ConfigureFilesystem> filesystem_tab;
    std::unique_ptr<ConfigureGeneral> general_tab;
    LazyTab<ConfigureGraphicsAdvanced> graphics_advanced_tab;
    LazyTab<ConfigureGraphicsExtensions> graphics_extensions_tab;
    std::unique_ptr<ConfigureUi> ui_tab;
    std::unique_ptr<ConfigureGraphics> graphics_tab;
    LazyTab<ConfigureHotkeys> hotkeys_tab;
    LazyTab<ConfigureInput> input_tab;
    LazyTab<ConfigureNetwork> network_tab;
    LazyTab<ConfigureProfileManager> profile_tab;
    LazyTab<ConfigureSystem> system_tab;
    std::unique_ptr<ConfigureWeb> web_tab;

    Spotlight::SettingsPage* settings_page = nullptr;
    Spotlight::ToggleSwitch* start_fullscreen = nullptr;
    QSlider* background_tone = nullptr;
    QVector<UISettings::GameDir> game_dirs;
    Spotlight::ToggleSwitch* scan_game_folders = nullptr;
    QVBoxLayout* folders_layout = nullptr;
    QLabel* folder_summary = nullptr;
    bool game_dirs_changed = false;
    bool reopen_requested = false;
};
