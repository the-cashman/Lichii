// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2016 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <functional>
#include <initializer_list>
#include <memory>
#include <span>
#include <tuple>
#include <utility>
#include <QAbstractSlider>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFontMetrics>
#include <QGroupBox>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QStackedWidget>
#include <QStandardItemModel>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include "common/settings.h"
#include "common/settings_enums.h"
#include "core/core.h"
#include "frontend_common/bug_report_upload.h"
#include "lichii/bug_report_privacy_dialog.h"
#include "lichii/configuration/configuration_shared.h"
#include "lichii/configuration/configure_applets.h"
#include "lichii/configuration/configure_audio.h"
#include "lichii/configuration/configure_cpu.h"
#include "lichii/configuration/configure_debug.h"
#include "lichii/configuration/configure_debug_tab.h"
#include "lichii/configuration/configure_dialog.h"
#include "lichii/configuration/configure_filesystem.h"
#include "lichii/configuration/configure_general.h"
#include "lichii/configuration/configure_graphics.h"
#ifdef HAS_LSFG4
#include "lichii/configuration/lsfg4_panel.h"
#endif
#include "lichii/configuration/configure_graphics_advanced.h"
#include "lichii/configuration/configure_graphics_extensions.h"
#include "lichii/configuration/configure_hotkeys.h"
#include "lichii/configuration/configure_input.h"
#include "lichii/configuration/configure_input_player.h"
#include "lichii/configuration/configure_microphone.h"
#include "lichii/configuration/configure_network.h"
#include "lichii/configuration/configure_profile_manager.h"
#include "lichii/configuration/configure_system.h"
#include "lichii/configuration/configure_ui.h"
#include "lichii/configuration/configure_web.h"
#include "lichii/configuration/shared_widget.h"
#include "lichii/configuration/vibration_strengths.h"
#include "lichii/hotkeys.h"
#include "lichii/sent_reports.h"
#include "lichii/spotlight/big_picture.h"
#include "lichii/spotlight/dialog.h"
#include "lichii/spotlight/menu.h"
#include "lichii/spotlight/quick_settings.h"
#include "lichii/spotlight/settings_get_started.h"
#include "lichii/spotlight/settings_page.h"
#include "lichii/spotlight/theme.h"
#include "lichii/spotlight/top_bar.h"
#include "lichii/spotlight/widgets.h"
#include "lichii/util/util.h"
#include "qt_common/abstract/file_picker.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/config/shared_translation.h"
#include "qt_common/config/uisettings.h"
#include "qt_common/util/vk.h"
#include "ui_configure.h"

namespace {
using Spotlight::PresetCard;

class ColourSwatch final : public QAbstractButton {
public:
    ColourSwatch(QPushButton* source_, const QString& name) : source{source_} {
        setFixedSize(28, 28);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAccessibleName(name);
        setToolTip(name);
        connect(this, &QAbstractButton::clicked, source, &QAbstractButton::click);
        source->installEventFilter(this);
    }

protected:
    bool eventFilter(QObject* watched, QEvent* event) override {
        if (event->type() == QEvent::StyleChange) {
            update();
        }
        return QAbstractButton::eventFilter(watched, event);
    }

    void paintEvent(QPaintEvent*) override {
        static const QRegularExpression pattern(
            QStringLiteral("background-color:\\s*(#[0-9a-fA-F]{6})"));
        const auto match = pattern.match(source->styleSheet());
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool active = hasFocus() || underMouse();
        painter.setPen(QPen(active ? Spotlight::Color::Accent() : Spotlight::Color::Ink(70), 1.5));
        painter.setBrush(match.hasMatch() ? QColor(match.captured(1)) : QColor(Qt::transparent));
        painter.drawEllipse(QRectF(rect()).adjusted(1.5, 1.5, -1.5, -1.5));
    }

    void enterEvent(QEnterEvent* event) override {
        update();
        QAbstractButton::enterEvent(event);
    }

    void leaveEvent(QEvent* event) override {
        update();
        QAbstractButton::leaveEvent(event);
    }

private:
    QPushButton* source;
};
using Spotlight::SettingsPage;
namespace Color = Spotlight::Color;
namespace Tints = Spotlight::SettingsColor;

class BindingButton final : public QAbstractButton {
public:
    BindingButton(QString icon_, int width_) : icon{std::move(icon_)}, base_width{width_} {
        setProperty("bindingButton", true);
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
        setAttribute(Qt::WA_Hover);
        setFont(Spotlight::Font(11, 600));
        setFixedSize(sizeHint());
    }

    QSize sizeHint() const override {
        return {Scaled(base_width), Scaled(28)};
    }

    void SetBinding(QStringList keys_, bool set_) {
        keys = std::move(keys_);
        set = set_;
        update();
    }

    std::function<void(const QPoint&)> menu;

protected:
    void contextMenuEvent(QContextMenuEvent* event) override {
        if (menu) {
            menu(event->globalPos());
        }
    }

    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setFont(font());
        int x = 0;
        if (!icon.isEmpty()) {
            painter.drawPixmap(0, (height() - Scaled(14)) / 2,
                               Spotlight::IconPixmap(icon, Scaled(14), Color::TextSecondary(),
                                                     devicePixelRatioF()));
            x = Scaled(19);
        }
        const int start = x;
        const QColor fill = underMouse() ? Color::ControlHover() : Color::Control();
        for (const QString& key : keys) {
            const int cap =
                std::min(fontMetrics().horizontalAdvance(key) + Scaled(16), width() - x);
            const QRectF rect(x + 0.5, 2.5, cap - 1, height() - 5);
            painter.setPen(QPen(Color::Stroke(), 1));
            painter.setBrush(fill);
            painter.drawRoundedRect(rect, 7, 7);
            painter.setPen(set ? Color::Text() : Color::TextSecondary());
            painter.drawText(rect, Qt::AlignCenter,
                             fontMetrics().elidedText(key, Qt::ElideRight, cap - Scaled(12)));
            x += cap + 4;
        }
        if (hasFocus()) {
            painter.setPen(QPen(Color::Accent(), 1.5));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(QRectF(start - 2, 0.75, x - 4 - start + 4, height() - 1.5), 9,
                                    9);
        }
    }

private:
    int Scaled(int px) const {
        return qRound(px * font().pixelSize() / 11.0);
    }

    QString icon;
    int base_width;
    QStringList keys;
    bool set = false;
};

class LevelMeter final : public QWidget {
public:
    explicit LevelMeter(QProgressBar* source_) : source{source_} {
        setFixedSize(120, 8);
        connect(source, &QProgressBar::valueChanged, this, [this] { update(); });
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(QRectF(rect()), 4, 4);
        const int span = source->maximum() - source->minimum();
        const qreal ratio = span > 0 ? qreal(source->value() - source->minimum()) / span : 0.0;
        if (ratio > 0) {
            painter.setBrush(Color::Accent());
            painter.drawRoundedRect(QRectF(0, 0, width() * ratio, height()), 4, 4);
        }
    }

private:
    QProgressBar* source;
};

class ToggleSegments final : public QWidget {
public:
    explicit ToggleSegments(QList<std::pair<QString, QCheckBox*>> options_)
        : options{std::move(options_)} {
        setFixedHeight(38);
        setFocusPolicy(Qt::StrongFocus);
        setCursor(Qt::PointingHandCursor);
        setMouseTracking(true);
        for (const auto& option : options) {
            connect(option.second, &QCheckBox::toggled, this, [this] { update(); });
        }
        setFixedWidth(SegmentRect(static_cast<int>(options.size()) - 1).right() + 4);
    }

protected:
    void paintEvent(QPaintEvent*) override {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.setPen(Qt::NoPen);
        painter.setBrush(Color::Fill());
        painter.drawRoundedRect(QRectF(rect()), height() / 2.0, height() / 2.0);
        for (int i = 0; i < options.size(); ++i) {
            const QRect segment = SegmentRect(i);
            const bool on = options[i].second->isChecked();
            const bool usable = options[i].second->isEnabled();
            painter.setPen(Qt::NoPen);
            if (on || (i == hovered && usable)) {
                painter.setBrush(on ? Color::Accent() : Color::Fill());
                painter.drawRoundedRect(QRectF(segment), segment.height() / 2.0,
                                        segment.height() / 2.0);
            }
            if (hasFocus() && i == focused) {
                painter.setPen(QPen(Color::Text(), 1));
                painter.setBrush(Qt::NoBrush);
                painter.drawRoundedRect(QRectF(segment).adjusted(-1.5, -1.5, 1.5, 1.5),
                                        segment.height() / 2.0 + 1.5, segment.height() / 2.0 + 1.5);
            }
            painter.setPen(!usable ? Color::TextFaint() : on ? Color::OnAccent() : Color::Text());
            painter.setFont(Spotlight::Font(13, on ? 600 : 500));
            painter.drawText(segment, Qt::AlignCenter, options[i].first);
        }
    }

    void mousePressEvent(QMouseEvent* event) override {
        const int index = SegmentAt(event->position().toPoint());
        if (index >= 0) {
            focused = index;
            Toggle(index);
        }
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        const int index = SegmentAt(event->position().toPoint());
        if (index != hovered) {
            hovered = index;
            update();
        }
    }

    void leaveEvent(QEvent*) override {
        hovered = -1;
        update();
    }

    void keyPressEvent(QKeyEvent* event) override {
        switch (event->key()) {
        case Qt::Key_Left:
        case Qt::Key_Right:
            focused = std::clamp(focused + (event->key() == Qt::Key_Left ? -1 : 1), 0,
                                 static_cast<int>(options.size()) - 1);
            update();
            return;
        case Qt::Key_Space:
        case Qt::Key_Return:
        case Qt::Key_Enter:
            Toggle(focused);
            return;
        default:
            QWidget::keyPressEvent(event);
        }
    }

private:
    QRect SegmentRect(int index) const {
        const QFontMetrics metrics(Spotlight::Font(13, 600));
        int x = 3;
        for (int i = 0; i < index; ++i) {
            x += metrics.horizontalAdvance(options[i].first) + 28 + 2;
        }
        return QRect(x, 3, metrics.horizontalAdvance(options[index].first) + 28, 32);
    }

    int SegmentAt(const QPoint& point) const {
        for (int i = 0; i < options.size(); ++i) {
            if (SegmentRect(i).contains(point)) {
                return i;
            }
        }
        return -1;
    }

    void Toggle(int index) {
        if (auto* box = options[index].second; box->isEnabled()) {
            box->click();
        }
    }

    QList<std::pair<QString, QCheckBox*>> options;
    int hovered = -1;
    int focused = 0;
};

bool IsBuiltInFolder(const UISettings::GameDir& folder) {
    return folder.path == "SDMC" || folder.path == "UserNAND" || folder.path == "SysNAND";
}

} // namespace

ConfigureDialog::ConfigureDialog(QWidget* parent, HotkeyRegistry& registry_,
                                 InputCommon::InputSubsystem* input_subsystem_,
                                 std::vector<VkDeviceInfo::Record>& vk_device_records,
                                 Core::System& system_, QtConfig& config_, bool enable_web_config,
                                 ReportNews* news_)
    : QDialog(parent), ui{std::make_unique<Ui::ConfigureDialog>()}, registry(registry_),
      config{config_}, auto_preset{config.IsAutoGraphicsPreset()}, system{system_},
      devices{vk_device_records}, input_subsystem{input_subsystem_}, news{news_},
      builder{std::make_unique<ConfigurationShared::Builder>(this, !system_.IsPoweredOn())},
      applets_tab{
          [this] { return std::make_unique<ConfigureApplets>(system, nullptr, *builder, this); }},
      audio_tab{
          [this] { return std::make_unique<ConfigureAudio>(system, nullptr, *builder, this); }},
      cpu_tab{[this] { return std::make_unique<ConfigureCpu>(system, nullptr, *builder, this); }},
      debug_tab_tab{[this] { return std::make_unique<ConfigureDebugTab>(system, this); }},
      filesystem_tab{[this] { return std::make_unique<ConfigureFilesystem>(this); }},
      general_tab{std::make_unique<ConfigureGeneral>(system_, nullptr, *builder, this)},
      graphics_advanced_tab{[this] {
          auto tab = std::make_unique<ConfigureGraphicsAdvanced>(system, nullptr, *builder, this);
          if (expose_compute_option) {
              tab->ExposeComputeOption();
          }
          return tab;
      }},
      graphics_extensions_tab{[this] {
          return std::make_unique<ConfigureGraphicsExtensions>(system, nullptr, *builder, this);
      }},
      ui_tab{std::make_unique<ConfigureUi>(system_, this)},
      graphics_tab{std::make_unique<ConfigureGraphics>(
          system_, vk_device_records,
          [this] {
              expose_compute_option = true;
              if (auto* tab = graphics_advanced_tab.Built()) {
                  tab->ExposeComputeOption();
              }
          },
          [this](Settings::AspectRatio ratio, Settings::ResolutionSetup setup) {
              ui_tab->UpdateScreenshotInfo(ratio, setup);
          },
          nullptr, *builder, this)},
      hotkeys_tab{[this] {
          auto tab = std::make_unique<ConfigureHotkeys>(system.HIDCore(), input_subsystem, this);
          tab->Populate(registry);
          tab->hide();
          return tab;
      }},
      input_tab{[this] {
          auto tab = std::make_unique<ConfigureInput>(system, this);
          tab->hide();
          return tab;
      }},
      network_tab{[this] { return std::make_unique<ConfigureNetwork>(system, this); }},
      profile_tab{[this] {
          auto tab = std::make_unique<ConfigureProfileManager>(system, this);
          tab->hide();
          return tab;
      }},
      system_tab{
          [this] { return std::make_unique<ConfigureSystem>(system, nullptr, *builder, this); }},
      web_tab{std::make_unique<ConfigureWeb>(this)} {
    Settings::SetConfiguringGlobal(true);

    ui->setupUi(this);
    Spotlight::FadeInOnShow(this);

    web_tab->SetWebServiceConfigEnabled(enable_web_config);
    game_dirs = UISettings::values.game_dirs;
    general_tab->SetResetCallback([this] { done(QDialog::Rejected); });
    connect(ui_tab.get(), &ConfigureUi::LanguageChanged, this, &ConfigureDialog::OnLanguageChanged);

    ui->footer->setVisible(system.IsPoweredOn());
    const auto sources = FindPresetSources();
    if (sources.resolution != nullptr) {
        const auto sync = [this, sources] {
            if (!applying_preset) {
                auto_preset = CurrentPreset(sources) == 0;
                emit GraphicsPresetChanged();
            }
        };
        for (auto* combo : {sources.resolution, sources.filter, sources.aa, sources.device}) {
            if (combo != nullptr) {
                connect(combo, &QComboBox::currentIndexChanged, this, sync);
            }
        }
        connect(sources.frame_generation, &QCheckBox::toggled, this, sync);
        sync();
    }
    BuildSettings();
    ConfigurationShared::FitSettingsToScreen(this);
}

ConfigureDialog::~ConfigureDialog() = default;

void ConfigureDialog::ApplyConfiguration() {
    general_tab->ApplyConfiguration();
    ui_tab->ApplyConfiguration();
    if (background_tone != nullptr) {
        UISettings::values.background_tone = Spotlight::BackgroundTone();
    }
    if (start_big_picture != nullptr) {
        UISettings::values.big_picture_mode = start_big_picture->isChecked();
    }
    if (big_picture_boot_animation != nullptr) {
        UISettings::values.big_picture_boot_animation = big_picture_boot_animation->isChecked();
    }
    if (automatic_reports != nullptr &&
        automatic_reports->isChecked() != UISettings::values.automatic_reports.GetValue()) {
        UISettings::values.automatic_reports = automatic_reports->isChecked();
        UISettings::values.automatic_reports_asked = true;
    }
    if (auto* tab = system_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (auto* tab = profile_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (auto* tab = filesystem_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (input_initialized) {
        input_tab->ApplyConfiguration();
        if (rumble_mode) {
            Settings::values.enable_renhdrum.SetValue(rumble_mode->currentIndex() == 1);
        }
        ConfigurationShared::ApplyVibrationSliders(
            Settings::values.players,
            std::span<const int>(vibration_strength.constData(),
                                 static_cast<size_t>(vibration_strength.size())),
            std::span<bool>(vibration_touched.data(), static_cast<size_t>(vibration_touched.size())));
    }
    if (auto* tab = hotkeys_tab.Built()) {
        tab->ApplyConfiguration(registry);
    }
    if (auto* tab = cpu_tab.Built()) {
        tab->ApplyConfiguration();
    }
    graphics_tab->ApplyConfiguration();
    config.SetAutoGraphicsPreset(auto_preset);
    if (auto* tab = graphics_advanced_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (auto* tab = graphics_extensions_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (auto* tab = audio_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (auto* tab = debug_tab_tab.Built()) {
        tab->ApplyConfiguration();
    } else {
        ConfigureDebug::ApplyRuntimeState();
    }
    web_tab->ApplyConfiguration();
    if (auto* tab = network_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (auto* tab = applets_tab.Built()) {
        tab->ApplyConfiguration();
    }
    if (start_fullscreen != nullptr &&
        UISettings::values.fullscreen.GetValue() != start_fullscreen->isChecked()) {
        UISettings::values.fullscreen.SetValue(start_fullscreen->isChecked());
        emit FullscreenOnStartChanged(start_fullscreen->isChecked());
    }
    if (game_dirs_changed) {
        UISettings::values.game_dirs = game_dirs;
        game_dirs_changed = false;
    }
    if (scan_game_folders != nullptr) {
        Settings::values.ext_content_from_game_dirs.SetValue(scan_game_folders->isChecked());
    }
    system.ApplySettings();
    Settings::LogSettings();
}

void ConfigureDialog::RestoreInputConfiguration() {
    if (input_initialized) {
        input_tab->RestoreConfiguration();
    }
}

void ConfigureDialog::changeEvent(QEvent* event) {
    if (event->type() == QEvent::LanguageChange) {
        ui->retranslateUi(this);
    }
    QDialog::changeEvent(event);
}

#ifdef Q_OS_WIN
bool ConfigureDialog::event(QEvent* event) {
    Spotlight::WindowsWindowFrame::HandleEvent(*this, event);
    return QDialog::event(event);
}

bool ConfigureDialog::nativeEvent(const QByteArray& event_type, void* message, qintptr* result) {
    if (event_type == QByteArrayLiteral("windows_generic_MSG") && Spotlight::ClientFrame() &&
        window_frame.HandleMessage(*this, message, result)) {
        return true;
    }
    return QDialog::nativeEvent(event_type, message, result);
}
#endif

void ConfigureDialog::reject() {
    accept();
}

void ConfigureDialog::OnLanguageChanged(const QString& locale) {
    emit LanguageChanged(locale);
    ApplyConfiguration();
    follow_up = FollowUp::Reopen;
    accept();
}

void ConfigureDialog::SetGameScope(const QString& title, std::function<void()> open) {
    auto* scope = settings_page->ScopeButton();
    auto* menu = new Spotlight::Menu(scope);
    menu->AddHeading(tr("Defaults for every game"), Spotlight::Menu::Heading::Label);
    menu->addAction(Spotlight::Icon(u"check", Color::Accent(), 16), tr("Global settings"));
    if (open) {
        auto* game =
            menu->addAction(Spotlight::Icon(u"game-controller", Color::MenuInk(), 16), title);
        connect(game, &QAction::triggered, this, [this, open = std::move(open)] {
            accept();
            open();
        });
    } else {
        menu->AddHeading(tr("Select a game in the library to edit its settings."),
                         Spotlight::Menu::Heading::Label);
    }
    connect(scope, &QAbstractButton::clicked, menu,
            [scope, menu] { menu->popup(scope->mapToGlobal(QPoint(0, scope->height()))); });
}

void ConfigureDialog::ShowProfiles() {
    settings_page->SetTab(system_category, tr("Profiles"));
}

void ConfigureDialog::ShowBugReports() {
    settings_page->SetTab(diagnostics_category, tr("Bug reports"));
}

void ConfigureDialog::BuildSettings() {
    Spotlight::UseClientFrame(this);
    settings_page = new SettingsPage(this, false);
    for (const char* name :
         {"label_external_desc", "external_content_list", "add_external_dir_button",
          "remove_external_dir_button"}) {
        general_tab->findChild<QWidget*>(QLatin1String(name))->setProperty("spotlightBound", true);
    }
    ui->verticalLayout->setContentsMargins(0, 0, 0, 0);
    ui->verticalLayout->setSpacing(0);
    ui->verticalLayout->addWidget(settings_page);
    settings_page->SetFooter(ui->footer);
    connect(settings_page, &SettingsPage::BackRequested, this, &QDialog::accept);

    const int quick = settings_page->AddQuickCategory();
    const int graphics =
        settings_page->AddCategory(tr("Graphics"), {}, QStringLiteral("monitor"), Tints::Gold());
    system_category =
        settings_page->AddCategory(tr("System"), {}, QStringLiteral("hard-drives"), Tints::Green());
    const int cpu = settings_page->AddCategory(tr("CPU"), {}, QStringLiteral("cpu"), Tints::Blue());
    const int audio =
        settings_page->AddCategory(tr("Audio"), {}, QStringLiteral("speaker-high"), Tints::Blue());
    controls_category = settings_page->AddCategory(
        tr("Controls"), {}, QStringLiteral("game-controller"), Tints::Lavender());
    settings_page->AddDivider();
    general_category = settings_page->AddCategory(tr("General"), {}, QStringLiteral("gear-six"),
                                                  Color::TextSoft());
    const int controls = controls_category;
    const int general = general_category;
    const int hotkeys = settings_page->AddCategory(tr("Hotkeys"), {}, QStringLiteral("keyboard"),
                                                   Color::AccentLight());
    diagnostics_category =
        settings_page->AddCategory(tr("Diagnostics"), {}, QStringLiteral("bug"), Tints::Gold());
    const int diagnostics = diagnostics_category;
    if (news) {
        // Until the list of reports is built and counts them itself
        const auto show_dot = [this, diagnostics] {
            settings_page->SetBadge(diagnostics, {}, news->HasUnseen());
        };
        show_dot();
        news_dot = connect(news, &ReportNews::Changed, settings_page, show_dot);
    }
    auto* reset = general_tab->findChild<QPushButton*>(QStringLiteral("button_reset_defaults"));
    settings_page->ResetButton()->setEnabled(!system.IsPoweredOn() && reset->isEnabled());
    connect(settings_page->ResetButton(), &QAbstractButton::clicked, reset,
            &QAbstractButton::click);
    settings_page->SetProfileWidget(profile_tab->CreateSwitcher([this] { ShowProfiles(); }));
    settings_page->SetBuilder(quick, [this, quick, graphics] {
        auto* review = new Spotlight::PillButton(tr("Save & review"), {},
                                                 Spotlight::PillButton::Kind::Accent);
        review->setProperty("spotlightManageRow", true);
        review->setEnabled(!system.IsPoweredOn());
        auto* detail = SettingsPage::AddRow(
            settings_page->AddSection(quick), tr("Apply recommended settings"),
            review->isEnabled()
                ? tr("Saves your edits first. If you apply, all games use these settings instead "
                     "of their own.")
                : tr("Stop the game to apply recommended settings."),
            QStringLiteral("magic-wand"), Tints::Lavender(), review);
        review->setAccessibleDescription(detail->text());
        const auto key = QStringLiteral("recommended_settings");
        SettingsPage::RowOf(detail)->setProperty("settingKey", key);
        settings_page->SetSearchAliases(key, {tr("best settings")});
        connect(review, &QAbstractButton::clicked, this, [this] {
            follow_up = FollowUp::ReviewRecommendedSettings;
            accept();
        });
        Spotlight::AddQuickSettings(
            settings_page, quick, graphics_tab.get(), graphics_extensions_tab.get(),
            system_tab.get(), false,
            [this, graphics] { settings_page->SetTab(graphics, tr("Frame rate")); },
            [this, graphics] { settings_page->SetTab(graphics, tr("Advanced graphics")); });
    });

    for (QWidget* page :
         std::initializer_list<QWidget*>{general_tab.get(), ui_tab.get(), web_tab.get()}) {
        page->hide();
    }
    for (const auto& [category, make, name] :
         std::initializer_list<std::tuple<int, std::function<QWidget*()>, QString>>{
             {general, [this] { return general_tab.get(); }, tr("General")},
             {general, [this] { return ui_tab.get(); }, tr("UI")},
             {general, [this] { return web_tab.get(); }, tr("Web")},
             {diagnostics, [this] { return debug_tab_tab.get(); }, tr("Debug")},
             {system_category, [this] { return system_tab.get(); }, tr("System")},
             {system_category, [this] { return network_tab.get(); }, tr("Network")},
             {system_category, [this] { return filesystem_tab.get(); }, tr("Filesystem")},
             {system_category, [this] { return applets_tab.get(); }, tr("Applets")},
             {cpu, [this] { return cpu_tab.get(); }, tr("CPU")},
             {audio, [this] { return audio_tab.get(); }, tr("Audio")},
         }) {
        settings_page->AddPage(category, make, name);
    }

    settings_page->SetBuilder(general,
                              [this, general, controls] { BuildGeneral(general, controls); });
    settings_page->SetBuilder(system_category, [this] { BuildSystem(system_category); });

    using Spotlight::AdvancedSection;
    settings_page->SetAdvancedSections(
        cpu,
        {
            AdvancedSection{
                {},
                {},
                {QStringLiteral("cpu_accuracy|%1|%2")
                     .arg(tr("Accuracy"), tr("Auto, Accurate, Unsafe or Paranoid. Unsafe trades "
                                             "accuracy for speed.")),
                 QStringLiteral("cpu_ticks|%1|%2")
                     .arg(tr("Custom CPU ticks"), tr("Off uses the game’s timing")),
                 QStringLiteral("cpu_backend|%1").arg(tr("Backend")),
#ifdef ARCHITECTURE_x86_64
                 QStringLiteral("static_cpu|%1|%2")
                     .arg(tr("Compile CPU code at startup"),
                          tr("For 64-bit games with shared multicore Dynarmic. Uses more time and memory at startup.")),
#endif
                 QStringLiteral("yield_backoff|%1|%2")
                     .arg(tr("Back off spinning threads"),
                          tr("Gives the host CPU core away when a guest thread spins on empty yields"))},
                tr("CPU")},
        },
        {QStringLiteral("cpuopt_unsafe_host_mmu"), QStringLiteral("cpuopt_unsafe_unfuse_fma"),
         QStringLiteral("cpuopt_unsafe_reduce_fp_error"),
         QStringLiteral("cpuopt_unsafe_ignore_standard_fpcr"),
         QStringLiteral("cpuopt_unsafe_inaccurate_nan"),
         QStringLiteral("cpuopt_unsafe_fastmem_check"),
         QStringLiteral("cpuopt_unsafe_ignore_global_monitor")});
    settings_page->SetBuilder(cpu, [this] {
        // A config that holds Debugging keeps it until the player picks another accuracy.
        if (auto* accuracy = SettingsPage::Editor(cpu_tab.get(), Settings::values.cpu_accuracy);
            accuracy && accuracy->combobox) {
            const int debugging =
                accuracy->combobox->findData(static_cast<u32>(Settings::CpuAccuracy::Debugging));
            if (debugging != -1 && debugging != accuracy->combobox->currentIndex()) {
                accuracy->combobox->removeItem(debugging);
            }
        }
    });

    settings_page->SetAdvancedSections(
        audio,
        {AdvancedSection{
            {},
            {},
            {QStringLiteral("output_engine|%1|%2")
                 .arg(tr("Output engine"), tr("Auto picks an available audio backend")),
             QStringLiteral("output_device|%1").arg(tr("Output device")),
             QStringLiteral("volume|%1|%2")
                 .arg(tr("Volume"), tr("Every game; a game can set its own")),
             QStringLiteral("audio_muted|%1").arg(tr("Mute")),
             QStringLiteral("muteWhenInBackground|%1")
                 .arg(tr("Mute when Lichii is in the background"))},
            tr("Audio")}},
        {QStringLiteral("sound_index")});

    settings_page->SetBuilder(hotkeys, [this, hotkeys] { BuildShortcuts(hotkeys); });
    settings_page->SetBuilder(diagnostics, [this, diagnostics] { BuildDiagnostics(diagnostics); });
    SetupGraphics(graphics);
    SetupControls(controls);
    settings_page->SetCategory(quick);
}

void ConfigureDialog::SetupGraphics(int graphics) {
    using Spotlight::AdvancedSection;
    const QString main = tr("Picture");
    const QString frame_rate = tr("Frame rate");
    const QString textures = tr("Textures & video");
    const QString effects = tr("Effects");
    const QString advanced = tr("Advanced graphics");
    const QString extras = tr("Vulkan");
    QStringList removed_settings{QStringLiteral("resolution_setup"),
                                 QStringLiteral("fps_limit"),
                                 QStringLiteral("game_dlss_network"),
                                 QStringLiteral("nvidia_dlss"),
                                 QStringLiteral("amd_fsr4"),
                                 QStringLiteral("anti_aliasing"),
                                 QStringLiteral("ocarina_fsr"),
                                 QStringLiteral("oot_anti_aliasing"),
                                 QStringLiteral("mkw_30fps"),
                                 QStringLiteral("mkw_60fps"),
                                 QStringLiteral("mkw_60fps_fallback"),
                                 QStringLiteral("mkw_dynamic_fps"),
                                 QStringLiteral("hyrule_dynamic_fps"),
                                 QStringLiteral("hyrule_30fps"),
                                 QStringLiteral("fe_60fps"),
                                 QStringLiteral("fe_60fps_fallback"),
                                 QStringLiteral("frame_gen_dump_flow"),
                                 QStringLiteral("use_asynchronous_gpu_emulation"),
                                 QStringLiteral("bg_button"),
                                 QStringLiteral("use_disk_shader_cache"),
                                 QStringLiteral("use_vulkan_driver_pipeline_cache"),
                                 QStringLiteral("barrier_feedback_loops"),
                                 QStringLiteral("vertex_input_dynamic_state"),
                                 QStringLiteral("async_presentation"),
                                 QStringLiteral("native_compute_write_mark"),
                                 QStringLiteral("gpu_unswizzle_texture_size"),
                                 QStringLiteral("gpu_unswizzle_stream_size"),
                                 QStringLiteral("gpu_unswizzle_chunk_size")};
#ifndef _WIN32
    removed_settings.append(QStringLiteral("frame_gen_flyhigh_gpu_priority"));
#endif
    QList<AdvancedSection> sections{
            AdvancedSection{{},
                            {},
                            {QStringLiteral("graphics_preset"), QStringLiteral("resolution_setup"),
                             QStringLiteral("scaling_filter|%1").arg(tr("Scaling filter")),
                             QStringLiteral(">fsr_sharpening_slider|%1").arg(tr("RCAS sharpness")),
                             QStringLiteral("anti_aliasing"),
                             QStringLiteral("aspect_ratio|%1").arg(tr("Aspect ratio")),
                             QStringLiteral("fullscreen_mode|%1").arg(tr("Fullscreen mode")),
                             QStringLiteral("fullscreen_on_start"),
                             QStringLiteral("graphics_path|%1|%2")
                                 .arg(tr("Graphics path"), ConfigurationShared::GraphicsPathDescription()),
                             QStringLiteral("backend|%1").arg(tr("Graphics API")),
                             QStringLiteral("vulkan_device|%1").arg(tr("GPU"))},
                            main},
            AdvancedSection{
                {},
                {},
                {QStringLiteral("fps_limit|%1|%2").arg(tr("Max FPS"), tr("Auto follows the game")),
                 QStringLiteral("nx2_frame_rate_limit|%1|%2")
                     .arg(tr("Display refresh rate"),
                          tr("Refresh rate reported to Switch 2 games, not a second FPS cap.")),
                 QStringLiteral("frame_pacing_mode|%1|%2")
                     .arg(tr("Frame pacing override"),
                          tr("Overrides the host presenter. Auto follows Max FPS.")),
                 QStringLiteral("use_vsync|%1").arg(tr("VSync"))},
                frame_rate},
            AdvancedSection{
                tr("Upscaling"),
                {},
                {QStringLiteral("game_upscaling"),
                 QStringLiteral("nvidia_dlss_quality|%1").arg(tr("NVIDIA DLSS quality")),
                 QStringLiteral("nvidia_dlss_preset|%1").arg(tr("NVIDIA DLSS model preset")),
                 QString{}},
                main},
            AdvancedSection{
                tr("Frame generation"),
                {},
                {QStringLiteral("frame_gen|%1|%2")
                     .arg(tr("Frame generation"),
                          tr("Smoother motion, but controls may feel slower")),
                 QStringLiteral("frame_gen_type|%1").arg(tr("Type")),
#ifdef HAS_LSFG4
                 QStringLiteral("lsfg4_model"),
#endif
                 QStringLiteral("frame_gen_multiplier|%1").arg(tr("Multiplier")),
                 QStringLiteral("frame_gen_target_rate|%1|%2")
                     .arg(tr("Target frame rate"),
                          tr("Frame generation only. 0 uses the multiplier.")),
                 QStringLiteral("frame_gen_flow_scale_auto|%1|%2")
                     .arg(tr("Flow scale"), tr("With Auto off, set the scale manually")),
                 QStringLiteral(">frame_gen_flow_scale"),
                 QStringLiteral("frame_gen_queue_target|%1").arg(tr("Queue target")),
                 QStringLiteral("frame_gen_flyhigh_protect_hud|%1|%2")
                     .arg(tr("Keep the HUD still"), tr("FlyHigh only")),
                 QStringLiteral("frame_gen_flyhigh_precise_motion|%1|%2")
                     .arg(tr("Precise motion"), tr("FlyHigh only. More GPU time per pair")),
                 QStringLiteral("frame_gen_flyhigh_gpu_priority|%1|%2")
                     .arg(tr("GPU priority"), tr("FlyHigh only. Windows only"))},
                frame_rate},
            AdvancedSection{
                {},
                {},
                {QStringLiteral("use_asynchronous_shaders|%1|%2")
                     .arg(tr("Async shader compilation"),
                          tr("Less stutter, but objects may briefly disappear.")),
                 QStringLiteral("skip_cpu_inner_invalidation|%1|%2")
                     .arg(tr("Skip CPU inner invalidation"),
                          tr("Reduces CPU work but can cause games to hang.")),
                 QStringLiteral("gpu_accuracy|%1|%2")
                     .arg(tr("GPU mode"), tr("The first thing to try for missing effects")),
                 QStringLiteral("dma_accuracy|%1").arg(tr("DMA accuracy")),
                 QStringLiteral("gpu_fence_behavior|%1").arg(tr("GPU fence behaviour"))},
                advanced},
            AdvancedSection{
                tr("Shaders"),
                {},
                {QStringLiteral("precache_shaders|%1")
                     .arg(tr("Precache shaders before a game starts")),
                 QStringLiteral("build_all_cached_shaders|%1|%2")
                     .arg(tr("Build all cached shaders first"), tr("Longer start, fewer hitches")),
                 QStringLiteral("native_async_draws|%1")
                     .arg(tr("Switch 2 draws with unbuilt shaders")),
                 QStringLiteral(">native_pipeline_wait_ms|%1").arg(tr("Wait per frame")),
                 QStringLiteral("skip_unbuilt_mesh_draws|%1")
                     .arg(tr("Skip Switch 2 mesh draws with unbuilt shaders"))},
                advanced},
            AdvancedSection{tr("Textures and memory"),
                            {},
                            {QStringLiteral("accelerate_astc|%1").arg(tr("ASTC decoding")),
                             QStringLiteral("astc_recompression|%1").arg(tr("ASTC recompression")),
                             QStringLiteral("vram_usage_mode|%1").arg(tr("VRAM use")),
                             QStringLiteral("max_anisotropy|%1").arg(tr("Anisotropic filtering"))},
                            textures},
            AdvancedSection{tr("Video"),
                            {},
                            {QStringLiteral("nvdec_emulation|%1").arg(tr("Video decoding (NVDEC)")),
                             QStringLiteral("use_video_framerate|%1")
                                 .arg(tr("Match video playback frame rate"))},
                            textures},
            AdvancedSection{
                tr("Sync and pacing"),
                {},
                {QStringLiteral("sync_memory_operations|%1").arg(tr("Sync memory operations")),
                 QStringLiteral("use_reactive_flushing|%1").arg(tr("Reactive flushing")),
                 QStringLiteral("enable_buffer_history|%1").arg(tr("Buffer history")),
                 QStringLiteral("enable_compute_pipelines|%1|%2")
                     .arg(tr("Compute pipelines"), tr("Intel Vulkan driver only"))},
                advanced},
            AdvancedSection{
                tr("Performance"),
                {},
                {QStringLiteral("force_max_clock|%1|%2")
                     .arg(tr("Force maximum GPU clocks"), tr("Uses more power")),
                 QStringLiteral("render_thread|%1|%2")
                     .arg(tr("Render thread"), tr("Splits Vulkan recording onto a separate core"))},
                advanced},
            AdvancedSection{
                tr("Hacks"),
                tr("Changing these from their default may cause issues"),
                {QStringLiteral("fix_bloom_effects|%1|%2")
                     .arg(tr("Fix bloom effects"), tr("For games with incorrect bloom")),
                 QStringLiteral("gpu_unswizzle_enabled|%1").arg(tr("GPU unswizzle")),
                 QStringLiteral("pin_gpu_threads|%1")
                     .arg(tr("Pin GPU threads to their own cores"))},
                advanced},
            AdvancedSection{
                tr("HDR"),
                {},
                {QStringLiteral("hdr_mode|%1|%2")
                     .arg(tr("HDR output"), tr("Needs an HDR-capable display and Vulkan")),
                 QStringLiteral("hdr_swapchain|%1").arg(tr("HDR format")),
                 QStringLiteral("hdr_reference_white|%1").arg(tr("Reference white")),
                 QStringLiteral("hdr_peak_luminance|%1").arg(tr("Peak brightness"))},
                effects},
            AdvancedSection{
                tr("Post-processing"),
                {},
                {QStringLiteral("post_shader_enabled|%1").arg(tr("Post-processing effects"))},
                effects},
            AdvancedSection{
                tr("Vulkan extensions"),
                {},
                {QStringLiteral("dyna_state|%1|%2")
                     .arg(tr("Extended dynamic state"), tr("Unavailable on macOS")),
                 QStringLiteral("mesh_shaders|%1").arg(tr("Mesh shaders")),
                 QStringLiteral("sample_shading_fraction|%1").arg(tr("Sample shading"))},
                extras},
    };
    if (Spotlight::IsBigPictureActive()) {
        const QStringList order{main, frame_rate, textures, effects, advanced, extras};
        std::stable_sort(sections.begin(), sections.end(), [&order](const auto& a, const auto& b) {
            return order.indexOf(a.chip) < order.indexOf(b.chip);
        });
    }
    settings_page->SetAdvancedSections(graphics, std::move(sections), removed_settings);
    settings_page->SetBuilder(graphics, [this, graphics] { BuildGraphics(graphics); });
    settings_page->AddPage(graphics, graphics_tab.get(), main);
    settings_page->AddPage(graphics, [this] { return graphics_advanced_tab.get(); }, advanced);
    settings_page->AddPage(graphics, [this] { return graphics_extensions_tab.get(); }, extras);
}

void ConfigureDialog::SetupControls(int controls) {
    using Spotlight::AdvancedSection;
    QList<AdvancedSection> sections;
    for (int i = 0; i < 8; ++i) {
        const QString chip = tr("Player %1").arg(i + 1);
        const auto key = [i](const char* name) {
            return QStringLiteral("player%1_%2").arg(i + 1).arg(QLatin1String(name));
        };
        sections.append({{},
                         {},
                         {key("connected"), key("type"), key("device"), key("direct_joycons"),
                          key("profile"), key("map")},
                         chip});
        sections.append({tr("Vibration"),
                         {},
                         {key("vibration"), key("rumble_mode"), key("vibration_strength"),
                          key("vibration_options")},
                         chip});
        sections.append({tr("Console mode"), {}, {key("console_mode")}, chip});
        sections.append({tr("Motion"), {}, {key("motion"), key("motion_touch")}, chip});
    }
    const QString advanced = tr("Advanced");
    QStringList colours;
    for (int i = 0; i < 8; ++i) {
        colours.append(QStringLiteral("joycon_colours_%1").arg(i + 1));
    }
    sections.append({tr("Joy-Con colours"),
                     tr("Left body, left buttons, right body, right buttons"), colours, advanced});
    sections.append(
        {tr("Emulated devices"),
         {},
         {QStringLiteral("keyboard_enabled|%1").arg(tr("Keyboard")),
          QStringLiteral("mouse_enabled|%1").arg(tr("Mouse")),
          QStringLiteral("joycon2_mouse_left|%1|%2")
              .arg(tr("Use left Joy-Con 2 for mouse mode"), tr("Restart the game after changing")),
          QStringLiteral("joycon2_mouse_both_hands_button|%1").arg(tr("Both hands")),
          QStringLiteral("touchscreen_advanced"),
          QStringLiteral("enable_ring_controller|%1").arg(tr("Ring Controller")),
          QStringLiteral("debug_enabled|%1").arg(tr("Debug controller")),
          QStringLiteral("enable_ir_sensor|%1").arg(tr("Infrared Camera"))},
         advanced});
    sections.append({tr("Other"),
                     {},
                     {QStringLiteral("emulate_analog_keyboard|%1")
                          .arg(tr("Emulate analog with keyboard input")),
                      QStringLiteral("enable_raw_input|%1|%2")
                          .arg(tr("XInput 8 player support"),
                               tr("Disables the web applet. Requires restarting Lichii.")),
                      QStringLiteral("enable_udp_controller|%1|%2")
                          .arg(tr("UDP controllers"), tr("Not needed for motion")),
                      QStringLiteral("controller_navigation|%1").arg(tr("Controller navigation")),
                      QStringLiteral("enable_joycon_driver|%1|%2")
                          .arg(tr("Direct Joy-Con driver"), tr("Requires restarting Lichii")),
                      QStringLiteral("enable_joycon2link_direct|%1|%2")
                          .arg(tr("JoyCon2Link Direct"), tr("Requires restarting Lichii")),
                      QStringLiteral("enable_procon_driver|%1|%2")
                          .arg(tr("Direct Pro Controller driver"),
                               tr("Experimental. Requires restarting Lichii.")),
                      QStringLiteral("random_amiibo_id|%1").arg(tr("Random amiibo ID")),
                      QStringLiteral("disable_wgi_xinput|%1|%2")
                          .arg(tr("Disable SDL WGI/XInput"), tr("Requires restarting Lichii")),
                      QStringLiteral("enable_all_controllers")},
                     advanced});
    const QString microphone = tr("Microphone");
    sections.append({microphone,
                     {},
                     {QStringLiteral("microphone_device"), QStringLiteral("microphone_volume"),
                      QStringLiteral("microphone_level")},
                     microphone});
    settings_page->SetAdvancedSections(controls, sections, {QStringLiteral("buttonMotionTouch")});
    settings_page->SetBuilder(controls, [this, controls] { BuildControls(controls); });
}

void ConfigureDialog::BuildSystem(int system_page) {
    using Spotlight::AdvancedSection;
    const auto system_tab_name = tr("Console");
    const auto profiles_tab_name = tr("Profiles");
    const auto network_tab_name = tr("Network");
    const auto filesystem_tab_name = tr("Filesystem");
    const auto applets_tab_name = tr("Applets");

    add_profile = new Spotlight::PillButton(tr("Add a profile"), QStringLiteral("plus"));
    connect(add_profile, &QAbstractButton::clicked, this, [this] { profile_tab->AddUser(); });

    settings_page->SetAdvancedSections(
        system_page,
        {
            AdvancedSection{{},
                            {},
                            {QStringLiteral("use_docked_mode"),
                             QStringLiteral("language_index|%1|%2")
                                 .arg(tr("Language"), tr("The language games use")),
                             QStringLiteral("region_index"),
                             QStringLiteral("time_zone_index|%1").arg(tr("Time zone")),
                             QStringLiteral("custom_rtc|%1").arg(tr("Custom clock")),
                             QStringLiteral("rng_seed|%1").arg(tr("RNG seed")),
                             QStringLiteral("device_name|%1").arg(tr("Device name")),
                             QStringLiteral("fast_cpu_time|%1").arg(tr("CPU clocks")),
                             QStringLiteral("fast_gpu_time|%1").arg(tr("GPU clocks"))},
                            system_tab_name},
            AdvancedSection{
                {},
                {},
                {QStringLiteral("speed_limit|%1|%2")
                     .arg(tr("Game speed"), tr("100% is full speed")),
                 QStringLiteral("turbo_speed_limit|%1").arg(tr("Turbo speed")),
                 QStringLiteral("slow_speed_limit|%1").arg(tr("Slow speed")),
                 QStringLiteral("sync_core_speed|%1").arg(tr("Synchronise core speed")),
                 QStringLiteral("use_multi_core|%1|%2")
                     .arg(tr("Multicore CPU emulation"), tr("Off is for diagnosing crashes")),
                 QStringLiteral("memory_layout_mode|%1|%2")
                     .arg(tr("Memory layout"),
                          tr("Switch 1 games. Switch 2 games always get 12 GB."))},
                tr("Core")},

            AdvancedSection{tr("Users"),
                            system.IsPoweredOn()
                                ? tr("Changes reach the running game after it restarts")
                                : QString{},
                            {QStringLiteral("profiles")},
                            profiles_tab_name,
                            add_profile},
            AdvancedSection{tr("When a game starts"),
                            {},
                            {QStringLiteral("select_user_on_boot")},
                            profiles_tab_name},

            AdvancedSection{
                tr("General"),
                {},
                {QStringLiteral("network_interface"),
                 QStringLiteral("airplane_mode|%1|%2")
                     .arg(tr("Airplane mode"),
                          tr("Tells games you're offline unless you're in a room")),
                 QStringLiteral("block_game_network"),
                 QStringLiteral("lan_play|%1|%2")
                     .arg(tr("LAN play"), tr("Find players on your network and in rooms"))},
                network_tab_name},
            AdvancedSection{tr("Host redirect"),
                            tr("Unavailable while a game runs"),
                            {QStringLiteral("online_service_redirect"),
                             QStringLiteral(">redirect_hosts|%1").arg(tr("Host names")),
                             QStringLiteral(">redirect_server|%1").arg(tr("Server address")),
                             QStringLiteral(">redirect_ca|%1").arg(tr("CA certificate")),
                             QStringLiteral(">redirect_ca_browse"),
                             QStringLiteral(">redirect_loopback_only|%1")
                                 .arg(tr("Block all other network access"))},
                            network_tab_name},

            AdvancedSection{tr("Storage directories"),
                            tr("Moving these does not move the files"),
                            {QStringLiteral("nand_directory_edit|%1").arg(tr("NAND")),
                             QStringLiteral("sdmc_directory_edit|%1").arg(tr("SD card")),
                             QStringLiteral("save_directory_edit|%1").arg(tr("Save data"))},
                            filesystem_tab_name},
            AdvancedSection{tr("Patch manager"),
                            {},
                            {QStringLiteral("load_path_edit|%1").arg(tr("Mod load root"))},
                            filesystem_tab_name},
            AdvancedSection{
                tr("Caching"),
                {},
                {QStringLiteral("cache_game_list|%1").arg(tr("Cache game list metadata")),
                 QStringLiteral("reset_game_list_cache")},
                filesystem_tab_name},

            AdvancedSection{
                tr("Applet mode preference"),
                tr("Lichii's own version of each console applet, or the real one"),
                {QStringLiteral("cabinet_applet_mode|%1").arg(tr("Amiibo editor")),
                 QStringLiteral("controller_applet_mode|%1").arg(tr("Controller configuration")),
                 QStringLiteral("error_applet_mode|%1").arg(tr("Error")),
                 QStringLiteral("player_select_applet_mode|%1").arg(tr("Player select")),
                 QStringLiteral("swkbd_applet_mode|%1").arg(tr("Software keyboard")),
                 QStringLiteral("mii_edit_applet_mode|%1").arg(tr("Mii Edit")),
                 QStringLiteral("web_applet_mode|%1").arg(tr("Online web")),
                 QStringLiteral("photo_viewer_applet_mode|%1").arg(tr("Photo viewer")),
                 QStringLiteral("offline_web_applet_mode|%1").arg(tr("Offline web")),
                 QStringLiteral("enable_overlay|%1").arg(tr("Overlay applet"))},
                applets_tab_name},
        },
        {QStringLiteral("data_erase_applet_mode"),
         QStringLiteral("net_connect_applet_mode"),
         QStringLiteral("shop_applet_mode"),
         QStringLiteral("login_share_applet_mode"),
         QStringLiteral("wifi_web_auth_applet_mode"),
         QStringLiteral("my_page_applet_mode"),
         QStringLiteral("gamecard_inserted"),
         QStringLiteral("gamecard_current_game"),
         QStringLiteral("gamecard_path_edit"),
         QStringLiteral("gamecard_path_button"),
         QStringLiteral("dump_path_edit"),
         QStringLiteral("dump_path_button"),
         QStringLiteral("dump_nso"),
         QStringLiteral("dump_exefs"),
         QStringLiteral("nextendo_enabled"),
         QStringLiteral("nextendo_profile"),
         QStringLiteral("nextendo_sync_profile"),
         QStringLiteral("nextendo_client_id"),
         QStringLiteral("nextendo_sign_in"),
         QStringLiteral("nextendo_sign_out"),
         QStringLiteral("nextendo_friend_list"),
         QStringLiteral("nextendo_accept"),
         QStringLiteral("nextendo_decline"),
         QStringLiteral("nextendo_remove"),
         QStringLiteral("nextendo_add_code"),
         QStringLiteral("nextendo_add")});

    EnsureInput();
    settings_page->AddAdvancedRow(system_page, QStringLiteral("use_docked_mode"),
                                  tr("Console mode"), {}, input_tab->BindConsoleMode());

    auto* language = SettingsPage::Editor(system_tab.get(), Settings::values.language_index);
    auto* region = SettingsPage::Editor(system_tab.get(), Settings::values.region_index);
    auto* invalid = system_tab->findChild<QLabel*>(QStringLiteral("label_warn_invalid_locale"));
    if (region != nullptr) {
        auto* detail =
            settings_page->AddAdvancedRow(system_page, QStringLiteral("region_index"), tr("Region"),
                                          {}, SettingsPage::BindSetting(region));
        if (detail != nullptr && language != nullptr && invalid != nullptr) {
            detail->setText(tr("This language isn't valid for this region"));
            const auto check = [detail, invalid] { detail->setVisible(!invalid->isHidden()); };
            check();
            for (auto* combo : {language->combobox, region->combobox}) {
                connect(combo, &QComboBox::currentIndexChanged, detail, check);
            }
        }
    }

    auto* users = new QWidget;
    users->setObjectName(QStringLiteral("profileList"));
    profile_rows = new QVBoxLayout(users);
    profile_rows->setContentsMargins(0, 0, 0, 0);
    profile_rows->setSpacing(0);
    settings_page->AddAdvancedWidget(system_page, QStringLiteral("profiles"), users, {});
    auto* model = profile_tab->Model();
    connect(model, &QAbstractItemModel::rowsInserted, this, &ConfigureDialog::RebuildProfiles);
    connect(model, &QAbstractItemModel::rowsRemoved, this, &ConfigureDialog::RebuildProfiles);
    connect(model, &QAbstractItemModel::dataChanged, this, &ConfigureDialog::RebuildProfiles);
    connect(profile_tab.get(), &ConfigureProfileManager::CurrentUserChanged, this,
            &ConfigureDialog::RebuildProfiles);
    RebuildProfiles();
    if (auto* ask =
            SettingsPage::Editor(general_tab.get(), UISettings::values.select_user_on_boot)) {
        settings_page->AddAdvancedRow(
            system_page, QStringLiteral("select_user_on_boot"), tr("Ask for a profile"),
            tr("Pick who plays each time a game starts"), SettingsPage::BindSetting(ask));
    }

    if (auto* adapter = network_tab->findChild<QComboBox*>(QStringLiteral("network_interface"))) {
        auto* detail = settings_page->AddAdvancedRow(
            system_page, QStringLiteral("network_interface"), tr("Network adapter"),
            network_tab->NetworkInterfaceNote(), SettingsPage::BindCombo(adapter));
        if (detail != nullptr) {
            connect(adapter, &QComboBox::activated, detail,
                    [this, detail] { detail->setText(network_tab->NetworkInterfaceNote()); });
        }
    }

    if (auto* reset =
            filesystem_tab->findChild<QAbstractButton*>(QStringLiteral("reset_game_list_cache"))) {
        settings_page->AddAdvancedRow(system_page, QStringLiteral("reset_game_list_cache"),
                                      tr("Reset metadata cache"),
                                      tr("Rebuilds titles, icons and play data in the list"),
                                      SettingsPage::BindButton(reset, tr("Reset")));
    }
}

void ConfigureDialog::RebuildProfiles() {
    if (auto* network = network_tab.Built()) {
        network->RefreshNextendoProfiles();
    }
    while (auto* item = profile_rows->takeAt(0)) {
        item->widget()->hide();
        item->widget()->deleteLater();
        delete item;
    }
    auto* model = profile_tab->Model();
    const int current = Settings::values.current_user.GetValue();
    for (int row = 0; row < model->rowCount(); ++row) {
        const QStandardItem* user = model->item(row);
        const QString name = user->text();
        auto* control = new QWidget;
        auto* layout = new QHBoxLayout(control);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(10);
        if (row == current) {
            layout->addWidget(
                SettingsPage::Badge(tr("Current"), Color::Accent(), Color::OnAccent()), 0,
                Qt::AlignVCenter);
        } else {
            auto* use = new Spotlight::PillButton(tr("Make current"));
            connect(use, &QAbstractButton::clicked, this,
                    [this, row] { profile_tab->SelectUserAt(row); });
            layout->addWidget(use);
        }
        auto* edit = new Spotlight::CircleButton(QStringLiteral("pencil-simple"), 36);
        edit->setAccessibleName(tr("Edit %1").arg(name));
        edit->setToolTip(tr("Edit name and picture"));
        connect(edit, &QAbstractButton::clicked, this,
                [this, row] { profile_tab->EditUserAt(row); });
        layout->addWidget(edit);
        SettingsPage::AddRow(profile_rows, name, {}, QStringLiteral("user"), Tints::Lavender(),
                             control, {}, user->icon().pixmap(64, 64));
    }
    add_profile->setEnabled(profile_tab->CanAddUser());
}

void ConfigureDialog::BuildShortcuts(int hotkeys) {
    auto* hotkey_actions = new QWidget;
    hotkey_actions->setProperty("spotlightTransparent", true);
    auto* hotkey_actions_layout = new QHBoxLayout(hotkey_actions);
    hotkey_actions_layout->setContentsMargins(0, 0, 0, 0);
    hotkey_actions_layout->setSpacing(8);
    auto* clear_all = new Spotlight::PillButton(tr("Clear all"));
    connect(clear_all, &QAbstractButton::clicked, this, [this] { hotkeys_tab->ClearAll(); });
    hotkey_actions_layout->addWidget(clear_all);
    auto* restore = new Spotlight::PillButton(tr("Restore defaults"),
                                              QStringLiteral("arrow-counter-clockwise"));
    connect(restore, &QAbstractButton::clicked, this, [this] { hotkeys_tab->RestoreDefaults(); });
    hotkey_actions_layout->addWidget(restore);

    settings_page->SetAdvancedSections(
        hotkeys, {
                     {{},
                      {},
                      {QStringLiteral("hotkeys_display"), QStringLiteral("hotkeys_renderdoc")},
                      tr("Display & speed")},
                     {{}, {}, {QStringLiteral("hotkeys_playing")}, tr("Playing"), hotkey_actions},
                     {{}, {}, {QStringLiteral("hotkeys_window")}, tr("Window & library")},
                     {{}, {}, {QStringLiteral("hotkeys_multiplayer")}, tr("Multiplayer & TAS")},
                 });

    static const std::vector<std::pair<QString, int>> order{
        {QStringLiteral("Continue/Pause Emulation"), 0},
        {QStringLiteral("Stop Emulation"), 0},
        {QStringLiteral("Restart Emulation"), 0},
        {QStringLiteral("Fullscreen"), 0},
        {QStringLiteral("Exit Fullscreen"), 0},
        {QStringLiteral("HOME Button"), 0},
        {QStringLiteral("In-game Menu"), 0},
        {QStringLiteral("Capture Screenshot"), 0},
        {QStringLiteral("Load/Remove Amiibo"), 0},
        {QStringLiteral("Toggle Mouse Panning"), 0},
        {QStringLiteral("Change Adapting Filter"), 1},
        {QStringLiteral("Change Docked Mode"), 1},
        {QStringLiteral("Toggle JoyCon2Link Join/Split"), 1},
        {QStringLiteral("Change GPU Mode"), 1},
        {QStringLiteral("Toggle Framerate Limit"), 1},
        {QStringLiteral("Toggle Turbo Speed"), 1},
        {QStringLiteral("Toggle Slow Speed"), 1},
        {QStringLiteral("Toggle Performance Overlay"), 1},
        {QStringLiteral("Audio Mute/Unmute"), 1},
        {QStringLiteral("Audio Volume Down"), 1},
        {QStringLiteral("Audio Volume Up"), 1},
        {QStringLiteral("Browse Public Game Lobby"), 3},
        {QStringLiteral("Create Room"), 3},
        {QStringLiteral("Direct Connect to Room"), 3},
        {QStringLiteral("Leave Room"), 3},
        {QStringLiteral("Show Current Room"), 3},
        {QStringLiteral("TAS Start/Stop"), 3},
        {QStringLiteral("TAS Reset"), 3},
        {QStringLiteral("TAS Record"), 3},
        {QStringLiteral("Toggle Renderdoc Capture"), 4},
    };
    const std::array<QString, 5> keys{
        QStringLiteral("hotkeys_playing"), QStringLiteral("hotkeys_display"),
        QStringLiteral("hotkeys_window"), QStringLiteral("hotkeys_multiplayer"),
        QStringLiteral("hotkeys_renderdoc")};
    static const QHash<QString, QString> pad_names{
        {QStringLiteral("Dpad_Right"), QStringLiteral("D-pad →")},
        {QStringLiteral("Dpad_Left"), QStringLiteral("D-pad ←")},
        {QStringLiteral("Dpad_Up"), QStringLiteral("D-pad ↑")},
        {QStringLiteral("Dpad_Down"), QStringLiteral("D-pad ↓")},
    };
    std::array<std::vector<std::pair<std::size_t, QPersistentModelIndex>>, 5> members;
    auto* model = hotkeys_tab->Model();
    for (int group_row = 0; group_row < model->rowCount(); ++group_row) {
        const QStandardItem* group = model->item(group_row);
        for (int row = 0; row < group->rowCount(); ++row) {
            const QStandardItem* action = group->child(row);
            const auto found =
                std::find_if(order.cbegin(), order.cend(), [action](const auto& entry) {
                    return entry.first == action->data().toString();
                });
            const auto rank = static_cast<std::size_t>(found - order.cbegin());
            members[found == order.cend() ? 2 : static_cast<std::size_t>(found->second)]
                .emplace_back(rank, action->index());
        }
    }
    for (std::size_t group = 0; group < keys.size(); ++group) {
        if (members[group].empty()) {
            continue;
        }
        std::stable_sort(members[group].begin(), members[group].end(),
                         [](const auto& a, const auto& b) { return a.first < b.first; });
        auto* list = new QWidget;
        list->setObjectName(QStringLiteral("hotkeyList"));
        list->setProperty("denseRows", true);
        auto* rows = new QVBoxLayout(list);
        rows->setContentsMargins(0, 0, 0, 0);
        rows->setSpacing(0);
        for (const auto& [rank, action] : members[group]) {
            auto* control = new QWidget;
            auto* layout = new QHBoxLayout(control);
            layout->setContentsMargins(0, 0, 0, 0);
            layout->setSpacing(8);
            auto* keyboard = new BindingButton({}, 98);
            auto* pad = new BindingButton(QStringLiteral("game-controller"), 133);
            auto* reset =
                new Spotlight::CircleButton(QStringLiteral("arrow-counter-clockwise"), 26);
            reset->setToolTip(tr("Restore default"));
            reset->setAccessibleName(reset->toolTip());
            reset->setFocusPolicy(Qt::StrongFocus);
            layout->addWidget(keyboard);
            layout->addWidget(pad);
            layout->addWidget(reset);
            const auto refresh = [this, action, keyboard, pad, reset] {
                const QString key = Spotlight::KeyText(QKeySequence::fromString(
                    action.sibling(action.row(), 1).data().toString(), QKeySequence::NativeText));
                QStringList buttons = action.sibling(action.row(), 2)
                                          .data()
                                          .toString()
                                          .split(QLatin1Char('+'), Qt::SkipEmptyParts);
                for (QString& button : buttons) {
                    button = pad_names.value(button, button);
                }
                const QString pad_text = buttons.join(QStringLiteral(" + "));
                keyboard->SetBinding(key.isEmpty() ? QStringList{tr("Not set")}
                                                   : key.split(QLatin1Char(' ')),
                                     !key.isEmpty());
                keyboard->setToolTip(tr("Keyboard: %1").arg(key.isEmpty() ? tr("not set") : key));
                keyboard->setAccessibleName(keyboard->toolTip());
                pad->SetBinding({pad_text.isEmpty() ? tr("Not set") : pad_text},
                                !pad_text.isEmpty());
                pad->setToolTip(
                    tr("Controller: %1").arg(pad_text.isEmpty() ? tr("not set") : pad_text));
                pad->setAccessibleName(pad->toolTip());
                reset->setEnabled(!hotkeys_tab->IsDefault(action));
            };
            refresh();
            connect(model, &QAbstractItemModel::dataChanged, control, refresh);
            for (const auto& [button, column] : {std::pair{keyboard, 1}, std::pair{pad, 2}}) {
                connect(button, &QAbstractButton::clicked, this, [this, action, column] {
                    hotkeys_tab->Configure(action.sibling(action.row(), column));
                });
                button->menu = [this, button, action, column](const QPoint& at) {
                    auto* menu = new QMenu(button);
                    menu->setAttribute(Qt::WA_DeleteOnClose);
                    menu->addSection(tr("Binding actions"));
                    menu->addAction(tr("Edit"), this, [this, action, column] {
                        hotkeys_tab->Configure(action.sibling(action.row(), column));
                    });
                    menu->addAction(tr("Clear"), this, [this, action, column] {
                        hotkeys_tab->Model()->setData(action.sibling(action.row(), column),
                                                      QString{});
                    });
                    menu->addAction(tr("Restore default"), this,
                                    [this, action] { hotkeys_tab->RestoreAction(action); });
                    menu->popup(at);
                };
            }
            connect(reset, &QAbstractButton::clicked, this,
                    [this, action] { hotkeys_tab->RestoreAction(action); });
            SettingsPage::AddRow(rows, action.data().toString(), {}, {}, {}, control);
        }
        settings_page->AddAdvancedWidget(hotkeys, keys[group], list, {});
    }
}

void ConfigureDialog::AddSettingRow(QVBoxLayout* group, QWidget* page,
                                    const Settings::BasicSetting& setting, const QString& title,
                                    const QString& detail, const QString& icon,
                                    const QColor& color) {
    if (auto* source = SettingsPage::Editor(page, setting)) {
        if (auto* control = SettingsPage::BindSetting(source)) {
            SettingsPage::AddRow(group, title, detail, icon, color, control);
        }
    }
}

ConfigureDialog::PresetSources ConfigureDialog::FindPresetSources() const {
    const auto& values = Settings::values;
    auto* gfx = graphics_tab.get();
    auto* resolution = SettingsPage::Editor(gfx, values.resolution_setup);
    auto* filter = SettingsPage::Editor(gfx, values.scaling_filter);
    auto* aa = SettingsPage::Editor(gfx, values.anti_aliasing);
    auto* frame_gen = SettingsPage::Editor(gfx, values.frame_gen);
    auto* device = SettingsPage::Editor(gfx, values.vulkan_device);
    if (!resolution || !filter || !aa || !frame_gen) {
        return {};
    }
    return {resolution->combobox, filter->combobox, aa->combobox, frame_gen->checkbox,
            device ? device->combobox : nullptr};
}

bool ConfigureDialog::PresetSources::CanApply() const {
    return resolution->isEnabled() && filter->isEnabled() && aa->isEnabled() &&
           frame_generation->isEnabled();
}

const VkDeviceInfo::Record* ConfigureDialog::SelectedGpu(const PresetSources& sources) const {
    const int index = sources.device ? sources.device->currentIndex() : -1;
    return index >= 0 && std::cmp_less(index, devices.size()) ? &devices[index] : nullptr;
}

int ConfigureDialog::CurrentPreset(const PresetSources& sources) const {
    const int selected = Spotlight::PerformancePresetIndex({
        static_cast<Settings::ResolutionSetup>(sources.resolution->currentData().toUInt()),
        static_cast<Settings::ScalingFilter>(sources.filter->currentData().toUInt()),
        static_cast<Settings::AntiAliasing>(sources.aa->currentData().toUInt()),
        sources.frame_generation->isChecked(),
    });
    if (selected == -1) {
        return -1;
    }
    return auto_preset && selected == Spotlight::SuggestedPresetTier(SelectedGpu(sources))
               ? 0
               : selected + 1;
}

void ConfigureDialog::ApplyPreset(const PresetSources& sources, int selection) {
    {
        const QScopedValueRollback applying(applying_preset, true);
        auto_preset = selection == 0;
        const auto& preset =
            Spotlight::PerformancePresets[auto_preset
                                              ? Spotlight::SuggestedPresetTier(SelectedGpu(sources))
                                              : selection - 1];
        SettingsPage::SetComboIndex(
            sources.resolution, sources.resolution->findData(static_cast<u32>(preset.resolution)));
        SettingsPage::SetComboIndex(sources.filter,
                                    sources.filter->findData(static_cast<u32>(preset.filter)));
        SettingsPage::SetComboIndex(sources.aa,
                                    sources.aa->findData(static_cast<u32>(preset.anti_aliasing)));
        if (sources.frame_generation->isChecked() != preset.frame_generation) {
            sources.frame_generation->click();
        }
    }
    auto_preset = CurrentPreset(sources) == 0;
    emit GraphicsPresetChanged();
}

void ConfigureDialog::BuildGeneral(int general, int controls) {
    using Spotlight::AdvancedSection;
    const auto general_tab_name = tr("Behaviour");
    const auto library = tr("Library");
    const auto ui_tab_name = tr("Interface");
    const auto web_tab_name = tr("Web");

    auto* add_game = new Spotlight::PillButton(tr("Add folder"), QStringLiteral("plus"));
    connect(add_game, &QAbstractButton::clicked, this, &ConfigureDialog::AddGameFolder);
    auto* add_external =
        general_tab->findChild<QPushButton*>(QStringLiteral("add_external_dir_button"));
    auto* add_update = new Spotlight::PillButton(tr("Add folder"), QStringLiteral("plus"));
    connect(add_update, &QAbstractButton::clicked, add_external, &QAbstractButton::click);

    QStringList removed{
        QStringLiteral("select_user_on_boot"),
        QStringLiteral("gui_hide_backend_warning"),
        QStringLiteral("theme_combobox"),
        QStringLiteral("folder_icon_size_combobox"),
    };
#ifndef USE_DISCORD_PRESENCE
    removed.append(QStringLiteral("toggle_discordrpc"));
#endif
#ifndef ENABLE_UPDATE_CHECKER
    removed.append(QStringLiteral("check_for_updates"));
    removed.append(QStringLiteral("update_channel"));
#endif
#ifdef __APPLE__
    removed.append(QStringLiteral("system_title_bar"));
#endif
#ifndef __unix__
    removed.append(QStringLiteral("enable_gamemode"));
#endif
#ifndef _WIN32
    removed.append(QStringLiteral("enable_screenshot_save_as"));
#endif
    if (RunningUnderGamescope()) {
        removed.append(QStringLiteral("screenshot_flash"));
    }

    settings_page->SetAdvancedSections(
        general,
        {
            AdvancedSection{
                tr("General"),
                {},
                {QStringLiteral("confirmStop|%1|%2")
                     .arg(tr("Ask before stopping a game"),
                          tr("Unsaved progress is lost when a game stops")),
                 QStringLiteral("pauseWhenInBackground|%1|%2")
                     .arg(tr("Pause when Lichii is in the background"),
                          tr("The game waits while you use another window")),
                 QStringLiteral("hideInactiveMouse|%1|%2")
                     .arg(tr("Hide the mouse when idle"),
                          tr("Over the game window, after a few seconds")),
                 QStringLiteral("show_fullscreen_hint|%1|%2")
                     .arg(tr("Show fullscreen controls hint"),
                          tr("How to open the in-game menu and leave fullscreen")),
                 QStringLiteral("show_shader_toast|%1|%2")
                     .arg(tr("Show shader building popup in fullscreen"),
                          tr("When turned off, exit fullscreen and expand the in-game bar if collapsed to view shader progress")),
                 QStringLiteral("system_title_bar|%1|%2")
                     .arg(tr("Use system title bar"),
                          tr("Your desktop draws the title bar. Restart Lichii to apply.")),
                 QStringLiteral("enable_gamemode|%1|%2").arg(tr("Gamemode"), tr("Linux")),
                 QStringLiteral("gui_force_x11|%1|%2")
                     .arg(tr("Force X11"), tr("Linux, when Wayland misbehaves"))},
                general_tab_name},
#ifdef ENABLE_UPDATE_CHECKER
            AdvancedSection{
                tr("Updates"),
                {},
                {QStringLiteral("check_for_updates|%1")
                     .arg(tr("Check for updates when Lichii starts")),
                 QStringLiteral("update_channel|%1|%2")
                     .arg(tr("Update channel"),
                          tr("Nightly: the newest nx2 build, checked every 4 hours. Untested."))},
                general_tab_name},
#endif
            AdvancedSection{tr("Game folders"),
                            tr("Lichii scans these for games"),
                            {QStringLiteral("game_dirs")},
                            library,
                            add_game},
            AdvancedSection{tr("External content"),
                            tr("Updates and DLC without installing them"),
                            {QStringLiteral("external_content_dirs"),
                             QStringLiteral("ext_content_from_game_dirs")},
                            library,
                            add_update},
            AdvancedSection{
                tr("Reset"),
                {},
                {QStringLiteral("button_reset_defaults|%1|%2")
                     .arg(tr("Reset all settings"), tr("Also removes every game’s own settings")),
                 QStringLiteral("get_started")},
                general_tab_name},

            AdvancedSection{tr("General"),
                            {},
                            {QStringLiteral("theme_look"), QStringLiteral("background_tone"),
                             QStringLiteral("big_picture_mode"),
                             QStringLiteral("big_picture_boot_animation"),
                             QStringLiteral("language_combobox")},
                            ui_tab_name},
            AdvancedSection{tr("Screenshots"),
                            {},
                            {QStringLiteral("screenshot_path_edit"),
                             QStringLiteral("enable_screenshot_save_as|%1|%2")
                                 .arg(tr("Ask where to save"), tr("Windows")),
                             QStringLiteral("screenshot_flash"),
                             QStringLiteral("screenshot_sound"),
                             QStringLiteral("screenshot_height|%1").arg(tr("Height"))},
                            ui_tab_name},
            AdvancedSection{
                tr("Game list"),
                {},
                {QStringLiteral("row_1_text_combobox|%1").arg(tr("First line")),
                 QStringLiteral("row_2_text_combobox|%1").arg(tr("Second line")),
                 QStringLiteral("show_add_ons|%1").arg(tr("Add-ons column")),
                 QStringLiteral("show_size|%1").arg(tr("Size column")),
                 QStringLiteral("show_types|%1").arg(tr("Format column")),
                 QStringLiteral("show_play_time|%1").arg(tr("Play time column")),
                 QStringLiteral("show_library_banner|%1|%2")
                     .arg(tr("Show game banner"),
                          tr("Banner and background artwork above the library")),
                 QStringLiteral("show_console_badges|%1|%2")
                     .arg(tr("Show console badges"),
                          tr("Marks Switch 1 and Switch 2 games in the All library")),
                 QStringLiteral("steamgriddb_auto_art|%1|%2")
                     .arg(tr("Download artwork automatically"),
                          tr("Banners and missing icons from SteamGridDB")),
                 QStringLiteral("steamgriddb_api_key|%1|%2")
                     .arg(tr("SteamGridDB API key"), tr("Optional: not needed for artwork")),
                 QStringLiteral("iidb_api_key")},
                library},

            AdvancedSection{
                tr("Lichii Web Service"),
                tr("Used when you host or join a public room"),
                {QStringLiteral("edit_username|%1|%2").arg(tr("Username"), tr("4–20 characters")),
                 QStringLiteral("edit_token")},
                web_tab_name},
#ifdef USE_DISCORD_PRESENCE
            AdvancedSection{
                tr("Discord Presence"),
                {},
                {QStringLiteral("toggle_discordrpc|%1|%2")
                     .arg(tr("Show Current Game in your Discord Status"),
                          tr("Requires a running Discord desktop client"))},
                web_tab_name},
#endif
            AdvancedSection{
                tr("Mod Store"), {}, {QStringLiteral("edit_mod_store_api_url")}, web_tab_name},

        },
        removed);

    auto* games = new QWidget;
    games->setObjectName(QStringLiteral("gameFolders"));
    games->setProperty("compactRows", true);
    folders_layout = new QVBoxLayout(games);
    folders_layout->setContentsMargins(0, 0, 0, 0);
    folders_layout->setSpacing(0);
    settings_page->AddAdvancedWidget(general, QStringLiteral("game_dirs"), games, {});
    RebuildGameFolders();

    auto* external_list =
        general_tab->findChild<QListWidget*>(QStringLiteral("external_content_list"));
    auto* remove_external =
        general_tab->findChild<QPushButton*>(QStringLiteral("remove_external_dir_button"));
    auto* external = new QWidget;
    external->setObjectName(QStringLiteral("externalContent"));
    external->setProperty("compactRows", true);
    auto* external_rows = new QVBoxLayout(external);
    external_rows->setContentsMargins(0, 0, 0, 0);
    external_rows->setSpacing(0);
    settings_page->AddAdvancedWidget(general, QStringLiteral("external_content_dirs"), external,
                                     {});
    const auto rebuild_external = [this, external_rows, external_list, remove_external] {
        while (auto* item = external_rows->takeAt(0)) {
            item->widget()->hide();
            item->widget()->deleteLater();
            delete item;
        }
        for (int i = 0; i < external_list->count(); ++i) {
            const QString path = external_list->item(i)->text();
            auto* more = new Spotlight::CircleButton(QStringLiteral("dots-three"), 32);
            more->setAccessibleName(tr("More for %1").arg(path));
            auto* menu = new QMenu(more);
            menu->addAction(tr("Open location"), this,
                            [this, path] { emit OpenGameFolderRequested(path); });
            menu->addSeparator();
            menu->addAction(tr("Remove folder"), external_list,
                            [external_list, remove_external, path] {
                                const auto found = external_list->findItems(path, Qt::MatchExactly);
                                if (!found.isEmpty()) {
                                    external_list->setCurrentItem(found.first());
                                    remove_external->click();
                                }
                            });
            connect(more, &QAbstractButton::clicked, menu,
                    [menu, more] { menu->popup(more->mapToGlobal(QPoint(0, more->height()))); });
            SettingsPage::AddRow(external_rows, QDir::toNativeSeparators(path),
                                 tr("Updates and DLC here apply without installing"),
                                 QStringLiteral("cloud-arrow-down"), Color::Accent(), more);
        }
        if (external_list->count() == 0) {
            SettingsPage::AddRow(external_rows, tr("No update and DLC folders"),
                                 tr("Lichii reads updates and DLC from them without installing"),
                                 QStringLiteral("cloud-arrow-down"), Color::Accent(), nullptr);
        }
    };
    rebuild_external();
    auto* external_model = external_list->model();
    for (const auto signal :
         {&QAbstractItemModel::rowsInserted, &QAbstractItemModel::rowsRemoved}) {
        connect(external_model, signal, external, rebuild_external);
    }
    connect(external_model, &QAbstractItemModel::modelReset, external, rebuild_external);
    scan_game_folders = new Spotlight::ToggleSwitch;
    scan_game_folders->setChecked(Settings::values.ext_content_from_game_dirs.GetValue());
    settings_page->AddAdvancedRow(general, QStringLiteral("ext_content_from_game_dirs"),
                                  tr("Also scan game folders for updates and DLC"),
                                  tr("For updates and DLC kept next to the games"),
                                  scan_game_folders);

    const auto sources = FindPresetSources();
    QList<PresetCard*> presets;
    if (sources.resolution != nullptr) {
        auto* preset_holder = new QWidget(this);
        preset_holder->hide();
        const std::array cards{
            new PresetCard(tr("Auto"), tr("Picks for your GPU"), preset_holder),
            new PresetCard(Spotlight::PerformancePresetName(0), tr("Older or integrated GPUs"),
                           preset_holder),
            new PresetCard(Spotlight::PerformancePresetName(1), tr("Most gaming laptops"),
                           preset_holder),
            new PresetCard(Spotlight::PerformancePresetName(2), tr("Desktop GPUs"), preset_holder),
        };
        for (int i = 0; i < static_cast<int>(cards.size()); ++i) {
            connect(cards[i], &QAbstractButton::clicked, this,
                    [this, sources, i] { ApplyPreset(sources, i); });
        }
        presets = {cards.cbegin(), cards.cend()};
        const auto sync = [this, sources, cards] {
            const auto* gpu = SelectedGpu(sources);
            cards[0]->SetSuggestion(
                gpu ? QString::fromStdString(gpu->name) : tr("No GPU identified"),
                tr(" → %1").arg(
                    Spotlight::PerformancePresetName(Spotlight::SuggestedPresetTier(gpu))));
            const int selected = CurrentPreset(sources);
            const bool enabled = sources.CanApply();
            for (int i = 0; i < static_cast<int>(cards.size()); ++i) {
                cards[i]->setChecked(i == selected);
                cards[i]->setEnabled(enabled);
            }
        };
        connect(this, &ConfigureDialog::GraphicsPresetChanged, preset_holder, sync);
        sync();
    }
    get_started_presets = presets;
    auto* get_started = new Spotlight::PillButton(tr("Open"));
    connect(get_started, &QAbstractButton::clicked, this,
            [this, controls, presets] { OpenGetStarted(controls, presets); });
    settings_page->AddAdvancedRow(general, QStringLiteral("get_started"), tr("Get Started"),
                                  tr("Run the first-start setup again: keys, firmware, folders"),
                                  get_started);


    auto* view = ui_tab.get();
    auto* theme = view->findChild<QComboBox*>(QStringLiteral("theme_combobox"));
    const int dark_index = theme->findData(QLatin1String(Spotlight::DarkTheme));
    const int light_index = theme->findData(QLatin1String(Spotlight::LightTheme));
    auto* look = new Spotlight::SegmentedControl({tr("Dark"), tr("Light")},
                                                 Spotlight::SegmentedControl::Kind::Accent, 38);
    const auto sync_theme = [look, theme, dark_index, light_index] {
        const QSignalBlocker blocker(look);
        if (theme->currentIndex() == dark_index) {
            look->SetCurrentIndex(0);
        } else if (theme->currentIndex() == light_index) {
            look->SetCurrentIndex(1);
        } else {
            look->ClearSelection();
        }
    };
    sync_theme();
    connect(theme, &QComboBox::currentIndexChanged, look, sync_theme);
    connect(look, &Spotlight::SegmentedControl::CurrentChanged, theme,
            [theme, dark_index, light_index](int index) {
                SettingsPage::SetComboIndex(theme, index == 0 ? dark_index : light_index);
            });
    settings_page->AddAdvancedRow(general, QStringLiteral("theme_look"), tr("Look"),
                                  tr("Dark or Light"), look);

    // The slider shows brightness, so Light runs it the other way round from the stored tone.
    const int tone_sign = Spotlight::IsLight() ? -1 : 1;
    background_tone = new QSlider(Qt::Horizontal, this);
    background_tone->hide();
    background_tone->setRange(std::min(Spotlight::MinBackgroundTone * tone_sign,
                                       Spotlight::MaxBackgroundTone * tone_sign),
                              std::max(Spotlight::MinBackgroundTone * tone_sign,
                                       Spotlight::MaxBackgroundTone * tone_sign));
    background_tone->setSingleStep(5);
    background_tone->setPageStep(25);
    background_tone->setValue(UISettings::values.background_tone.GetValue() * tone_sign);
    auto* tone_value = SettingsPage::Text({}, 13, 600);
    tone_value->setProperty("sliderValue", true);
    tone_value->setMinimumWidth(52);
    tone_value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    const auto show_tone = [tone_value](int value) {
        tone_value->setText(value == 0  ? tr("Default")
                            : value > 0 ? QStringLiteral("+%1").arg(value)
                                        : QStringLiteral("\u2212%1").arg(-value));
    };
    show_tone(background_tone->value());
    auto* preview = new QTimer(background_tone);
    preview->setSingleShot(true);
    preview->setInterval(50);
    connect(preview, &QTimer::timeout, this, &ConfigureDialog::BackgroundTonePreviewed);
    connect(background_tone, &QSlider::valueChanged, this,
            [show_tone, preview, tone_sign](int value) {
                show_tone(value);
                Spotlight::SetBackgroundTone(value * tone_sign);
                if (!preview->isActive()) {
                    preview->start();
                }
            });
    auto* tone_control = new QWidget;
    tone_control->setProperty("spotlightTransparent", true);
    auto* tone_layout = new QHBoxLayout(tone_control);
    tone_layout->setContentsMargins(0, 0, 0, 0);
    tone_layout->setSpacing(6);
    tone_layout->addWidget(SettingsPage::BindSlider(background_tone));
    tone_layout->addWidget(tone_value);
    settings_page->AddAdvancedRow(
        general, QStringLiteral("background_tone"), tr("Background brightness"),
        tr("Lift the dark look towards grey, or soften the light look's white"), tone_control);
    start_big_picture = new Spotlight::ToggleSwitch;
    start_big_picture->setChecked(UISettings::values.big_picture_mode.GetValue());
    settings_page->AddAdvancedRow(
        general, QStringLiteral("big_picture_mode"), tr("Start in Big Picture mode"),
        tr("Open the fullscreen couch and controller library view on launch (or toggle from View → Big Picture Mode or Hotkeys)"),
        start_big_picture);
    big_picture_boot_animation = new Spotlight::ToggleSwitch;
    big_picture_boot_animation->setChecked(UISettings::values.big_picture_boot_animation.GetValue());
    settings_page->AddAdvancedRow(
        general, QStringLiteral("big_picture_boot_animation"), tr("Big Picture boot animation"),
        tr("Play the Lichii intro animation when entering Big Picture mode"),
        big_picture_boot_animation);
    auto* language = view->findChild<QComboBox*>(QStringLiteral("language_combobox"));
    auto* language_combo =
        SettingsPage::BindCombo(language, {}, [](const QComboBox& combo, int index) {
            const auto locale = combo.itemData(index).toString();
            if (locale.isEmpty()) {
                return tr("System");
            }
            // The list's own labels: each language by its own name (ConfigureUi's LanguageName).
            return combo.itemText(index);
        });
    language_combo->setMinimumWidth(170);
    settings_page->AddAdvancedRow(
        general, QStringLiteral("language_combobox"), tr("Launcher language"),
        tr("Menus and settings. Games use System › Language."), language_combo);
    if (auto* path = view->findChild<QLineEdit*>(QStringLiteral("screenshot_path_edit"))) {
        auto* control = new QWidget;
        auto* layout = new QHBoxLayout(control);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(8);
        layout->addWidget(SettingsPage::BindLineEdit(path));
        if (auto* change =
                view->findChild<QAbstractButton*>(QStringLiteral("screenshot_path_button"))) {
            layout->addWidget(SettingsPage::BindButton(change, tr("Change")));
        }
        settings_page->AddAdvancedRow(general, QStringLiteral("screenshot_path_edit"), tr("Folder"),
                                      {}, control);
    }
    if (auto* iidb = view->findChild<QAbstractButton*>(QStringLiteral("iidb_api_key"))) {
        settings_page->AddAdvancedRow(general, QStringLiteral("iidb_api_key"),
                                      tr("iiDB artwork API key"), {},
                                      SettingsPage::BindButton(iidb, tr("Add key")));
    }

    auto* token = web_tab->findChild<QLineEdit*>(QStringLiteral("edit_token"));
    auto* generate = web_tab->findChild<QAbstractButton*>(QStringLiteral("button_generate"));
    if (token != nullptr && generate != nullptr) {
        auto* control = new QWidget;
        auto* layout = new QHBoxLayout(control);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(8);
        auto* field = SettingsPage::BindLineEdit(token);
        field->setFixedWidth(160);
        layout->addWidget(field);
        layout->addWidget(SettingsPage::BindButton(generate, tr("Generate")));
        settings_page->AddAdvancedRow(general, QStringLiteral("edit_token"), tr("Token"),
                                      tr("Can only change while you are not hosting a public room"),
                                      control);
    }
    if (auto* url = web_tab->findChild<QLineEdit*>(QStringLiteral("edit_mod_store_api_url"))) {
        auto* field = SettingsPage::BindLineEdit(url);
        field->setFixedWidth(220);
        settings_page->AddAdvancedRow(general, QStringLiteral("edit_mod_store_api_url"),
                                      tr("API base URL"),
                                      tr("Where the Mod Store downloads mods from"), field);
    }
}

void ConfigureDialog::BuildDiagnostics(int diagnostics) {
    using Spotlight::AdvancedSection;
    QStringList removed{
        QStringLiteral("enable_nsight_aftermath"),
        QStringLiteral("enable_shader_feedback"),
        QStringLiteral("disable_loop_safety_checks"),
        QStringLiteral("disable_buffer_reorder"),
        QStringLiteral("quest_flag"),
        QStringLiteral("use_dev_keys"),
        QStringLiteral("use_debug_asserts"),
        QStringLiteral("disable_web_applet"),
        QStringLiteral("enable_all_controllers"),
        QStringLiteral("use_auto_stub"),
        QStringLiteral("dump_audio_commands"),
        QStringLiteral("reporting_services"),
        QStringLiteral("serial_battery_edit"),
        QStringLiteral("serial_board_edit"),
        QStringLiteral("debug_knobs_spinbox"),
        QStringLiteral("cpuopt_page_tables"),
        QStringLiteral("cpuopt_block_linking"),
        QStringLiteral("cpuopt_return_stack_buffer"),
        QStringLiteral("cpuopt_fast_dispatcher"),
        QStringLiteral("cpuopt_context_elimination"),
        QStringLiteral("cpuopt_const_prop"),
        QStringLiteral("cpuopt_misc_ir"),
        QStringLiteral("cpuopt_reduce_misalign_checks"),
        QStringLiteral("cpuopt_fastmem"),
        QStringLiteral("cpuopt_fastmem_exclusives"),
        QStringLiteral("cpuopt_recompile_exclusives"),
        QStringLiteral("cpuopt_ignore_memory_aborts"),
    };
#ifndef _WIN32
    removed.append(QStringLiteral("toggle_console"));
#endif
    const QString bug_reports = tr("Bug reports");
    settings_page->SetAdvancedSections(
        diagnostics,
        {
            AdvancedSection{
                {},
                {},
                {QStringLiteral("open_log_button"),
                 QStringLiteral("log_filter_edit|%1").arg(tr("Log filter")),
                 QStringLiteral("gpu_log_level|%1").arg(tr("GPU logging level")),
                 QStringLiteral("extended_logging|%1|%2")
                     .arg(tr("Extended logging"), tr("Resets when Lichii closes")),
                 QStringLiteral("flush_line|%1|%2")
                     .arg(tr("Write the log on every line"), tr("Keeps the log after a crash")),
                 QStringLiteral("toggle_console|%1|%2")
                     .arg(tr("Show the log in a console"), tr("Windows")),
                 QStringLiteral("censor_username|%1").arg(tr("Hide your user name in logs")),
                 QStringLiteral("fs_access_log|%1|%2").arg(tr("FS access log"), tr("For modders"))},
                tr("Logging")},
            AdvancedSection{{},
                            {},
                            {QStringLiteral("automatic_reports"),
                             QString::fromLatin1(BugReportPrivacyDialog::SettingsKey)},
                            bug_reports},
            AdvancedSection{tr("Debugger"),
                            {},
                            {QStringLiteral("toggle_gdbstub|%1|%2")
                                 .arg(tr("GDB stub"), tr("Lets a debugger attach to the game")),
                             QStringLiteral(">gdbport_spinbox|%1").arg(tr("Port")),
                             QStringLiteral(">gdb_allow_network|%1|%2")
                                 .arg(tr("Allow connections from the network"),
                                      tr("Anyone on your network can then read and change the "
                                         "game's memory"))},
                            tr("Logging")},
            AdvancedSection{tr("Homebrew"),
                            {},
                            {QStringLiteral("homebrew_args_edit|%1").arg(tr("Arguments"))},
                            tr("Logging")},
            AdvancedSection{
                {},
                {},
                {QStringLiteral("enable_graphics_debugging|%1|%2")
                     .arg(tr("Vulkan validation"), tr("Needs the Vulkan SDK; slows everything")),
                 QStringLiteral("enable_renderdoc_hotkey|%1").arg(tr("RenderDoc hotkey")),
                 QStringLiteral("dump_guest_shaders|%1").arg(tr("Dump guest shaders")),
                 QStringLiteral("gpu_log_shader_dumps|%1").arg(tr("Dump SPIR-V shaders")),
                 QStringLiteral("dump_macros|%1").arg(tr("Dump Maxwell macros")),
                 QStringLiteral("disable_macro_jit|%1").arg(tr("Disable macro JIT")),
                 QStringLiteral("disable_macro_hle|%1").arg(tr("Disable macro HLE"))},
                tr("Graphics debug")},
            AdvancedSection{tr("Driver workarounds"),
                            tr("Change only when support asks"),
                            {QStringLiteral("use_disk_shader_cache"),
                             QStringLiteral("use_vulkan_driver_pipeline_cache"),
                             QStringLiteral("barrier_feedback_loops"),
                             QStringLiteral("vertex_input_dynamic_state"),
                             QStringLiteral("async_presentation"),
                             QStringLiteral("native_compute_write_mark"),
                             QStringLiteral("gpu_unswizzle_texture_size"),
                             QStringLiteral("gpu_unswizzle_stream_size"),
                             QStringLiteral("gpu_unswizzle_chunk_size")},
                            tr("Driver workarounds")},
            AdvancedSection{
                {},
                {},
                {QStringLiteral("perform_vulkan_check|%1").arg(tr("Check Vulkan at startup")),
                 QStringLiteral("cpuopt_unsafe_host_mmu"), QStringLiteral("dump_path_edit"),
                 QStringLiteral(">dump_nso"), QStringLiteral(">dump_exefs")},
                tr("Advanced")},
        },
        removed);
    if (auto* open =
            debug_tab_tab->findChild<QAbstractButton*>(QStringLiteral("open_log_button"))) {
        settings_page->AddAdvancedRow(diagnostics, QStringLiteral("open_log_button"),
                                      tr("Log folder"), {},
                                      SettingsPage::BindButton(open, tr("Open")));
    }
    if (BugReports::CanReportAutomatically()) {
        automatic_reports = new Spotlight::ToggleSwitch;
        automatic_reports->setChecked(UISettings::values.automatic_reports.GetValue());
        settings_page->AddAdvancedRow(
            diagnostics, QStringLiteral("automatic_reports"), tr("Send automatic reports"),
            tr("A small anonymized report when a game crashes or doesn’t start"),
            automatic_reports);
    }
    BugReportPrivacyDialog::AddSettingsRow(*settings_page, diagnostics);
    if (news) {
        disconnect(news_dot);
        auto* const list = new SentReportsList(*news);
        list->setProperty("searchText", list->SearchText());
        if (automatic_reports) {
            list->SetAutomatic(automatic_reports->isChecked());
            connect(automatic_reports, &QAbstractButton::toggled, list,
                    &SentReportsList::SetAutomatic);
        }
        connect(settings_page, &SettingsPage::Searched, list, &SentReportsList::SetSearch);
        connect(list, &SentReportsList::NewsCountChanged, this, [this, list, bug_reports] {
            list->setProperty("searchText", list->SearchText());
            settings_page->SetBadge(diagnostics_category, bug_reports, list->NewsCount());
        });
        const auto leave = [this](FollowUp next) {
            follow_up = next;
            accept();
        };
        connect(list, &SentReportsList::UpdateRequested, this,
                [leave] { leave(FollowUp::CheckForUpdates); });
        connect(list, &SentReportsList::ReportRequested, this,
                [leave] { leave(FollowUp::ReportBug); });
        settings_page->AddToTab(diagnostics, bug_reports, list);
        settings_page->SetBadge(diagnostics, bug_reports, list->NewsCount());
    }
    const auto graphics_editor =
        [this](const Settings::BasicSetting& setting) -> ConfigurationShared::Widget* {
        for (QWidget* page : std::initializer_list<QWidget*>{
                 graphics_tab.get(), graphics_advanced_tab.get(), graphics_extensions_tab.get()}) {
            if (auto* editor = SettingsPage::Editor(page, setting)) {
                return editor;
            }
        }
        return nullptr;
    };
    auto& values = Settings::values;
    for (const auto& [setting, title, detail] :
         std::initializer_list<std::tuple<const Settings::BasicSetting*, QString, QString>>{
             {&values.use_disk_shader_cache, tr("Keep a pipeline cache on disk"), {}},
             {&values.use_vulkan_driver_pipeline_cache, tr("Use the driver pipeline cache"), {}},
             {&values.barrier_feedback_loops, tr("Barrier feedback loops"), {}},
             {&values.vertex_input_dynamic_state, tr("Vertex input dynamic state"), {}},
             {&values.async_presentation, tr("Asynchronous presentation"), {}},
             {&values.native_compute_write_mark, tr("Switch 2 compute write mark"), {}},
             {&values.gpu_unswizzle_texture_size, tr("GPU unswizzle texture size"), {}},
             {&values.gpu_unswizzle_stream_size, tr("GPU unswizzle stream size"), {}},
             {&values.gpu_unswizzle_chunk_size, tr("GPU unswizzle chunk size"), {}},
         }) {
        if (auto* editor = graphics_editor(*setting)) {
            if (auto* control = SettingsPage::BindSetting(editor)) {
                settings_page->AddAdvancedRow(diagnostics,
                                              QString::fromStdString(setting->GetLabel()), title,
                                              detail, control);
            }
        }
    }
    if (auto* host_mmu = SettingsPage::Editor(cpu_tab.get(), values.cpuopt_unsafe_host_mmu)) {
        settings_page->AddAdvancedRow(
            diagnostics, QStringLiteral("cpuopt_unsafe_host_mmu"), tr("Host MMU emulation"),
            tr("CPU fastmem, used with Unsafe CPU accuracy"), SettingsPage::BindSetting(host_mmu));
    }
    auto* filesystem = filesystem_tab.get();
    if (auto* dump = filesystem->findChild<QLineEdit*>(QStringLiteral("dump_path_edit"))) {
        auto* control = new QWidget;
        auto* layout = new QHBoxLayout(control);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(8);
        layout->addWidget(SettingsPage::BindLineEdit(dump));
        if (auto* change =
                filesystem->findChild<QAbstractButton*>(QStringLiteral("dump_path_button"))) {
            layout->addWidget(SettingsPage::BindButton(change, tr("Change")));
        }
        settings_page->AddAdvancedRow(diagnostics, QStringLiteral("dump_path_edit"),
                                      tr("Dump root"), {}, control);
    }
    for (const auto& [name, title] : {std::pair{"dump_nso", tr("Dump decompressed NSOs")},
                                      std::pair{"dump_exefs", tr("Dump ExeFS")}}) {
        if (auto* check = filesystem->findChild<QCheckBox*>(QLatin1String(name))) {
            settings_page->AddAdvancedRow(diagnostics, QString::fromLatin1(name), title, {},
                                          SettingsPage::BindToggle(check));
        }
    }
}

void ConfigureDialog::BuildGraphics(int graphics) {
    auto& values = Settings::values;
    auto* gfx = graphics_tab.get();
    const auto sources = FindPresetSources();
    if (sources.resolution != nullptr) {
        auto* presets_control = new Spotlight::SegmentedControl(
            {tr("Auto"), tr("Low"), tr("Mid"), tr("High")},
            Spotlight::SegmentedControl::Kind::Accent, 38);
        auto* preset_summary =
            settings_page->AddAdvancedRow(graphics, QStringLiteral("graphics_preset"),
                                          tr("Graphics preset"), {}, presets_control);
        connect(presets_control, &Spotlight::SegmentedControl::CurrentChanged, this,
                [this, sources](int selection) { ApplyPreset(sources, selection); });
        const auto sync = [this, sources, presets_control, preset_summary] {
            const int selected = CurrentPreset(sources);
            const QSignalBlocker blocker(presets_control);
            if (selected == -1) {
                presets_control->ClearSelection();
            } else {
                presets_control->SetCurrentIndex(selected);
            }
            presets_control->setEnabled(sources.CanApply());
            const int tier =
                selected == 0 ? Spotlight::SuggestedPresetTier(SelectedGpu(sources)) : selected - 1;
            const QString resolution = SettingsPage::ClosedSettingLabel(
                sources.resolution, Settings::values.resolution_setup.Id(),
                sources.resolution->currentIndex());
            const QString filter = SettingsPage::ClosedSettingLabel(
                sources.filter, Settings::values.scaling_filter.Id(),
                sources.filter->currentIndex());
            preset_summary->setText(
                selected == -1 ? tr("Custom graphics settings")
                               : tr("%1: %2 resolution, %3, %4. Game overrides stay.")
                                     .arg(Spotlight::PerformancePresetName(tier), resolution,
                                          filter, sources.aa->currentText()));
            preset_summary->show();
        };
        connect(this, &ConfigureDialog::GraphicsPresetChanged, presets_control, sync);
        sync();
    }

    Spotlight::AddPictureAndFpsRows(settings_page, graphics, gfx, false);
#ifdef HAS_LSFG4
    Lsfg4Panel::AddToSettings(settings_page, graphics, gfx, system.IsPoweredOn());
#endif
    if (auto* aa = SettingsPage::Editor(gfx, values.anti_aliasing); aa && aa->combobox) {
        QStringList names;
        for (int i = 0; i < aa->combobox->count(); ++i) {
            names.append(aa->combobox->itemText(i));
        }
        auto* segments =
            new Spotlight::SegmentedControl(names, Spotlight::SegmentedControl::Kind::Accent, 38);
        const auto sync = [segments, combo = aa->combobox] {
            const QSignalBlocker blocker(segments);
            segments->SetCurrentIndex(combo->currentIndex());
            segments->setEnabled(combo->isEnabled());
        };
        sync();
        connect(aa->combobox, &QComboBox::currentIndexChanged, segments, sync);
        connect(segments, &Spotlight::SegmentedControl::CurrentChanged, aa->combobox,
                [combo = aa->combobox](int index) { SettingsPage::SetComboIndex(combo, index); });
        settings_page->AddAdvancedRow(graphics, QStringLiteral("anti_aliasing"),
                                      tr("Anti-aliasing"), {}, segments);
    }
    start_fullscreen = new Spotlight::ToggleSwitch;
    start_fullscreen->setChecked(UISettings::values.fullscreen.GetValue());
    settings_page->AddAdvancedRow(graphics, QStringLiteral("fullscreen_on_start"),
                                  tr("Fullscreen when a game starts"), {}, start_fullscreen);

    QList<std::pair<QString, QCheckBox*>> upscalers;
    for (const auto& [setting, name] : {std::pair<const Settings::BasicSetting*, QString>{
                                            &values.game_dlss_network, tr("Game DLSS")},
                                        {&values.nvidia_dlss, tr("NVIDIA DLSS")},
                                        {&values.amd_fsr4, tr("FSR 4")}}) {
        if (auto* editor = SettingsPage::Editor(gfx, *setting);
            editor && editor->checkbox && editor->isVisibleTo(gfx)) {
            upscalers.append({name, editor->checkbox});
        }
    }
    if (!upscalers.isEmpty()) {
        settings_page->AddAdvancedRow(
            graphics, QStringLiteral("game_upscaling"), tr("Game upscaling"),
            tr("Replaces the upscaler a game ships with. Only what this PC supports."),
            new ToggleSegments(upscalers));
    }

}

void ConfigureDialog::EnsureInput() {
    if (input_initialized) {
        return;
    }
    input_initialized = true;
    input_tab->Initialize(input_subsystem);
}

void ConfigureDialog::BuildControls(int category) {
    EnsureInput();
    const auto pages = input_tab->GetSubTabs();
    auto* input_tabs = input_tab->PlayerTabs();
    const int mapping = settings_page->AddSubPage(
        category, tr("Map buttons"),
        Spotlight::IsBigPictureActive() ? tr("Select a binding, then press a controller button")
                                        : tr("Click a binding, then press the button on your controller"));
    mapping_page = mapping;
    const auto& players = Settings::values.players.GetValue();
    vibration_strength.clear();
    vibration_touched.clear();
    const auto player_vibration = [](const Settings::PlayerInput& player) {
        return ConfigurationShared::VibrationSliderValue(player);
    };
    const auto vibration_text = [](int value) {
        return value == 0 ? tr("Off") : tr("%1%").arg(value);
    };
    const auto configure = [](QGroupBox* group, QPushButton* source) {
        auto* manage = SettingsPage::Manage(tr("Configure"));
        manage->setEnabled(group->isChecked());
        connect(group, &QGroupBox::toggled, manage, &QWidget::setEnabled);
        connect(manage, &QAbstractButton::clicked, source, &QPushButton::click);
        return manage;
    };
    auto* vibration_group = input_tab->findChild<QGroupBox*>(QStringLiteral("vibrationGroup"));
    auto* vibration_button = input_tab->findChild<QPushButton*>(QStringLiteral("vibrationButton"));
#ifdef HAVE_RENHDRUM
    rumble_mode = new QComboBox(vibration_group);
    rumble_mode->hide();
    rumble_mode->addItems({tr("Standard"), tr("HD rumble (RenHDrum)")});
    rumble_mode->setCurrentIndex(Settings::values.enable_renhdrum.GetValue() ? 1 : 0);
#endif
    auto* motion_group = input_tab->findChild<QGroupBox*>(QStringLiteral("motionGroup"));
    auto* motion_button = input_tab->findChild<QPushButton*>(QStringLiteral("motionButton"));
    QList<QSlider*> vibration_sliders;
    for (int i = 0; i < 8; ++i) {
        const auto key = [i](const char* name) {
            return QStringLiteral("player%1_%2").arg(i + 1).arg(QLatin1String(name));
        };
        vibration_strength.append(player_vibration(players[i]));
        vibration_touched.append(false);
        auto* type = pages[i]->findChild<QComboBox*>(QStringLiteral("comboControllerType"));
        auto* profile = pages[i]->findChild<QComboBox*>(QStringLiteral("comboProfiles"));
        auto* device = pages[i]->findChild<QComboBox*>(QStringLiteral("comboDevices"));

        auto* connected = input_tab->PlayerConnected(i);
        settings_page->AddAdvancedRow(category, key("connected"), tr("Connected"), {},
                                      SettingsPage::BindToggle(connected));
        const auto player_row = [&](const char* name, const QString& title, const QString& detail,
                                    QWidget* control) {
            auto* label = settings_page->AddAdvancedRow(category, key(name), title, detail, control);
            if (label && Spotlight::IsBigPictureActive()) {
                auto* row = SettingsPage::RowOf(label);
                row->setEnabled(connected->isChecked());
                connect(connected, &QCheckBox::toggled, row, &QWidget::setEnabled);
            }
        };
        player_row("type", tr("Controller type"), tr("What the game sees"),
                   SettingsPage::BindCombo(type));
        player_row(
            "device", tr("Input device"), {},
            SettingsPage::BindCombo(device, {}, {}, [player = input_tab->Player(i)] {
                emit player->RefreshInputDevices();
            }));
        if (i == 0) {
            if (auto* actions = input_tab->DirectJoyConActions()) {
                settings_page->AddAdvancedRow(category, key("direct_joycons"), tr("JoyCon2Link Direct"),
                                              {}, actions);
            }
        }
        auto* profiles = new QWidget;
        profiles->setProperty("stackBelowLabel", true);
        auto* profile_layout = new QHBoxLayout(profiles);
        profile_layout->setContentsMargins(0, 0, 0, 0);
        profile_layout->setSpacing(8);
        for (const auto& [button, label] :
             {std::pair{QStringLiteral("buttonProfilesNew"), tr("New profile")},
              std::pair{QStringLiteral("buttonProfilesSave"), tr("Save profile")}}) {
            profile_layout->addWidget(
                SettingsPage::BindButton(pages[i]->findChild<QPushButton*>(button), label));
        }
        profile_layout->addWidget(SettingsPage::BindCombo(profile, tr("None")));
        player_row("profile", tr("Player %1 profile").arg(i + 1), {}, profiles);
        auto* map_buttons = SettingsPage::Manage(tr("Configure"));
        connect(map_buttons, &QAbstractButton::clicked, this, [this, i, mapping, input_tabs] {
            input_tabs->setCurrentIndex(i);
            settings_page->SetCategory(mapping);
        });
        player_row("map", tr("Map buttons"), {}, map_buttons);

        settings_page->AddAdvancedRow(category, key("vibration"), tr("Vibration"),
                                      tr("All players"), SettingsPage::BindToggle(vibration_group));
        if (rumble_mode) {
            auto* mode = SettingsPage::BindCombo(rumble_mode);
            mode->setToolTip(tr("RenHDrum drives DualSense haptics over USB or Bluetooth. "
                                "Use only one wired DualSense. Switch 2 Pro HD rumble, Xbox One S "
                                "motor translation and Steam Controller (2026) grips are experimental. "
                                "Other controllers use standard rumble."));
            settings_page->AddAdvancedRow(category, key("rumble_mode"), tr("Rumble mode"),
                                          tr("All players · Standard fallback per controller"), mode);
        }
        auto* vibration = new QWidget;
        vibration->setProperty("spotlightTransparent", true);
        auto* vibration_layout = new QHBoxLayout(vibration);
        vibration_layout->setContentsMargins(0, 0, 0, 0);
        vibration_layout->setSpacing(6);
        auto* slider = new QSlider(Qt::Horizontal, vibration);
        slider->hide();
        slider->setRange(0, 150);
        slider->setValue(vibration_strength[i]);
        vibration_sliders.append(slider);
        auto* strength = SettingsPage::Text(vibration_text(slider->value()), 13, 600);
        strength->setProperty("sliderValue", true);
        strength->setMinimumWidth(44);
        strength->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        connect(slider, &QSlider::valueChanged, strength,
                [this, i, strength, vibration_text](int value) {
                    vibration_strength[i] = value;
                    vibration_touched[i] = true;
                    strength->setText(vibration_text(value));
                });
        vibration_layout->addWidget(SettingsPage::BindSlider(slider));
        vibration_layout->addWidget(strength);
        player_row("vibration_strength", tr("Strength"), tr("Rumble strength for this player"),
                   vibration);
        settings_page->AddAdvancedRow(category, key("vibration_options"), tr("Vibration options"),
                                      tr("Per-controller strength and tests"),
                                      configure(vibration_group, vibration_button));

        settings_page->AddAdvancedRow(category, key("console_mode"), tr("Console mode"), {},
                                      input_tab->BindConsoleMode());

        settings_page->AddAdvancedRow(category, key("motion"), tr("Motion"), tr("All players"),
                                      SettingsPage::BindToggle(motion_group));
        settings_page->AddAdvancedRow(category, key("motion_touch"), tr("Motion and touch"),
                                      tr("UDP servers, touch from button"),
                                      configure(motion_group, motion_button));
    }
    auto loaded_vibration = vibration_strength;
    connect(vibration_button, &QPushButton::clicked, this,
            [vibration_sliders, loaded_vibration, player_vibration]() mutable {
                const auto& current = Settings::values.players.GetValue();
                for (int i = 0; i < vibration_sliders.size(); ++i) {
                    const int value = player_vibration(current[i]);
                    if (value != loaded_vibration[i]) {
                        loaded_vibration[i] = value;
                        vibration_sliders[i]->setValue(value);
                    }
                }
            });

    settings_page->SetBuilder(mapping, [this, mapping] {
        settings_page->AddBlock(mapping, input_tab->MappingPage(), tr("Map buttons"));
    });
    connect(input_tab.get(), &ConfigureInput::AdvancedRequested, this,
            [this, category] { settings_page->SetTab(category, tr("Advanced")); });

    auto* advanced = pages[8];
    for (int i = 0; i < 8; ++i) {
        auto* swatches = new QWidget;
        auto* swatch_layout = new QHBoxLayout(swatches);
        swatch_layout->setContentsMargins(0, 0, 0, 0);
        swatch_layout->setSpacing(8);
        for (const auto& [part, name] : std::array{
                 std::pair{"left_body", tr("Left body")},
                 std::pair{"left_buttons", tr("Left buttons")},
                 std::pair{"right_body", tr("Right body")},
                 std::pair{"right_buttons", tr("Right buttons")},
             }) {
            auto* source = advanced->findChild<QPushButton*>(
                QStringLiteral("player%1_%2_button").arg(i + 1).arg(QLatin1String(part)));
            if (source != nullptr) {
                source->setProperty("spotlightBound", true);
                swatch_layout->addWidget(new ColourSwatch(source, name));
            }
        }
        settings_page->AddAdvancedRow(category, QStringLiteral("joycon_colours_%1").arg(i + 1),
                                      tr("Player %1").arg(i + 1), {}, swatches);
    }
    if (auto* touchscreen =
            advanced->findChild<QCheckBox*>(QStringLiteral("touchscreen_enabled"))) {
        touchscreen->setProperty("spotlightBound", true);
    }
    if (auto* touchscreen =
            advanced->findChild<QPushButton*>(QStringLiteral("touchscreen_advanced"))) {
        settings_page->AddAdvancedRow(category, QStringLiteral("touchscreen_advanced"),
                                      tr("Touchscreen"), {},
                                      SettingsPage::BindButton(touchscreen, tr("Advanced")));
    }
    if (auto* retro =
            debug_tab_tab->findChild<QCheckBox*>(QStringLiteral("enable_all_controllers"))) {
        settings_page->AddAdvancedRow(
            category, QStringLiteral("enable_all_controllers"), tr("Retro controller types"),
            tr("NES, SNES, N64, Genesis and Poké Ball Plus. Listed after reopening Settings."),
            SettingsPage::BindToggle(retro));
    }
    settings_page->AddPage(category, advanced, tr("Advanced"));
    BuildMicrophone(category, static_cast<ConfigureMicrophone*>(pages[9]));
}

void ConfigureDialog::BuildMicrophone(int category, ConfigureMicrophone* microphone) {
    auto* mic_devices = microphone->findChild<QComboBox*>(QStringLiteral("microphone_device"));
    auto* refresh = microphone->findChild<QPushButton*>(QStringLiteral("microphone_refresh"));
    auto* volume = microphone->findChild<QSlider*>(QStringLiteral("microphone_volume"));
    auto* level = microphone->findChild<QProgressBar*>(QStringLiteral("microphone_level"));
    auto* test = microphone->findChild<QPushButton*>(QStringLiteral("microphone_test"));
    auto* status = microphone->findChild<QLabel*>(QStringLiteral("microphone_status"));

    auto* device_control = new QWidget;
    auto* device_layout = new QHBoxLayout(device_control);
    device_layout->setContentsMargins(0, 0, 0, 0);
    device_layout->setSpacing(8);
    device_layout->addWidget(SettingsPage::BindCombo(mic_devices));
    auto* refresh_button = new Spotlight::CircleButton(QStringLiteral("arrow-clockwise"), 32);
    refresh_button->setToolTip(refresh->text());
    refresh_button->setAccessibleName(refresh_button->toolTip());
    refresh_button->setEnabled(refresh->isEnabled());
    connect(refresh_button, &QAbstractButton::clicked, refresh, &QAbstractButton::click);
    device_layout->addWidget(refresh_button);
    settings_page->AddAdvancedRow(category, QStringLiteral("microphone_device"), tr("Input device"),
                                  tr("The microphone games hear"), device_control);

    auto* volume_control = new QWidget;
    auto* volume_layout = new QHBoxLayout(volume_control);
    volume_layout->setContentsMargins(0, 0, 0, 0);
    volume_layout->setSpacing(10);
    volume_layout->addWidget(SettingsPage::BindSlider(volume));
    auto* volume_value = SettingsPage::Text(tr("%1%").arg(volume->value()), 13, 600);
    volume_value->setProperty("sliderValue", true);
    volume_value->setMinimumWidth(44);
    volume_value->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    connect(volume, &QSlider::valueChanged, volume_value,
            [volume_value](int value) { volume_value->setText(tr("%1%").arg(value)); });
    volume_layout->addWidget(volume_value);
    settings_page->AddAdvancedRow(category, QStringLiteral("microphone_volume"),
                                  tr("Microphone volume"), tr("Gain applied to the input"),
                                  volume_control);

    auto* level_control = new QWidget;
    auto* level_layout = new QHBoxLayout(level_control);
    level_layout->setContentsMargins(0, 0, 0, 0);
    level_layout->setSpacing(14);
    level_layout->addWidget(new LevelMeter(level), 0, Qt::AlignVCenter);
    auto* test_button = new Spotlight::PillButton(test->text());
    connect(test_button, &QAbstractButton::clicked, test, &QAbstractButton::click);
    level_layout->addWidget(test_button);
    const QString idle_detail = tr("Start a test and speak to check the input level");
    auto* detail = settings_page->AddAdvancedRow(category, QStringLiteral("microphone_level"),
                                                 tr("Input level"), idle_detail, level_control);
    const auto sync = [test, status, test_button, detail, idle_detail] {
        test_button->setText(test->text());
        test_button->updateGeometry();
        detail->setText(status->text().isEmpty() ? idle_detail : status->text());
    };
    sync();
    connect(microphone, &ConfigureMicrophone::StateChanged, detail, sync);
}

void ConfigureDialog::RebuildGameFolders() {
    while (auto* item = folders_layout->takeAt(0)) {
        item->widget()->hide();
        item->widget()->deleteLater();
        delete item;
    }
    for (int i = 0; i < game_dirs.size(); ++i) {
        const auto& folder = game_dirs[i];
        const bool built_in = IsBuiltInFolder(folder);
        const QString path = QString::fromStdString(folder.path);
        auto* menu_button = new Spotlight::CircleButton(QStringLiteral("dots-three"), 32);
        auto* menu = new QMenu(menu_button);
        const auto changed = [this] {
            game_dirs_changed = true;
            RebuildGameFolders();
        };
        const auto icon = [](QStringView name) {
            return Spotlight::Icon(name, Spotlight::Color::MenuInk(), 16);
        };
        menu->addAction(icon(u"folder-open"), tr("Open location"), this,
                        [this, path] { emit OpenGameFolderRequested(path); });
        auto* up = menu->addAction(icon(u"arrow-up"), tr("Move up"), this, [this, i, changed] {
            game_dirs.swapItemsAt(i, i - 1);
            changed();
        });
        up->setEnabled(i > 0);
        auto* down =
            menu->addAction(icon(u"arrow-down"), tr("Move down"), this, [this, i, changed] {
                game_dirs.swapItemsAt(i, i + 1);
                changed();
            });
        down->setEnabled(i + 1 < game_dirs.size());
        if (!built_in) {
            auto* scan = menu->addAction(tr("Scan subfolders"));
            scan->setCheckable(true);
            scan->setChecked(folder.deep_scan);
            connect(scan, &QAction::toggled, this, [this, i, changed](bool enabled) {
                game_dirs[i].deep_scan = enabled;
                changed();
            });
            menu->addSeparator();
            auto* remove =
                menu->addAction(Spotlight::Icon(u"trash", Spotlight::Color::AccentLight(), 16),
                                tr("Remove folder"), this, [this, i, changed] {
                                    game_dirs.removeAt(i);
                                    changed();
                                });
            remove->setProperty("spotlightDestructive", true);
        }
        connect(menu_button, &QAbstractButton::clicked, menu, [menu, menu_button] {
            menu->popup(menu_button->mapToGlobal(QPoint(
                menu_button->width() - menu->sizeHint().width(), menu_button->height() + 5)));
        });
        if (built_in) {
            const QString title = folder.path == "SDMC"       ? tr("SD card")
                                  : folder.path == "UserNAND" ? tr("User NAND")
                                                              : tr("System NAND");
            SettingsPage::AddRow(folders_layout, title, tr("Built-in location"),
                                 QStringLiteral("hard-drives"), Tints::Blue(), menu_button);
            continue;
        }
        auto* control = new QWidget;
        control->setProperty("spotlightTransparent", true);
        auto* control_layout = new QHBoxLayout(control);
        control_layout->setContentsMargins(0, 0, 0, 0);
        control_layout->setSpacing(14);
        auto* subfolders = new QCheckBox(tr("Subfolders"));
        subfolders->setChecked(folder.deep_scan);
        connect(subfolders, &QCheckBox::toggled, this, [this, i, changed](bool enabled) {
            game_dirs[i].deep_scan = enabled;
            changed();
        });
        control_layout->addWidget(subfolders);
        control_layout->addWidget(menu_button);
        SettingsPage::AddRow(folders_layout, QDir::toNativeSeparators(path),
                             folder.deep_scan ? tr("Subfolders scanned") : QString(),
                             QStringLiteral("folder"), Tints::Green(), control);
    }
    if (folder_summary != nullptr) {
        folder_summary->setText(GameFolderSummary());
    }
}

QString ConfigureDialog::GameFolderSummary() const {
    const auto custom = std::count_if(game_dirs.cbegin(), game_dirs.cend(),
                                      [](const auto& folder) { return !IsBuiltInFolder(folder); });
    return custom == 1 ? tr("1 folder added") : tr("%1 folders added").arg(custom);
}

void ConfigureDialog::AddGameFolder() {
    const QString path = QtCommon::FilePicker::GetExistingDirectory(this, tr("Select game folder"));
    const UISettings::GameDir dir{path.toStdString(), false, true};
    if (!path.isEmpty() && !game_dirs.contains(dir)) {
        game_dirs.append(dir);
        game_dirs_changed = true;
        RebuildGameFolders();
    }
}

bool ConfigureDialog::RunGetStarted(QWidget* wizard_parent) {
    settings_page->SetCategory(general_category);
    return OpenGetStarted(controls_category, get_started_presets, wizard_parent);
}

bool ConfigureDialog::OpenGetStarted(int controls, const QList<PresetCard*>& presets,
                                     QWidget* wizard_parent) {
    EnsureInput();
    const auto* player = input_tab->Player(0);
    Spotlight::GetStarted wizard(wizard_parent ? wizard_parent : this, system,
                                 {
                                     .game_folders =
                                         [this] {
                                             QStringList folders;
                                             for (const auto& folder : game_dirs) {
                                                 if (!IsBuiltInFolder(folder)) {
                                                     folders.append(
                                                         QString::fromStdString(folder.path));
                                                 }
                                             }
                                             return folders;
                                         },
                                     .add_game_folder = [this] { AddGameFolder(); },
                                     .controller = player->ControllerName(),
                                     .controller_device = player->DeviceName(),
                                     .controller_connected =
                                         input_tab->PlayerConnected(0)->isChecked(),
                                     .presets = presets,
                                 });
    if (isFullScreen()) {
        ConfigurationShared::FitSettingsToScreen(&wizard);
    }
    wizard.exec();
    if (wizard.MapButtonsRequested()) {
        settings_page->SetCategory(controls);
        input_tab->PlayerTabs()->setCurrentIndex(0);
        settings_page->SetCategory(mapping_page);
        return true;
    }
    return false;
}
