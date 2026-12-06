// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <QApplication>

#include "common/fs/fs_paths.h"
#include "common/fs/path_util.h"
#include "common/nx2_huge_pages.h"
#include "core/launch_params.h"
#include "nx2_switches.h"
#include "startup_checks.h"

#if LICHII_ROOM
#include <cstring>
#include "dedicated_room/lichii_room.h"
#endif
#ifdef __unix__
#include "qt_common/gui_settings.h"
#endif

#ifndef _WIN32
#include <sys/resource.h>
#endif

#if defined(__APPLE__)
#include <climits>
#include <cstdlib>
#include <cstring>
#endif

#include "lichii/spotlight/startup_prompt.h"
#include "lichii/spotlight/theme.h"
#include "main_window.h"

#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
#include <cstdio>
#include <QByteArray>
#include <QLibraryInfo>
#include <QRegularExpression>
#include <QString>
#include <QVersionNumber>
#include <QtGlobal>

namespace {
QtMessageHandler g_previous_qt_message_handler = nullptr;

/// The warning Qt's xcb plugin logs from its Xlib I/O error handler (ioErrorHandler in
/// qxcbconnection_basic.cpp, the same in Qt 6.4 to 6.11):
///     qWarning("The X11 connection broke: %s (code %d)", str, code);
/// with str one of the plugin's xcb connection error names. It is uncategorized (category
/// "default"), and the handler then returns into Xlib's _XDefaultIOError, which calls exit(1).
/// The plugin's other message, from its event loop (processXcbEvents in qxcbconnection.cpp):
///     qWarning("The X11 connection broke (error %d). Did the X11 server die?", error);
/// is followed by exit(1) up to Qt 6.8.2 (checked 6.4.3, 6.5.3, 6.6.3, 6.7.3, 6.8.0, 6.8.2) and by
/// QGuiApplication::exit() since 6.8.3 (checked 6.8.3, 6.9.0, 6.10.1, 6.11.1), which ends the
/// event loop and lets main return normally. It matches only when the Qt running is older than
/// 6.8.3. Only these exact messages match.
bool IsX11LossFollowedByExit(QtMsgType type, const QMessageLogContext& context,
                             const QString& message) {
    if (type != QtWarningMsg || qstrcmp(context.category, "default") != 0 ||
        !message.startsWith(QStringLiteral("The X11 connection broke"))) {
        return false;
    }
    static const QRegularExpression io_error(QStringLiteral(
        "^The X11 connection broke: (No error|I/O error|Unsupported extension used|Out of memory|"
        "Maximum allowed requested length exceeded|Failed to parse display string|"
        "No such screen on display|Error during FD passing|Unknown error) \\(code -?\\d+\\)$"));
    if (io_error.match(message).hasMatch()) {
        return true;
    }
    static const QRegularExpression event_loop(QStringLiteral(
        "^The X11 connection broke \\(error -?\\d+\\)\\. Did the X11 server die\\?$"));
    static const bool event_loop_exits = QLibraryInfo::version() < QVersionNumber(6, 8, 3);
    return event_loop_exits && event_loop.match(message).hasMatch();
}

/// When the X server goes away under a running game (gamescope stopped or killed), Xlib's
/// default I/O error handler (or, before Qt 6.8.3, the plugin's event loop) ends the process with
/// exit(1) right after one of the diagnostics above.
/// exit() runs the static destructors while the emulation threads still use those objects: the
/// process then crashed in a different thread every time. Nothing can be shown or saved without
/// the X server anyway, so the process ends at once instead, as gamescope's reaper would end it.
void EndOnX11ConnectionLoss(QtMsgType type, const QMessageLogContext& context,
                            const QString& message) {
    if (g_previous_qt_message_handler != nullptr) {
        g_previous_qt_message_handler(type, context, message);
    } else {
        const QByteArray text = qFormatLogMessage(type, context, message).toLocal8Bit();
        std::fprintf(stderr, "%s\n", text.constData());
    }
    if (IsX11LossFollowedByExit(type, context, message)) {
        std::fputs("Lichii: X server connection lost, ending the process without exit handlers\n",
                   stderr);
        std::fflush(stderr);
        std::_Exit(1);
    }
}
} // namespace
#endif

#ifdef _WIN32
#include <windows.h>
#include "common/string_util.h"
#endif

#ifdef _WIN32
static void OverrideWindowsFont() {
    // Qt5 chooses these fonts on Windows and they have fairly ugly alphanumeric/cyrillic characters
    // Asking to use "MS Shell Dlg 2" gives better other chars while leaving the Chinese Characters.
    const QString startup_font = QApplication::font().family();
    const QStringList ugly_fonts = {QStringLiteral("SimSun"), QStringLiteral("PMingLiU")};
    if (ugly_fonts.contains(startup_font)) {
        QApplication::setFont(QFont(QStringLiteral("MS Shell Dlg 2"), 9, QFont::Normal));
    }
}
#endif

/// The arguments without those QApplication takes for itself, which it removes before MainWindow
/// parses the rest: "-stylesheet" would otherwise read as -h and "-reverse" as -v.
static std::vector<char*> WithoutQtArguments(int argc, char* argv[]) {
    static constexpr std::array<std::string_view, 16> qt_options_with_value{
        "-platform", "-platformpluginpath", "-platformtheme", "-plugin", "-qwindowgeometry",
        "-geometry", "-qwindowtitle",       "-title",         "-qwindowicon", "-icon",
        "-session",  "-display",            "-name",          "-style",  "-stylesheet",
        "-qmljsdebugger"};
    static constexpr std::array<std::string_view, 6> qt_flags{
        "-reverse", "-testability", "-nograb", "-dograb", "-sync", "-widgetcount"};
    std::vector<char*> args{argv[0]};
    for (int i = 1; i < argc; ++i) {
        std::string_view arg{argv[i]};
        if (arg.starts_with("--")) {
            arg.remove_prefix(1);
        }
        const auto name = arg.substr(0, arg.find('='));
        if (std::ranges::find(qt_flags, arg) != qt_flags.end()) {
            continue;
        }
        if (std::ranges::find(qt_options_with_value, name) != qt_options_with_value.end()) {
            if (name.size() == arg.size()) {
                ++i;
            }
            continue;
        }
        args.push_back(argv[i]);
    }
    args.push_back(nullptr);
    return args;
}

static void PrintInformation(const std::string& text) {
#ifdef _WIN32
    // A GUI program has no console of its own. Output redirected to a file or pipe already has a
    // handle; otherwise write to the console of the shell that started it, if there is one.
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out == nullptr || out == INVALID_HANDLE_VALUE || GetFileType(out) == FILE_TYPE_UNKNOWN) {
        if (!AttachConsole(ATTACH_PARENT_PROCESS) || !freopen("CONOUT$", "w", stdout)) {
            MessageBoxW(nullptr, Common::UTF8ToUTF16W(text).c_str(), L"Lichii",
                        MB_OK | MB_ICONINFORMATION);
            return;
        }
        // The shell already printed its prompt: start on a new line.
        std::fputs("\n", stdout);
    }
#endif
    std::fputs(text.c_str(), stdout);
    std::fflush(stdout);
}

/// -h/--help and -v/--version print and exit before Lichii reads its settings or opens a window.
static bool PrintInformationRequested(int argc, char* argv[]) {
#if LICHII_ROOM
    // The dedicated room answers its own --help.
    if (std::any_of(argv + 1, argv + argc,
                    [](const char* arg) { return std::string_view{arg} == "--room"; })) {
        return false;
    }
#endif
    auto args = WithoutQtArguments(argc, argv);
    const auto text = Core::LaunchInformationText(int(args.size()) - 1, args.data());
    if (!text) {
        return false;
    }
    PrintInformation(*text);
    return true;
}

#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
/// On NVIDIA, Lichii keeps no driver pipeline cache of its own (DriverCachesPipelines) and relies on
/// the driver's disk cache, whose default limit is 1 GiB for the whole cache folder. A large Ocarina
/// of Time cache (~20,000 pipelines) fills it, and every boot then compiles the pipelines that no
/// longer fit again. Before anything loads the driver, give Lichii its own cache folder, so another
/// application running with the default limit can't trim it, and raise the limit to 10 GiB. A value
/// the user set for either variable is kept. Other drivers ignore both.
static void SetUpNvidiaShaderDiskCache() {
    if (std::getenv("__GL_SHADER_DISK_CACHE_PATH") == nullptr) {
        const char* const xdg_cache = std::getenv("XDG_CACHE_HOME");
        const char* const home = std::getenv("HOME");
        std::filesystem::path base;
        if (xdg_cache != nullptr && xdg_cache[0] == '/') {
            base = xdg_cache;
        } else if (home != nullptr && home[0] == '/') {
            base = std::filesystem::path{home} / ".cache";
        }
        if (!base.empty()) {
            const std::filesystem::path folder = base / "lichii" / "nvidia";
            std::error_code ec;
            std::filesystem::create_directories(folder, ec);
            if (!ec) {
                setenv("__GL_SHADER_DISK_CACHE_PATH", folder.c_str(), 0);
            }
        }
    }
    setenv("__GL_SHADER_DISK_CACHE_SIZE", "10737418240", 0);
}
#endif

int main(int argc, char* argv[]) {
    if (PrintInformationRequested(argc, argv)) {
        return 0;
    }
#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
    SetUpNvidiaShaderDiskCache();
#endif
    LoadNx2Switches(argv[0]);
    Common::Nx2HugePages::Apply();
#if LICHII_ROOM
    bool launch_room = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--room") == 0) {
            launch_room = true;
        }
    }

    if (launch_room) {
        LaunchRoom(argc, argv, true);
        return 0;
    }
#endif

    bool has_broken_vulkan = false;
    bool is_child = false;
    if (CheckEnvVars(&is_child)) {
        return 0;
    }

    if (StartupChecks(argv[0], &has_broken_vulkan,
                      Settings::values.perform_vulkan_check.GetValue())) {
        return 0;
    }

#ifdef LICHII_CRASH_DUMPS
    Breakpad::InstallCrashHandler();
#endif

    // Init settings params
    QCoreApplication::setOrganizationName(QStringLiteral("eden"));
    QCoreApplication::setApplicationName(QStringLiteral("Lichii"));

    // Increases the maximum open file limit.
    // TODO: This should be common to all frontends.
#ifdef _WIN32
    // MSVCRT limits this to 2048 for some inexplicable (and likely arcane) reason,
    // so we have to account for that as well.
#ifdef __MSVCRT__
    _setmaxstdio(2048);
#else
    _setmaxstdio(8192);
#endif // __MSVCRT__
#elif defined(__unix__) || defined(__APPLE__)
    // Raise the open file limit to at least 8192, or the hard limit.
    // Most sane systems should not hit the hard limit here.
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        rl.rlim_cur = std::min<rlim_t>(1048576, rl.rlim_max);
        setrlimit(RLIMIT_NOFILE, &rl);
    }
#endif // _WIN32

#if defined(__APPLE__)
    // Convert the relative path to an absolute path before the chdir
    char resolved[PATH_MAX];
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "-input-profile") == 0) {
            ++i;
        } else if (argv[i][0] != '-' && argv[i][0] != '/' && realpath(argv[i], resolved)) {
            argv[i] = strdup(resolved);
        }
    }

    // If you start a bundle (binary) on OSX without the Terminal, the working directory is "/".
    // But since we require the working directory to be the executable path for the location of
    // the user folder in the Qt Frontend, we need to cd into that working directory
    const auto bin_path = Common::FS::GetBundleDirectory() / "..";
    chdir(Common::FS::PathToUTF8String(bin_path).c_str());
#endif

#ifdef __unix__
    // Set the DISPLAY variable in order to open web browsers
    // TODO (lat9nq): Find a better solution for AppImages to start external applications
    if (QString::fromLocal8Bit(qgetenv("DISPLAY")).isEmpty()) {
        qputenv("DISPLAY", ":0");
    }

    if (GraphicsBackend::GetForceX11() && qEnvironmentVariableIsEmpty("QT_QPA_PLATFORM"))
        qputenv("QT_QPA_PLATFORM", "xcb");

    // Fix the Wayland appId. This needs to match the name of the .desktop file without the .desktop
    // suffix.
    QGuiApplication::setDesktopFileName(QStringLiteral("io.github.zortos293.lichii"));
#endif

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    // Disables the "?" button on all dialogs. Disabled by default on Qt6.
    QCoreApplication::setAttribute(Qt::AA_DisableWindowContextHelpButton);
#endif

    // Enables the core to make the qt created contexts current on std::threads
    QCoreApplication::setAttribute(Qt::AA_DontCheckOpenGLContextThreadAffinity);

#ifdef _WIN32
    // A native window (the render widget's, for the graphics surface) would otherwise make its
    // siblings native too: the loading screen and the game list, next to GRenderWindow. In
    // single-window borderless fullscreen those cover the main window, which Qt then no longer
    // repaints (see RenderWidget in bootmanager.cpp).
    QCoreApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
#endif

#ifdef _WIN32
    QApplication::setStyle(QStringLiteral("windowsvista"));
#endif

#if defined(__unix__) && !defined(__APPLE__) && !defined(__ANDROID__)
    // The handler only sees the X11 connection loss diagnostics while warnings of Qt's "default"
    // category are on: Qt drops filtered messages before calling it. Lichii doesn't filter them,
    // but with QT_LOGGING_RULES="default.warning=false" (or a rule that covers it) the process
    // ends through exit() as it did before this handler.
    g_previous_qt_message_handler = qInstallMessageHandler(EndOnX11ConnectionLoss);
#endif
    QApplication app(argc, argv);

#ifdef _WIN32
    OverrideWindowsFont();
#endif
    Spotlight::LoadFonts();

    // Workaround for QTBUG-85409, for Suzhou numerals the number 1 is actually \u3021
    // so we can see if we get \u3008 instead
    // TL;DR all other number formats are consecutive in unicode code points
    // This bug is fixed in Qt6, specifically 6.0.0-alpha1
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    const QLocale locale = QLocale::system();
    if (QStringLiteral("\u3008") == locale.toString(1)) {
        QLocale::setDefault(QLocale::system().name());
    }
#endif

    // Qt changes the locale and causes issues in float conversion using std::to_string() when
    // generating shaders
    setlocale(LC_ALL, "C");

    try {
        MainWindow main_window{has_broken_vulkan};
        main_window.show();
        app.connect(&app, &QGuiApplication::applicationStateChanged, &main_window,
                    &MainWindow::OnAppFocusStateChanged);
        return app.exec();
    } catch (const std::exception& exception) {
        Spotlight::StartupPrompt::Notify(nullptr, Spotlight::StartupPrompt::Tone::Error,
                                         QObject::tr("Lichii startup stopped"),
                                         QString::fromUtf8(exception.what()));
        return EXIT_FAILURE;
    }
}
