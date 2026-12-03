// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <filesystem>
#include <QElapsedTimer>
#include <QMainWindow>
#include <QPointer>
#include <QMessageBox>
#include <QFutureWatcher>
#include <QPushButton>
#include <QSet>
#include <QTimer>
#include <QTranslator>
#include <qaction.h>

#include "common/common_types.h"
#include "common/nextendo.h"
#include "common/nextendo_game_catalog.h"
#include "common/settings_enums.h"
#include "core/file_sys/nup_writer.h"
#include "frontend_common/content_manager.h"
#include "input_common/drivers/tas_input.h"
#include "qt_common/config/qt_config.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/game.h"
#include "lichii/compatibility_report.h"
#include "lichii/hotkeys.h"
#include "lichii/user_data_migration.h"

#ifdef Q_OS_WIN
#include "lichii/spotlight/top_bar.h"
#endif

#ifdef __unix__
#include <QDBusObjectPath>
#include <QSocketNotifier>
#include <QVariant>
#include <QtDBus/QDBusInterface>
#endif

#ifdef ENABLE_UPDATE_CHECKER
#include <QFuture>
#include <QFutureWatcher>
#include "frontend_common/update_checker.h"
#endif

class QtConfig;
class EmuThread;
class GameList;
class GImageInfo;
class GRenderWindow;
class LoadingScreen;
class OverlayDialog;
class BugReportDialog;
class ControllerDialog;
class QLabel;
class MultiplayerState;
class QPushButton;
class QProgressDialog;
class NupProgressDialog;
class ShaderWarmDialog;
class WhatsNewDialog;
class NxTools;
class QAbstractSlider;
class QMenu;
class QHBoxLayout;
class WaitTreeWidget;
class PerformanceOverlay;
namespace Spotlight {
class FullscreenHint;
class InGameBar;
class InGameMenu;
class StoppingOverlay;
} // namespace Spotlight
#ifdef HAS_RESHADE
class ConfigurePostProcessing;
#endif
enum class GameListOpenTarget;
enum class DumpRomFSTarget;
class GameListPlaceholder;

class QtAmiiboSettingsDialog;
class QtControllerSelectorDialog;
class QtProfileSelectionDialog;
class QtSoftwareKeyboardDialog;
class QtNXWebEngineView;

namespace VideoCore {
enum class FrameGenState : u8;
class ShaderNotify;
}
namespace Core {
enum class SystemResultStatus : u32;
} // namespace Core

namespace Core::Frontend {
struct CabinetParameters;
struct ControllerParameters;
struct InlineAppearParameters;
struct InlineTextParameters;
struct KeyboardInitializeParameters;
struct ProfileSelectParameters;
} // namespace Core::Frontend

namespace DiscordRPC {
class DiscordInterface;
}

namespace PlayTime {
class PlayTimeManager;
}

namespace FileSys {
class ContentProvider;
class ManualContentProvider;
class VfsFilesystem;
} // namespace FileSys

namespace InputCommon {
class InputSubsystem;
}

namespace Service::AM {
struct FrontendAppletParameters;
enum class AppletId : u32;
// this causes errors on debian -> enum class AppletProgramId : u64;
} // namespace Service::AM

namespace Service::AM::Frontend {
enum class SwkbdResult : u32;
enum class SwkbdTextCheckResult : u32;
enum class SwkbdReplyType : u32;
enum class WebExitReason : u32;
} // namespace Service::AM::Frontend

namespace Service::NFC {
class NfcDevice;
} // namespace Service::NFC

namespace Service::NFP {
enum class CabinetMode : u8;
} // namespace Service::NFP

namespace Ui {
class MainWindow;
}

namespace Spotlight {
class Launcher;
class RunningTitleBar;
} // namespace Spotlight

enum class EmulatedDirectoryTarget {
    NAND,
    SDMC,
};

namespace VkDeviceInfo {
class Record;
}

class MainWindow : public QMainWindow {
    Q_OBJECT

    /// Max number of recently loaded items to keep track of
    static const int max_recent_files_item = 10;

public:
    void UpdateUITheme();
    explicit MainWindow(bool has_broken_vulkan);
    ~MainWindow() override;

    bool DropAction(QDropEvent* event);
    void AcceptDropEvent(QDropEvent* event);

    std::filesystem::path GetShortcutPath(QtCommon::Game::ShortcutTarget target);

    /// Frames per second frame generation added since the last status bar update.
    [[nodiscard]] double FrameGenFps() const {
        return frame_gen_fps;
    }

    /// What NVIDIA DLSS ran as since the last status bar update, empty when it didn't run
    [[nodiscard]] const QString& DlssStatusText() const {
        return dlss_status_text;
    }

signals:

    /**
     * Signal that is emitted when a new EmuThread has been created and an emulation session is
     * about to start. At this time, the core system emulation has been initialized, and all
     * emulation handles and memory should be valid.
     */
    void EmulationStarting();

    /**
     * Signal that is emitted when emulation is about to stop. At this time, the EmuThread and core
     * system emulation handles and memory are still valid, but are about become invalid.
     */
    void EmulationStopping();

    // Signal that tells widgets to update icons to use the current theme
    void UpdateThemedIcons();

    void UpdateInstallProgress();

    void AmiiboSettingsFinished(bool is_success, const std::string& name);

    void ControllerSelectorReconfigureFinished(bool is_success);

    void ErrorDisplayFinished();

    void ProfileSelectorFinishedSelection(std::optional<Common::UUID> uuid);

    void SoftwareKeyboardSubmitNormalText(Service::AM::Frontend::SwkbdResult result,
                                          std::u16string submitted_text, bool confirmed);
    void SoftwareKeyboardSubmitInlineText(Service::AM::Frontend::SwkbdReplyType reply_type,
                                          std::u16string submitted_text, s32 cursor_position);

    void WebBrowserExtractOfflineRomFS();
    void WebBrowserClosed(Service::AM::Frontend::WebExitReason exit_reason, std::string last_url);

    void SigInterrupt();
    void sizeChanged(const QSize& size);
    void positionChanged(const QPoint& pos);
    void statsUpdated(const Core::PerfStatsResults& results,
                      const VideoCore::ShaderNotify& shaders);

public slots:
    void OnLoadComplete();
    void OnExecuteProgram(std::size_t program_index);
    bool OnLaunchInNewSession(u64 program_id, std::vector<std::vector<u8>> parameters);
    void OnExit();
    void OnSaveConfig();
    void AmiiboSettingsShowDialog(const Core::Frontend::CabinetParameters& parameters,
                                  std::shared_ptr<Service::NFC::NfcDevice> nfp_device);
    void AmiiboSettingsRequestExit();
    void ControllerSelectorReconfigureControllers(
        const Core::Frontend::ControllerParameters& parameters);
    void ControllerSelectorRequestExit();
    void SoftwareKeyboardInitialize(
        bool is_inline, Core::Frontend::KeyboardInitializeParameters initialize_parameters);
    void SoftwareKeyboardShowNormal();
    void SoftwareKeyboardShowTextCheck(
        Service::AM::Frontend::SwkbdTextCheckResult text_check_result,
        std::u16string text_check_message);
    void SoftwareKeyboardShowInline(Core::Frontend::InlineAppearParameters appear_parameters);
    void SoftwareKeyboardHideInline();
    void SoftwareKeyboardInlineTextChanged(Core::Frontend::InlineTextParameters text_parameters);
    void SoftwareKeyboardExit();
    void ErrorDisplayDisplayError(QString error_code, QString error_text);
    void ErrorDisplayRequestExit();
    void ProfileSelectorSelectProfile(const Core::Frontend::ProfileSelectParameters& parameters);
    void ProfileSelectorRequestExit();
    void WebBrowserOpenWebPage(const std::string& main_url, const std::string& additional_args,
                               bool is_local);
    void WebBrowserRequestExit();
    void OnAppFocusStateChanged(Qt::ApplicationState state);
    void OnTasStateChanged();

private:
    /// Updates an action's shortcut and text to reflect an updated hotkey from the hotkey registry.
    void LinkActionShortcut(QAction* action, const QString& action_name,
                            const bool tas_allowed = false);

    void InitializeWidgets();
    void InitializeDebugWidgets();
    void InitializeRecentFileMenuActions();

    void SetDefaultUIGeometry();
    void RestoreUIState();

    void ConnectWidgetEvents();
    void ConnectMenuEvents();
    void UpdateMenuState();

    void SetupPrepareForSleep();

    void PreventOSSleep();
    void AllowOSSleep();

    bool LoadROM(const QString& filename, Service::AM::FrontendAppletParameters params);
    void BootGame(const QString& filename, Service::AM::FrontendAppletParameters params,
                  StartGameType with_config = StartGameType::Normal);
    void BootGameFromList(const QString& filename, StartGameType with_config);
    /// Ends the session and waits for it; next says on the stopping overlay what follows.
    void ShutdownGame(const QString& next = {});
    void ExitIfEmulationThreadStuck();

    void SetDiscordEnabled(bool state);
    void LoadAmiibo(const QString& filename);

    bool SelectAndSetCurrentUser(const Core::Frontend::ProfileSelectParameters& parameters);
    bool ConfirmLowRamBoot(const QString& filename,
                           const Service::AM::FrontendAppletParameters& params);

    /**
     * Stores the filename in the recently loaded files list.
     * The new filename is stored at the beginning of the recently loaded files list.
     * After inserting the new entry, duplicates are removed meaning that if
     * this was inserted from \a OnMenuRecentFile(), the entry will be put on top
     * and remove from its previous position.
     *
     * Finally, this function calls \a UpdateRecentFiles() to update the UI.
     *
     * @param filename the filename to store
     */
    void StoreRecentFile(const QString& filename);

    /**
     * Updates the recent files menu.
     * Menu entries are rebuilt from the configuration file.
     * If there is no entry in the menu, the menu is greyed out.
     */
    void UpdateRecentFiles();

    /**
     * If the emulation is running,
     * asks the user if he really want to close the emulator
     *
     * @return true if the user confirmed
     */
    bool ConfirmClose();
    bool ConfirmChangeGame();
    bool ConfirmForceLockedExit();
    void RequestGameExit();
    void changeEvent(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void moveEvent(QMoveEvent* event) override;

    std::string CreateTASFramesString(
        std::array<size_t, InputCommon::TasInput::PLAYER_NUMBER> frames) const;

#ifdef __unix__
    void SetupSigInterrupts();
    static void HandleSigInterrupt(int);
    void OnSigInterruptNotifierActivated();
#endif
    void SetGamemodeEnabled(bool state);

    Service::AM::FrontendAppletParameters ApplicationAppletParameters();
    Service::AM::FrontendAppletParameters LibraryAppletParameters(u64 program_id,
                                                                  Service::AM::AppletId applet_id);

private slots:
    void OnStartGame();
    void OnRestartGame();
    void OnPauseGame();
    void OnPauseContinueGame();
    void OnStopGame();
    void OnPrepareForSleep(bool prepare_sleep);
    void OnMenuReportCompatibility();
    void OnOpenModsPage();
    void OnOpenUserHandbook();

    /// Called whenever a user selects a game in the game list widget.
    void OnGameListLoadFile(QString game_path, u64 program_id);
    void OnGameListOpenFolder(u64 program_id, GameListOpenTarget target,
                              const std::string& game_path);
    void OnGameListRemoveInstalledEntry(u64 program_id, QtCommon::Game::InstalledEntryType type);
    void OnGameListRemoveFile(u64 program_id, QtCommon::Game::GameListRemoveTarget target,
                              const std::string& game_path);
    void OnGameListRemovePlayTimeData(u64 program_id);
    void OnGameListSetPlayTime(u64 program_id);
    void OnGameListDumpRomFS(u64 program_id, const std::string& game_path, DumpRomFSTarget target);
    void OnGameListVerifyIntegrity(const std::string& game_path);
    void OnGameListConvertToNup(const std::string& game_path);
    void OnGameListPrepareShaderWarm(u64 program_id, const std::string& game_path);
    void OnGameListDeleteShaderWarm(u64 program_id);
    void OnGameListPrecompileShaders(u64 program_id, const std::string& game_path, bool on);
    void PrepareShaderPrecache(u64 title_id, const std::filesystem::path& game_path);
    void OnGameListExtractNup(const std::string& game_path);
    void OnGameListEditNupMetadata(const std::string& game_path);
    void OnGameListCopyTID(u64 program_id);
    void OnGameListCreateShortcut(u64 program_id, const std::string& game_path,
                                  const QtCommon::Game::ShortcutTarget target);
    void OnGameListOpenDirectory(const QString& directory);
    void OnGameListAddDirectory();
    void OnGameListShowList(bool show);
    void OnGameListOpenPerGameProperties(u64 title_id, const std::string& file);
    void OnLinkToRyujinx(const u64& program_id);
    void OnMenuLoadFile();
    void OnMenuLoadFolder();
    void IncrementInstallProgress();
    void OnMenuInstallToNAND();
    void OnMenuRecentFile();
    void OnConfigure();
    void OnConfigureTas();
    void OnDecreaseVolume();
    void OnIncreaseVolume();
    void OnMute();
    void OnTasStartStop();
    void OnTasRecord();
    void OnTasReset();
    void OnToggleGraphicsAPI();
    void OnToggleDockedMode();
    void OnToggleGpuAccuracy();
    void OnToggleAdaptingFilter();
    void OnConfigurePerGame();
    void OnOpenModStore();
    void OnLoadAmiibo();
    void OnOpenRootDataFolder();
    void OnOpenNANDFolder();
    void OnOpenSDMCFolder();
    void OnOpenModFolder();
    void OnOpenLogFolder();
    void OnVerifyInstalledContents();
    void OnInstallFirmware();
    void OnInstallFirmwareFromZIP();
    void OnInstallDecryptionKeys();
    void MaybeShowStartupWhatsNew();
    void OnWhatsNew();
    void OnAbout();
    void OnEdenDependencies();
    void OnApplyRecommendedSettings();
    void OnRestorePreviousSettings();
    void OnDataDialog();
    void OnFocusLibrarySearch();
    void OnToggleStatusBar();
    void OnTogglePerfOverlay();
#ifdef HAS_RESHADE
    void OnPostProcessingShaders();
#endif
    void OnGameListRefresh();
    void InitializeHotkeys();
    void ToggleFullscreen();
    bool UsingExclusiveFullscreen();
    void ShowFullscreen();
    void HideFullscreen();
    void ToggleWindowMode();
    void ResetWindowSize(u32 width, u32 height);
    void ResetWindowSize720();
    void ResetWindowSize900();
    void ResetWindowSize1080();

    void SetGameListMode(Settings::GameListMode mode);
    void SetGridView();
    void SetTreeView();
    void SetCarouselView();

    void CheckIconSize();
    void ToggleShowGameName();

    void LaunchFirmwareApplet(u64 program_id, std::optional<Service::NFP::CabinetMode> mode);
    void OnCreateHomeMenuDesktopShortcut();
    void OnCreateHomeMenuApplicationMenuShortcut();
    void OnCaptureScreenshot();
    void OnReportBug();
    /// Checks for decryption keys; `prompt` asks to install them when they are missing.
    void OnCheckFirmwareDecryption(bool prompt = true);
#ifdef __unix__
    void OnCheckGraphicsBackend();
#endif
    void OnLanguageChanged(const QString& locale);
    void OnMouseActivity();
    bool OnShutdownBegin();
    void OnShutdownBeginDialog(const QString& next);
    void OnEmulationStopped();
    void OnEmulationStopTimeExpired();
    void OnEmulationStopTimeout();
    /// True while the emulation thread's teardown still makes progress (Common::ShutdownProgress
    /// moved since the last call), for at most MaxEmuThreadShutdownMs after it was asked to stop.
    bool EmulationShutdownProgressing();

#ifdef ENABLE_UPDATE_CHECKER
    // A manual check reports every outcome and ignores the skipped release and remind-later time.
    void CheckForUpdates(bool manual);
    void OnEmulatorUpdateAvailable();
#endif
    void KeepNextendoSessionAlive();
    // When a game boots with online play on: says why nextendo.network refuses it, if it does.
    void CheckNextendoOnlineStatus();
    // When a game boots with online play on: says when the signed game catalogue doesn't accept
    // its version.
    void CheckNextendoGameVersion(u64 title_id, std::string version);
    // While a game runs: refreshes the friend list the friend service reads and sends presence.
    void UpdateNextendoSocial();
    // Pulls the Nextendo nickname and picture into the current user. Not while a game runs, as
    // the guest reads the profile.
    void SyncNextendoProfile(bool force);

private:
    using NupJobProgress =
        std::function<void(const QString& step, const FileSys::Nup::PackProgress& progress)>;
    /// Runs a NUP job on a worker behind the progress card. work reports its progress and
    /// returns what to run on the UI thread when it is done.
    void StartNupJob(
        const std::string& game_path, const QString& operation, const QString& title,
        const QPixmap& icon,
        std::function<std::function<void()>(const NupJobProgress&, const std::atomic_bool*)> work);
    void ConvertDumpToNup(const std::filesystem::path& root, const std::string& game_path);
    void ConvertPackageToNup(const std::string& game_path);
    /// Whether the game file may be rewritten now: not while its game runs or another job does.
    bool CanRewriteArchive(const std::string& game_path, const QString& title);
    /// Writes the edit into the NUP behind the progress card; the original is replaced only when
    /// the new file is complete.
    void WriteNupMetadata(const std::string& game_path, FileSys::Nup::MetadataEdit edit,
                          const QString& title, const QPixmap& icon,
                          std::function<void()> on_success = {});
    /// An icon picked in Game Settings goes into the NUP or NX file; edit opens the file's editor.
    void WriteArchiveFromSettings(u64 title_id, const std::string& game_path,
                                  const std::optional<QByteArray>& icon, bool edit);
    void OnGameListNxTool(const std::string& game_path, void (NxTools::*tool)(const std::string&));
    void OnGameListEditNxMetadata(const std::string& game_path);
    bool CanWriteNxMetadata();
    bool PrepareNxMetadataWrite();
    void RemovePlayTimeData(u64 program_id);
    ContentManager::InstallResult InstallNCA(const QString& filename);
    void UpdateWindowTitle(std::string_view title_name = {}, std::string_view title_version = {},
                           std::string_view gpu_vendor = {});
    void OnApplicationChanged(u64 program_id);
    void UpdateDockedButton();
    void UpdateAPIText();
    void UpdateFilterText();
    void UpdateAAText();
    void UpdatePostShaderText();
    void UpdateFrameGenButton();

    void UpdateVolumeUI();
    void UpdateStatusBar();
    void UpdateOnlineSpeedLock();
    void ToggleInGameMenu();
    void UpdateInGameGraphicsSummary();
    void UpdateGPUAccuracyButton();
    void UpdateStatusButtons();
    void UpdateLetterboxBars();
    void UpdateMenuIcons();
    void UpdateUISettings();
    void UpdateInputDrivers();
    void HideMouseCursor();
    void ShowMouseCursor();
    void OpenURL(const QUrl& url);
    void LoadTranslation();
    void OpenPerGameConfiguration(u64 title_id, const std::string& file_name);
    bool OpenModStore(QWidget* parent, u64 initial_title_id, const std::string& file_name,
                      QSet<QString>& store_toggled);
    bool CheckFirmwarePresence();
    void SetFirmwareVersion();
    void SetFPSSuffix();
    /**
     * Open (or not) the right confirm dialog based on current setting and game exit lock
     * @returns true if the player confirmed or the settings do no require it
     */
    bool ConfirmShutdownGame();

    QString GetTasStateDescription() const;
    bool CreateShortcutMessagesGUI(QWidget* parent, int imsg, const QString& game_title);

    /**
     * Mimic the behavior of QMessageBox::question but link controller navigation to the dialog
     * The only difference is that it returns a boolean.
     *
     * @returns true if buttons contains QMessageBox::Yes and the user clicks on the "Yes" button.
     */
    bool question(QWidget* parent, const QString& title, const QString& text,
                  QMessageBox::StandardButtons buttons =
                      QMessageBox::StandardButtons(QMessageBox::Yes | QMessageBox::No),
                  QMessageBox::StandardButton defaultButton = QMessageBox::NoButton);

    std::unique_ptr<Ui::MainWindow> ui;

    std::unique_ptr<DiscordRPC::DiscordInterface> discord_rpc;
    std::unique_ptr<PlayTime::PlayTimeManager> play_time_manager;
    std::shared_ptr<InputCommon::InputSubsystem> input_subsystem;

#ifdef ENABLE_UPDATE_CHECKER
    QFuture<UpdateChecker::CheckResult> update_future;
    QFutureWatcher<UpdateChecker::CheckResult> update_watcher;
    bool update_check_running{};
    bool update_check_manual{};
#endif

    MultiplayerState* multiplayer_state = nullptr;
    void RememberSpeedLimitBeforeHotkey();
    void UndoSessionSpeedChanges();
    /// The speed limit before the session's first Toggle Framerate Limit / turbo / slow hotkey,
    /// and whether it was the global or the per-game value. Undone when the game stops, so the
    /// hotkeys only last for the session; a change made in the configuration dialogs is kept.
    struct SessionSpeedLimit {
        bool value;
        bool using_global;
    };
    std::optional<SessionSpeedLimit> speed_limit_before_hotkeys;
    bool online_speed_was_locked = false;

    GRenderWindow* render_window = nullptr;
    GameList* game_list = nullptr;
    Spotlight::Launcher* launcher = nullptr;
    Spotlight::RunningTitleBar* running_title_bar = nullptr;
    LoadingScreen* loading_screen = nullptr;
    QTimer shutdown_timer;
    QTimer emu_terminate_timer;
    bool shutdown_game_in_progress{};
    QElapsedTimer emu_force_stop_clock;
    u64 shutdown_progress_seen{};
    QTimer nextendo_session_timer;
    QFutureWatcher<Common::Nextendo::SignOutReason> nextendo_session_watcher;
    QFutureWatcher<std::optional<Common::Nextendo::OnlineStatus>> nextendo_status_watcher;
    // The profile nextendo_status_watcher checks.
    Common::UUID nextendo_status_profile;
    QFutureWatcher<std::optional<Common::Nextendo::GameCatalog>> nextendo_catalog_watcher;
    std::optional<std::pair<u64, std::string>> nextendo_version_check;
    QTimer nextendo_social_timer;
    QFutureWatcher<void> nextendo_social_watcher;
    QFutureWatcher<std::optional<Common::Nextendo::ProfilePull>> nextendo_profile_watcher;
    Common::UUID nextendo_profile_user;
    // A forced pull that has to wait for the game to stop or for the running pull.
    bool nextendo_profile_force{};
    Spotlight::StoppingOverlay* shutdown_dialog{};
    BugReportDialog* bug_report_dialog{};
    PerformanceOverlay* perf_overlay = nullptr;
#ifdef HAS_RESHADE
    ConfigurePostProcessing* post_processing_dialog = nullptr;
#endif

    GameListPlaceholder* game_list_placeholder = nullptr;

    std::vector<VkDeviceInfo::Record> vk_device_records;

    Spotlight::InGameBar* ingame_bar = nullptr;
    Spotlight::InGameMenu* ingame_menu = nullptr;
    Spotlight::FullscreenHint* fullscreen_hint = nullptr;
    Spotlight::FullscreenHint* fullscreen_shader_toast = nullptr;
    QMenu* quick_controls = nullptr;
    QAction* ingame_menu_action = nullptr;
    QAction* tas_action = nullptr;
    QAction* firmware_action = nullptr;
    QAction* gpu_accuracy_action = nullptr;
    QAction* renderer_status_action = nullptr;
    QAction* refresh_action = nullptr;
    QAction* dock_status_action = nullptr;
    QAction* filter_status_action = nullptr;
    QAction* aa_status_action = nullptr;
    QAction* post_shader_status_action = nullptr;
    QAction* frame_gen_status_action = nullptr;
    QAction* mute_action = nullptr;
    QAction* speed_limit_action = nullptr;
    QAction* turbo_action = nullptr;
    QAction* slow_action = nullptr;
    QString frame_gen_status_text;
    QString session_status_text;
    bool ingame_fullscreen = false;
    bool fullscreen_hint_shown = false;
    bool fullscreen_shader_active = false;

    VideoCore::FrameGenState frame_gen_state{};
    u64 frame_gen_frames = 0;
    u64 dlss_evaluations = 0;
    QString dlss_status_text;
    bool frame_gen_generating = false;
    double frame_gen_fps = 0.0;
    QElapsedTimer frame_gen_fps_timer;
    QAbstractSlider* volume_slider = nullptr;
    QTimer status_bar_update_timer;

    // Stores what suffix to add to the FPS counter, e.g. Unlocked.
    QString m_fpsSuffix{};

    UserDataMigrator user_data_migrator;
    std::unique_ptr<QtConfig> config;
    bool per_game_auto_preset = false;

    // Whether emulation is currently running in Lichii.
    bool emulation_running = false;
    std::optional<CompatibilityReporting::Session> report_session;
    bool boot_in_progress = false;
    bool mod_store_open = false;
    QMetaObject::Connection startup_qlaunch_connection;
    QMetaObject::Connection library_launch_connection;
    bool close_pending = false;
    // The "Close Lichii?" card while it is shown (ConfirmClose)
    QPointer<QDialog> close_confirmation;
    // The path to the game currently running
    QString current_game_path;
    QString current_game_title;
    // Whether a user was set on the command line (skips UserSelector if it's forced to show up)
    bool user_flag_cmd_line = false;

    bool auto_paused = false;
    bool auto_muted = false;
#ifdef __APPLE__
    u32 sleep_assertion_id = 0;
#endif
    QTimer mouse_hide_timer;
    QTimer update_input_timer;

    QString startup_icon_theme;

    QActionGroup* game_size_actions;

    // Debugger panes
    ControllerDialog* controller_dialog = nullptr;

    QAction* actions_recent_files[max_recent_files_item];

    // stores default icon theme search paths for the platform
    QStringList default_theme_paths;

    HotkeyRegistry hotkey_registry;

    QTranslator translator;

    // Install progress dialog
    QProgressDialog* install_progress = nullptr;
    NupProgressDialog* nup_progress = nullptr;
    QFutureWatcher<FileSys::Nup::PackResult> nup_watcher;
    std::shared_ptr<std::atomic_bool> nup_cancel;
    bool nup_running{};
    QPointer<ShaderWarmDialog> shader_warm_dialog;
    QPointer<WhatsNewDialog> whats_new_dialog;
    bool startup_whats_new_pending{};
    NxTools* nx_tools = nullptr;
    bool nx_metadata_write_in_progress = false;
    /// The game whose local artwork goes once its icon is written into its NX archive.
    u64 nx_artwork_title_id{};
    std::string nup_source_path;

    // Last game booted, used for multi-process apps
    QString last_filename_booted;

    // Applets
    QtAmiiboSettingsDialog* cabinet_applet = nullptr;
    QtControllerSelectorDialog* controller_applet = nullptr;
    QtProfileSelectionDialog* profile_select_applet = nullptr;
    QDialog* error_applet = nullptr;
    QtSoftwareKeyboardDialog* software_keyboard = nullptr;
    QtNXWebEngineView* web_applet = nullptr;

    // True if amiibo file select is visible
    bool is_amiibo_file_select_active{};

    // True if load file select is visible
    bool is_load_file_select_active{};

    // True if TAS recording dialog is visible
    bool is_tas_recording_dialog_active{};

#ifdef __unix__
    QSocketNotifier* sig_interrupt_notifier;
    static std::array<int, 3> sig_interrupt_fds;
#endif

    std::filesystem::path GetEdenCommand();

    void CreateShortcut(const std::string& game_path, const u64 program_id,
                        const std::string& game_title, QtCommon::Game::ShortcutTarget target,
                        std::string arguments, const bool needs_title);

protected:
#ifdef Q_OS_WIN
    bool event(QEvent* event) override;
    bool nativeEvent(const QByteArray& event_type, void* message, qintptr* result) override;
#endif
    void dropEvent(QDropEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;

#ifdef Q_OS_WIN
private:
    Spotlight::WindowsWindowFrame window_frame;
#endif
};
