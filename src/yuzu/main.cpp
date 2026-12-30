// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdio>
#include <atomic>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <csignal>
#include <map>
#include <thread>
#include <string>

#include <QApplication>
#ifdef Q_OS_LINUX
#include <QFont>
#include <QProcess>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#endif

#include "common/driver_shader_cache.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "frontend_common/config.h"
#include "startup_checks.h"
#include "video_core/renderer_vulkan/nvn/nvn_debug.h"
#include "video_core/shader_warm/shader_warm_builder.h"
#include "common/nx2_heap.h"
#include "yuzu/nx2_switches.h"

#if YUZU_ROOM
#include <cstring>
#include "dedicated_room/yuzu_room.h"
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

#include "yuzu/home/fork_updater.h"
#include "main_window.h"

#ifdef ENABLE_UPDATE_CHECKER
#include "updater/tester_build_launcher.h"
#include "updater/tester_build_main.h"
#endif

#ifdef YUZU_CRASH_DUMPS
#include "yuzu/breakpad.h"
#endif

#ifdef _WIN32
#include <QScreen>
#endif

#ifdef Q_OS_LINUX
static void ApplyDesktopInterfaceFont() {
    const auto desktops = qEnvironmentVariable("XDG_CURRENT_DESKTOP").split(QLatin1Char(':'));
    if (desktops.contains(QStringLiteral("KDE"), Qt::CaseInsensitive)) {
        const auto path = QStandardPaths::locate(QStandardPaths::GenericConfigLocation,
                                                 QStringLiteral("kdeglobals"));
        if (!path.isEmpty()) {
            const QSettings settings(path, QSettings::IniFormat);
            QFont font;
            const auto description =
                settings.value(QStringLiteral("font")).toStringList().join(QLatin1Char(','));
            if (!description.isEmpty() && font.fromString(description)) {
                QApplication::setFont(font);
            }
        }
        return;
    }
    if (!desktops.contains(QStringLiteral("GNOME"), Qt::CaseInsensitive)) {
        return;
    }

    QProcess settings;
    settings.start(QStringLiteral("gsettings"),
                   {QStringLiteral("get"), QStringLiteral("org.gnome.desktop.interface"),
                    QStringLiteral("font-name")});
    if (!settings.waitForFinished(350)) {
        if (settings.state() != QProcess::NotRunning) {
            settings.kill();
            settings.waitForFinished();
        }
        return;
    }
    if (settings.exitStatus() != QProcess::NormalExit || settings.exitCode() != 0) {
        return;
    }

    const QRegularExpression description(QStringLiteral(R"(^'(.+) ([0-9]+(?:\.[0-9]+)?)'$)"));
    const auto match =
        description.match(QString::fromUtf8(settings.readAllStandardOutput()).trimmed());
    if (match.hasMatch() && match.captured(2).toDouble() > 0) {
        QFont font = QApplication::font();
        auto families = font.families();
        families.prepend(QStringLiteral("Noto Sans"));
        families.prepend(match.captured(1));
        font.setFamilies(families);
        font.setPointSizeF(match.captured(2).toDouble());
        QApplication::setFont(font);
    }
}
#endif

static Qt::HighDpiScaleFactorRoundingPolicy GetHighDpiRoundingPolicy() {
#ifdef _WIN32
    // For Windows, we want to avoid scaling artifacts on fractional scaling ratios.
    // This is done by setting the optimal scaling policy for the primary screen.

    // Create a temporary QApplication.
    int temp_argc = 0;
    char** temp_argv = nullptr;
    QApplication temp{temp_argc, temp_argv};

    // Get the current screen geometry.
    const QScreen* primary_screen = QGuiApplication::primaryScreen();
    if (primary_screen == nullptr) {
        return Qt::HighDpiScaleFactorRoundingPolicy::PassThrough;
    }

    const QRect screen_rect = primary_screen->geometry();
    const qreal real_ratio = primary_screen->devicePixelRatio();
    const qreal real_width = std::trunc(screen_rect.width() * real_ratio);
    const qreal real_height = std::trunc(screen_rect.height() * real_ratio);

    // Recommended minimum width and height for proper window fit.
    // Any screen with a lower resolution than this will still have a scale of 1.
    constexpr qreal minimum_width = 1350.0;
    constexpr qreal minimum_height = 900.0;

    const qreal width_ratio = std::max(1.0, real_width / minimum_width);
    const qreal height_ratio = std::max(1.0, real_height / minimum_height);

    // Get the lower of the 2 ratios and truncate, this is the maximum integer scale.
    const qreal max_ratio = std::trunc(std::min(width_ratio, height_ratio));
    return max_ratio > real_ratio ? Qt::HighDpiScaleFactorRoundingPolicy::Round
                                  : Qt::HighDpiScaleFactorRoundingPolicy::Floor;
#else
    // Other OSes should be better than Windows at fractional scaling.
    return Qt::HighDpiScaleFactorRoundingPolicy::PassThrough;
#endif
}

// The NX2 switches are read from the environment (EDEN_NX2_*), which a GUI launch has no way to
// set. nx2_switches.txt holds "NAME=VALUE" lines, one per line, '#' comments. A variable already
// in the real environment always wins, so a launcher script can still override one run; between
// files the later one wins, so the copy next to the executable (shipped with the build) can be
// overridden by the user's copy (Nx2Switches::UserFilePath: %APPDATA%\eglantine, or the portable user
// folder) without editing the one that gets replaced.
static void ParseSwitchFile(const std::filesystem::path& path,
                            std::map<std::string, std::string>& entries) {
    std::ifstream file{path};
    if (!file) {
        return;
    }
    constexpr const char* blank = " \t\r";
    std::string line;
    while (std::getline(file, line)) {
        line.erase(0, line.find_first_not_of(blank));
        line.erase(line.find_last_not_of(blank) + 1);
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string name = line.substr(0, eq);
        std::string value = line.substr(eq + 1);
        name.erase(name.find_last_not_of(blank) + 1);
        value.erase(0, value.find_first_not_of(blank));
        if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
        }
        if (!name.empty()) {
            entries.insert_or_assign(std::move(name), std::move(value));
        }
    }
}

static std::filesystem::path GetSwitchExeDirectory(const char* argv0) {
#ifdef _WIN32
    return Common::FS::GetExeDirectory();
#else
    std::error_code ec;
#ifdef __linux__
    if (auto exe = std::filesystem::read_symlink("/proc/self/exe", ec); !ec) {
        return exe.parent_path();
    }
#endif
    const auto exe = std::filesystem::absolute(argv0, ec);
    return ec ? std::filesystem::path{} : exe.parent_path();
#endif
}

// v394: the values this build was tuned with, so it runs the same without any nx2_switches.txt. The
// files and the environment go over them; EDEN_NX2_BUILTIN=0 in the environment leaves them out.
// Those that depend on the machine adapt to it: the CPU layout needs a hybrid processor with six
// performance cores and does nothing elsewhere, and the workers follow the number of threads.
static void AddBuiltinSwitches(std::map<std::string, std::string>& entries) {
    if (const char* value = std::getenv("EDEN_NX2_BUILTIN"); value != nullptr && value[0] == '0') {
        return;
    }
    static constexpr std::pair<const char*, const char*> values[]{
        {"EDEN_NX2_TEMPORAL_CLIP", "2.0"},
        {"EDEN_NX2_TEMPORAL_WEIGHT", "0.08"},
        {"EDEN_NX2_TEMPORAL_KERNEL_MOTION", "2.0"},
        {"EDEN_NX2_ASYNC_COMPUTE", "1"},
        {"EDEN_NX2_ACQUIRE_OPTIMISTIC", "0"},
        {"EDEN_NX2_LIST_SPECULATE", "8"},
        {"EDEN_NX2_FRAMES_AHEAD", "0"},
        {"EDEN_NX2_YIELD_COALESCE", "8"},
        {"EDEN_NX2_YIELD_PAUSE_US", "0"},
        {"EDEN_NX2_CPU_LAYOUT", "pq"},
        {"EDEN_NX2_PQ_OTHERS_PLUS", "1"},
        {"EDEN_NX2_PQ_SIB", "23"},
        {"EDEN_NX2_READ_TRAPS", "0"},
        {"EDEN_NX2_COMPUTE_PRECACHE", "0"},
        {"EDEN_NX2_INDIRECT_DISPATCH", "2"},
        {"EDEN_NX2_INDIRECT_TASK", "1"},
        {"EDEN_NX2_OCCLUSION_VISIBLE", "1"},
        {"EDEN_NX2_FENCE_BATCH", "1"},
        {"EDEN_NX2_FENCE_WAIT", "host"},
        {"EDEN_NX2_SPLIT", "2"},
        {"EDEN_NX2_BACK_SPIN", "8192"},
        {"EDEN_NX2_GPL", "1"},
        {"EDEN_NX2_FAST_FIRST", "0"},
        {"EDEN_NX2_RENDER_THREAD", "0"},
        {"EDEN_NX2_UNSWIZZLE_SCALED", "1"},
        {"EDEN_NX2_OOT_SHADOW_SKIP", "0"},
        {"EDEN_NX2_VI_SKIP", "1"},
        {"EDEN_NX2_TC_PARK", "1"},
        {"EDEN_NX2_BANK_TRUST", "3"},
        {"EDEN_NX2_OOT_FAST", "8"},
        {"EDEN_NX2_OOT_NATIVE", "1"},
        {"EDEN_NX2_OOT_ZSTD", "1"},
        {"EDEN_NX2_SAMPLED_BINDINGS", "1"},
        {"EDEN_NX2_PREDICT_QMD", "1"},
        {"EDEN_NX2_PERF_OFF", "preflush_aging,acquire_skip_writer,acquire_back_wait,"
                              "storage_binding_cache,program_bindings"},
        {"EDEN_JIT_CODE_CACHE_MB", "1024"},
        {"EDEN_JIT_NATIVE_LSE", "0"},
        {"EDEN_JIT_REG_MOVES", "1"},
        {"EDEN_JIT_ZEXT_ALIAS", "1"},
        {"EDEN_JIT_NO_FRAME", "1"},
        {"EDEN_JIT_FAST_FORWARD_LINK", "1"},
        {"EDEN_JIT_NZCV_REUSE", "1"},
    };
    for (const auto& [name, value] : values) {
        entries.insert_or_assign(name, value);
    }
    const unsigned threads = (std::max)(std::thread::hardware_concurrency(), 4U);
    entries.insert_or_assign("EDEN_NX2_PIPELINE_WORKERS",
                             std::to_string((std::max)(threads * 3 / 8, 2U)));
    entries.insert_or_assign("EDEN_NX2_TRANSLATION_THREADS",
                             std::to_string((std::max)(threads / 4, 2U)));
}

static void LoadNx2Switches(const char* argv0) {
    // Later files overwrite earlier entries; the real environment is checked only at the end.
    std::map<std::string, std::string> entries;
    AddBuiltinSwitches(entries);
    if (const auto exe_dir = GetSwitchExeDirectory(argv0); !exe_dir.empty()) {
        ParseSwitchFile(exe_dir / "nx2_switches.txt", entries);
    }
    ParseSwitchFile(Nx2Switches::UserFilePath(), entries);
    for (const auto& [name, value] : entries) {
        if (std::getenv(name.c_str()) != nullptr) {
            continue;
        }
#ifdef _WIN32
        _putenv_s(name.c_str(), value.c_str());
#else
        setenv(name.c_str(), value.c_str(), 1);
#endif
    }
}

#ifdef _WIN32
/// The driver crashed on a set of shaders being compiled ahead: the set is left out from now on, and
/// the program starts again to compile the others.
static void ResumePrecompileAfterCrash() {
    namespace ShaderWarm = VideoCommon::ShaderWarm;
    const auto mode = ShaderWarm::CurrentPrecompile().mode.load();
    if (!ShaderWarm::NoteCrashedSet() || mode == ShaderWarm::PrecompileMode::None ||
        ShaderWarm::PrecompileGamePath().empty()) {
        return;
    }
    wchar_t count_text[16]{};
    GetEnvironmentVariableW(L"EDEN_NX2_PRECOMPILE_RESUMED", count_text, 16);
    const int count = _wtoi(count_text) + 1;
    constexpr int MaxRestarts = 40;
    if (count > MaxRestarts) {
        return;
    }
    SetEnvironmentVariableW(L"EDEN_NX2_PRECOMPILE_RESUMED", std::to_wstring(count).c_str());
    SetEnvironmentVariableW(L"EDEN_NX2_PRECOMPILE",
                            mode == ShaderWarm::PrecompileMode::All ? L"all" : L"heavy");
    wchar_t exe[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) {
        return;
    }
    std::wstring command =
        L"\"" + std::wstring{exe} + L"\" \"" + ShaderWarm::PrecompileGamePath() + L"\"";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (CreateProcessW(exe, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                       &process)) {
        TerminateProcess(GetCurrentProcess(), 1);
    }
}

/// user\log\crash.txt: the exception and the calls that led to it, as offsets in the program (or
/// module), appended for each crash.
static LONG WINAPI WriteCrashReport(EXCEPTION_POINTERS* info) {
    static std::atomic_bool written{};
    if (written.exchange(true)) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const auto path = Common::FS::GetEdenPath(Common::FS::EdenPath::LogDir) / "crash.txt";
    const HANDLE file = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    char line[400];
    const auto put = [&](int length) {
        DWORD count;
        WriteFile(file, line, static_cast<DWORD>(std::max(length, 0)), &count, nullptr);
    };
    const EXCEPTION_RECORD& record = *info->ExceptionRecord;
    PWSTR name = nullptr;
    GetThreadDescription(GetCurrentThread(), &name);
    SYSTEMTIME time;
    GetLocalTime(&time);
    put(std::snprintf(line, sizeof(line),
                      "%04d-%02d-%02d %02d:%02d:%02d exception %08lx, access %llu at %llx, thread %ls\r\n",
                      time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute, time.wSecond,
                      record.ExceptionCode,
                      record.NumberParameters > 1 ? record.ExceptionInformation[0] : 0ULL,
                      record.NumberParameters > 1 ? record.ExceptionInformation[1] : 0ULL,
                      name ? name : L"?"));
    CONTEXT context = *info->ContextRecord;
    for (int depth = 0; depth < 48 && context.Rip != 0; ++depth) {
        HMODULE module = nullptr;
        char module_name[MAX_PATH]{};
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(context.Rip), &module)) {
            GetModuleFileNameA(module, module_name, sizeof(module_name));
        }
        const char* const base = std::strrchr(module_name, '\\');
        put(std::snprintf(line, sizeof(line), "  %s+%llx\r\n", base ? base + 1 : "?",
                          context.Rip - reinterpret_cast<DWORD64>(module)));
        DWORD64 image = 0;
        const auto function = RtlLookupFunctionEntry(context.Rip, &image, nullptr);
        if (function == nullptr) {
            if (depth != 0 || IsBadReadPtr(reinterpret_cast<void*>(context.Rsp), 8)) {
                break;
            }
            context.Rip = *reinterpret_cast<DWORD64*>(context.Rsp);
            context.Rsp += 8;
            continue;
        }
        void* handler_data;
        DWORD64 frame;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, context.Rip, function, &context, &handler_data,
                         &frame, nullptr);
    }
    CloseHandle(file);
    ResumePrecompileAfterCrash();
    return EXCEPTION_CONTINUE_SEARCH;
}

/// Ends that raise no exception (abort, a check of the C library, a full stack) left no trace at
/// all: the log stops in the middle of a line. They get the same report. The code says which.
static void ReportHere(DWORD code) {
    EXCEPTION_RECORD record{};
    record.ExceptionCode = code;
    CONTEXT context{};
    RtlCaptureContext(&context);
    EXCEPTION_POINTERS info{&record, &context};
    WriteCrashReport(&info);
    Common::Log::Stop();
}

static void CatchSilentEnds() {
    std::signal(SIGABRT, [](int) { ReportHere(0xE0000001); });
    _set_invalid_parameter_handler(
        [](const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
            ReportHere(0xE0000002);
            std::_Exit(3);
        });
    _set_purecall_handler([] { ReportHere(0xE0000003); });
    AddVectoredExceptionHandler(0, [](EXCEPTION_POINTERS* info) -> LONG {
        const DWORD code = info->ExceptionRecord->ExceptionCode;
        if (code == EXCEPTION_STACK_OVERFLOW || code == 0xC0000374 || code == 0xC0000409) {
            static EXCEPTION_POINTERS* kept;
            kept = info;
            // (This thread has next to no stack left.)
            if (HANDLE thread = CreateThread(
                    nullptr, 0,
                    [](void*) -> DWORD {
                        WriteCrashReport(kept);
                        return 0;
                    },
                    nullptr, 0, nullptr)) {
                WaitForSingleObject(thread, 5000);
            }
        }
        return EXCEPTION_CONTINUE_SEARCH;
    });
}
#endif

int main(int argc, char* argv[]) {
#ifdef ENABLE_UPDATE_CHECKER
    // Before anything of the emulator starts: the builder only clones, builds and installs.
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--tester-build") == 0) {
            return RunTesterBuild(argc, argv);
        }
    }
#endif
    LoadNx2Switches(argv[0]);
    Common::Nx2Heap::Start();
#ifdef _WIN32
    SetUnhandledExceptionFilter(WriteCrashReport);
    CatchSilentEnds();
#endif
    Vulkan::Nvn::Debug::Reload();
    // Before StartupChecks: its Vulkan check is the first thing to load a GPU driver. The config
    // isn't loaded yet, so the setting is read from the file.
    Config::ReadGlobalSettingEarly("qt-config", Settings::values.private_driver_shader_cache);
    Config::ReadGlobalSettingEarly("qt-config", Settings::values.driver_shader_cache_size);
    Common::ConfigureDriverShaderCache(Settings::values.private_driver_shader_cache.GetValue(),
                                       Settings::values.driver_shader_cache_size.GetValue());
#if YUZU_ROOM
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

#ifdef ENABLE_UPDATE_CHECKER
    // After the helper-process checks above, so those are never handed off.
    if (const auto handled = TesterLauncher::Run(argc, argv)) {
        return *handled;
    }
#endif

    if (StartupChecks(argv[0], &has_broken_vulkan,
                      Settings::values.perform_vulkan_check.GetValue())) {
        return 0;
    }

#ifdef YUZU_CRASH_DUMPS
    Breakpad::InstallCrashHandler();
#endif

    // Init settings params
    QCoreApplication::setOrganizationName(QStringLiteral("eden"));
    QCoreApplication::setApplicationName(QStringLiteral("Eglantine"));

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
    QGuiApplication::setDesktopFileName(QStringLiteral("dev.eglantine.eglantine"));
#endif

    auto rounding_policy = GetHighDpiRoundingPolicy();
    QApplication::setHighDpiScaleFactorRoundingPolicy(rounding_policy);

#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    // Disables the "?" button on all dialogs. Disabled by default on Qt6.
    QCoreApplication::setAttribute(Qt::AA_DisableWindowContextHelpButton);
#endif

    // Enables the core to make the qt created contexts current on std::threads
    QCoreApplication::setAttribute(Qt::AA_DontCheckOpenGLContextThreadAffinity);

    QApplication app(argc, argv);
    QApplication::setStyle(QStringLiteral("Fusion"));
#ifdef Q_OS_LINUX
    ApplyDesktopInterfaceFont();
#endif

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

    MainWindow main_window{has_broken_vulkan};
    // After settings have been loaded by GMainWindow, apply the filter
    main_window.show();

    app.connect(&app, &QGuiApplication::applicationStateChanged, &main_window, &MainWindow::OnAppFocusStateChanged);
    const int result = app.exec();
#ifdef _WIN32
    ForkUpdater::RestartIfAsked();
#endif
    return result;
}
