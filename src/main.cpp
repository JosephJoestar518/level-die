// God Hand (USA, SLUS-21503) native port: the game layer's entry point (DRAFT, not compiled yet).
// Adapted from the Urban Reign port's src/main.cpp (forks/urban-reign-recomp @2fa53c4). Kept: the generic start-up
// (CPU check, crash reporter, settings file -> environment, disc check, runtime set-up, function hooks, HLE bindings,
// diagnostics). Removed: everything Urban Reign-specific (GODHAND_PORT_NOTES.md lists each part with its line numbers).
// Added: hidden (headless) runs, exit codes for scripted boots, and the
// SNR2 DLL load logger.

#include "runtime/ee_scheduler.h"
#include "runtime/ps2_async_vif.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_input_options.h"
#include "runtime/ps2_pnach.h"
#include "godhand/boss_rush.h"
#include "godhand/second_player.h"
#include "godhand/engine_capture.h"
#include "runtime/ps2_game_menu.h"
#include "godhand/cheats.h"
#include "runtime/ps2_save_state.h"
#include "ps2_runtime.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/gs/gs_threaded_backend.h"
#include "godhand/call_profile.h"
#include "godhand/button_prompts.h"
#include "godhand/call_trace.h"
#include "godhand/default_ini.h" // generated from leveldie.ini by src/CMakeLists.txt
#include "godhand/function_hooks.h"
#include "godhand/lua_mods.h"
#include "godhand/skin_voices.h"
#include "godhand/mod_menu.h"
#include "godhand/game_disc.h"
#include "godhand/hang_dump.h"
#include "godhand/hle_bindings.h"
#include "godhand/host_window.h"
#include "godhand/splash.h"
#include "godhand/log.h"
#include "godhand/movie_watchdog.h"
#include "godhand/thread_policy.h"

#if defined(PS2X_ENABLE_DEBUG_UI)
#include "ps2_debug_panel.h"
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <xmmintrin.h>
#include <pmmintrin.h>

#if defined(_WIN32)
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <intrin.h>
#include <io.h>
#include <fcntl.h>
#include <csignal>
#include <cwchar>

// Hybrid-graphics PCs: asks the NVIDIA driver to run the game on the discrete GPU. The Windows per-app GPU preference
// alone was not honoured for OpenGL when started from Explorer with the primary monitor on the Intel GPU.
extern "C" __declspec(dllexport) unsigned long NvOptimusEnablement = 1;
#endif

#if GODHAND_GAME_DLL
#include "godhand/game_library.h"
#endif

#if GODHAND_HAS_VU1_PROGRAMS
void registerGeneratedVu1Programs(); // generated/vu1/vu1_programs.cpp (VU1 microcode compiled ahead of time)
#endif

#if !defined(GODHAND_ARCH_NAME)
#define GODHAND_ARCH_NAME "SSE41"
#endif

namespace
{
    namespace fs = std::filesystem;

    // Exit codes, for scripted boots (build.py boot reads them).
    constexpr int kExitOk = 0;              // the runtime returned by itself (window closed, game thread ended)
    constexpr int kExitInitFailed = 1;      // runtime/ELF initialisation failed or a fatal exception
    constexpr int kExitNoDisc = 2;          // no disc image found
    constexpr int kExitBadDisc = 3;         // not the God Hand (USA) disc, or the boot ELF hash differs
    constexpr int kExitCpu = 4;             // the CPU lacks SSE4.1 (or AVX2 for an AVX2 build)
    constexpr int kExitMissingFunction = 5; // stopped on a call to a guest address with no recompiled function (policy Stop)
    constexpr int kExitCrash = 6;           // unhandled exception, std::terminate or abort (see the [crash] lines)

    const fs::file_time_type g_startFileTime = fs::file_time_type::clock::now();

    void setEnv(const std::string &variable, const std::string &value)
    {
#if defined(_WIN32)
        _putenv_s(variable.c_str(), value.c_str());
#else
        setenv(variable.c_str(), value.c_str(), 1);
#endif
    }

    void setDefaultEnv(const std::string &variable, const std::string &value)
    {
        if (value.empty() || std::getenv(variable.c_str()))
            return;
        setEnv(variable, value);
    }

    bool envFlag(const char *variable, bool fallback)
    {
        const char *value = std::getenv(variable);
        if (!value || !*value)
            return fallback;
        return *value != '0';
    }

#if defined(_WIN32)
    // The exe needs SSE4.1 (the PCSX2 minimum; the runtime uses SSE4.1 intrinsics), and AVX2 when built with
    // GODHAND_ARCH=AVX2. Checked before any runtime code runs, so an old CPU gets a message instead of an
    // illegal-instruction crash. The default build's own compiler output is SSE2 only. GENERIC (Urban main.cpp:73-98).
    bool checkCpu(bool dialog)
    {
        int regs[4] = {};
        __cpuid(regs, 0);
        const int maxLeaf = regs[0];
        __cpuid(regs, 1);
        const bool sse41 = (regs[2] & (1 << 19)) != 0;
        const bool osAvx = (regs[2] & (1 << 27)) != 0 && (regs[2] & (1 << 28)) != 0 && (_xgetbv(0) & 6u) == 6u;
        bool avx2 = false;
        if (maxLeaf >= 7)
        {
            __cpuidex(regs, 7, 0);
            avx2 = osAvx && (regs[1] & (1 << 5)) != 0;
        }
#if GODHAND_GAME_DLL
        const bool needAvx2 = true; // game.dll is built with it (tools/gamekit/build_game.py)
#else
        const bool needAvx2 = std::string_view(GODHAND_ARCH_NAME) == "AVX2";
#endif
        std::fprintf(stderr, "[cpu] SSE4.1 %s, AVX2 %s; build %s\n", sse41 ? "yes" : "NO", avx2 ? "yes" : "no", GODHAND_ARCH_NAME);
        const char *missing = !sse41 ? "SSE4.1" : (needAvx2 && !avx2 ? "AVX2" : nullptr);
        if (!missing)
            return true;
        std::fprintf(stderr, "[cpu] this processor does not support %s, which this build of Level Die needs\n", missing);
        if (dialog) // never a dialog in hidden runs: nothing may appear on screen
        {
            wchar_t text[160];
            std::swprintf(text, 160, L"This processor does not support %hs, which this build of Level Die needs.", missing);
            MessageBoxW(nullptr, text, L"Level Die", MB_OK | MB_ICONERROR);
        }
        return false;
    }

    void printStackTrace()
    {
        void *frames[48];
        const USHORT count = CaptureStackBackTrace(0, 48, frames, nullptr);
        HANDLE process = GetCurrentProcess();
        SymInitialize(process, nullptr, TRUE);
        alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256];
        auto *symbol = reinterpret_cast<SYMBOL_INFO *>(storage);
        for (USHORT i = 0; i < count; ++i)
        {
            std::memset(storage, 0, sizeof(storage));
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            const DWORD64 address = reinterpret_cast<DWORD64>(frames[i]);
            IMAGEHLP_LINE64 line{};
            line.SizeOfStruct = sizeof(line);
            DWORD lineDisplacement = 0;
            const bool haveSymbol = SymFromAddr(process, address, &displacement, symbol) != FALSE;
            const bool haveLine = SymGetLineFromAddr64(process, address, &lineDisplacement, &line) != FALSE;
            std::fprintf(stderr, "[crash]   #%u %s+0x%llx %s:%lu\n", static_cast<unsigned>(i), haveSymbol ? symbol->Name : "?",
                         static_cast<unsigned long long>(displacement), haveLine ? line.FileName : "", haveLine ? line.LineNumber : 0ul);
        }
        std::fflush(stderr);
    }

    void crashReport(EXCEPTION_POINTERS *info, const char *what); // the report file and minidump, below

    // GENERIC (Urban main.cpp:141-168).
    void installCrashReporter()
    {
        std::set_terminate([]()
                           {
                               std::fprintf(stderr, "[crash] std::terminate on thread %lu\n", GetCurrentThreadId());
                               if (const std::exception_ptr ep = std::current_exception())
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::fprintf(stderr, "[crash] exception: %s\n", e.what());
                                   }
                                   catch (...)
                                   {
                                       std::fprintf(stderr, "[crash] non-std exception\n");
                                   }
                               }
                               printStackTrace();
                               crashReport(nullptr, "std::terminate");
                               std::_Exit(kExitCrash); });
        std::signal(SIGABRT, [](int)
                    {
                        std::fprintf(stderr, "[crash] abort on thread %lu\n", GetCurrentThreadId());
                        printStackTrace();
                        crashReport(nullptr, "abort");
                        std::_Exit(kExitCrash); });
    }

    // Hidden runs: nothing may appear on screen, not even Windows Error Reporting's "stopped working" dialog, the
    // CRT abort() message box or a critical-error box. A native crash prints its code and address, a stack trace,
    // then exits with kExitCrash.
    LONG WINAPI hiddenRunExceptionFilter(EXCEPTION_POINTERS *info)
    {
        const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
        const void *address = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionAddress : nullptr;
        std::fprintf(stderr, "[crash] unhandled exception 0x%08lX at %p on thread %lu\n", static_cast<unsigned long>(code),
                     address, GetCurrentThreadId());
        if (code != EXCEPTION_STACK_OVERFLOW)
            printStackTrace();
        std::fflush(stdout);
        std::fflush(stderr);
        std::_Exit(kExitCrash);
    }

    void installHiddenRunErrorHandling()
    {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
        SetUnhandledExceptionFilter(hiddenRunExceptionFilter);
    }
#endif

    fs::path executableDirectory()
    {
#if defined(_WIN32)
        wchar_t buffer[MAX_PATH];
        const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
        if (length > 0 && length < MAX_PATH)
            return fs::path(buffer).parent_path();
#endif
        return fs::current_path();
    }

    // The EE FPU truncates and flushes denormals; PCSX2's default EE rounding mode is also Chop. GENERIC.
    void applyEeFloatingPointMode()
    {
        _MM_SET_ROUNDING_MODE(_MM_ROUND_TOWARD_ZERO);
        _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
        _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
    }

    // ---- leveldie.ini -> environment ---------------------------------------------------------------------------------
    // GENERIC idea of Urban main.cpp:435-556 (config.ini lines become environment variables; the environment wins),
    // without Urban's legacy-file conversion, mods list and template upgrade.

    std::string trimText(const std::string &text)
    {
        const size_t begin = text.find_first_not_of(" \t\r");
        const size_t end = text.find_last_not_of(" \t\r");
        return begin == std::string::npos ? std::string() : text.substr(begin, end - begin + 1);
    }

    std::string lowerText(std::string text)
    {
        for (char &c : text)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    }

    struct IniSetting
    {
        const char *section; // lower case
        const char *key;     // lower case
        const char *variable;
    };
    constexpr IniSetting kIniSettings[] = {
        {"game", "iso", "GODHAND_ISO"},
        {"run", "headless", "GODHAND_HEADLESS"},
        {"run", "splash", "GODHAND_SPLASH"},
        {"run", "loadingsplash", "GODHAND_LOADING_SPLASH"},
        {"run", "skiplogos", "GODHAND_SKIP_LOGOS"},
        {"run", "missingfunction", "GODHAND_MISSING_FUNCTION"},
        {"run", "dlllog", "GODHAND_DLL_LOG"},
        {"run", "logfile", "GODHAND_LOG_FILE"},
        {"video", "renderer", "PS2X_GS_RENDERER"},
        {"video", "internalresolution", "PS2X_GS_SCALE"},
        {"video", "startmaximized", "GODHAND_START_MAXIMIZED"},
        {"video", "startfullscreen", "GODHAND_START_FULLSCREEN"},
        {"video", "hudarea", "GODHAND_HUD_AREA"},
        {"video", "vsync", "PS2X_VSYNC"},
        {"nativerenderer", "framecap", "GODHAND_ENGINE_FRAME_CAP"},
        {"nativerenderer", "enabled", "GODHAND_NATIVE_RENDERER"},
        {"nativerenderer", "framerate", "GODHAND_ENGINE_FPS"},
        {"nativerenderer", "resolutionscale", "GODHAND_ENGINE_SCALE"},
        {"nativerenderer", "showframerate", "GODHAND_ENGINE_SHOW_FPS"},
        {"nativerenderer", "msaa", "GODHAND_ENGINE_MSAA"},
        {"nativerenderer", "fxaa", "GODHAND_ENGINE_FXAA"},
        {"nativerenderer", "sharpen", "GODHAND_ENGINE_SHARPEN"},
        {"nativerenderer", "deband", "GODHAND_ENGINE_DEBAND"},
        {"nativerenderer", "bloom", "GODHAND_ENGINE_BLOOM"},
        {"nativerenderer", "motionblur", "GODHAND_ENGINE_MOTION_BLUR"},
        {"nativerenderer", "shadows", "GODHAND_ENGINE_SHADOWS"},
        {"nativerenderer", "shadowsize", "GODHAND_ENGINE_SHADOW_SIZE"},
        {"nativerenderer", "hdr", "GODHAND_ENGINE_HDR"},
        {"nativerenderer", "exposure", "GODHAND_ENGINE_EXPOSURE"},
        {"nativerenderer", "ssao", "GODHAND_ENGINE_SSAO"},
        {"nativerenderer", "outline", "GODHAND_ENGINE_OUTLINE"},
        {"nativerenderer", "keepgamespeed", "GODHAND_ENGINE_GUARD"},
        {"nativerenderer", "vibrance", "GODHAND_ENGINE_VIBRANCE"},
        {"nativerenderer", "vignette", "GODHAND_ENGINE_VIGNETTE"},
        {"nativerenderer", "mipmaps", "GODHAND_ENGINE_MIPMAPS"},
        {"nativerenderer", "anisotropic", "GODHAND_ENGINE_ANISO"},
        {"nativerenderer", "textures", "GODHAND_ENGINE_TEXTURES"},
        {"nativerenderer", "texturefolder", "GODHAND_ENGINE_TEXTURE_DIR"},
    };

    // [NativeRenderer] Enabled=1 (GODHAND_NATIVE_RENDERER=1): what the native renderer needs to run. `overFile`: the
    // value replaces what leveldie.ini says for the original renderer (the game must make its own 60 updates, and the
    // hidden PS2 picture must not wait for the screen); otherwise it is only the default. A variable set in the real
    // environment always stays.
    struct NativeSwitch
    {
        const char *variable;
        const char *value;
        bool overFile;
    };
    constexpr NativeSwitch kNativeSwitches[] = {
        {"GODHAND_ENGINE_CAPTURE", "1", true}, {"GODHAND_ENGINE_VIEW", "1", true}, {"GODHAND_ENGINE_OVERLAY", "0", true},
        {"GODHAND_FPS", "60", true},           {"PS2X_PCSX2_VSYNC", "0", true},    {"GODHAND_ENGINE_FPS", "120", false},
    };

    // Variables holding a path: a relative value from leveldie.ini is made absolute against the exe folder (a value
    // from the real environment is left as it is), and the folder it needs is created.
    enum class PathUse
    {
        Read,       // nothing created
        File,       // its parent folder is created
        Directory,  // the folder itself is created
    };
    struct PathVariable
    {
        const char *variable;
        PathUse use;
    };
    constexpr PathVariable kPathVariables[] = {
        {"GODHAND_ISO", PathUse::Read},
        {"GODHAND_DLL_LOG", PathUse::File},
        {"GODHAND_LOG_FILE", PathUse::File},
        {"GODHAND_DUMP_RAM", PathUse::File},
        {"GODHAND_DUMP_VRAM", PathUse::File},
        {"GODHAND_QUICK_STATE", PathUse::File},
        {"GODHAND_CONTROLS_FILE", PathUse::File},
        {"GODHAND_MC_DIR", PathUse::Directory},
        {"PS2X_DUMP_RAM_ON_MISSING", PathUse::File},
        {"PS2X_BRANCH_TRACE_FILE", PathUse::File},
        {"PS2X_FRAME_TIMES", PathUse::File},
        {"PS2X_SCREENSHOT_DIR", PathUse::Directory},
        {"PS2X_GS_SHADER_CACHE_DIR", PathUse::Directory},
        // The HD pack's folder: relative to the program, so a copied or moved folder keeps its textures.
        {"PS2X_PCSX2_TEXTURE_DIR", PathUse::Read},
        {"GODHAND_ENGINE_TEXTURE_DIR", PathUse::Read},
    };

    std::string resolvePath(const fs::path &exeDir, const std::string &variable, const std::string &value)
    {
        for (const PathVariable &path : kPathVariables)
        {
            if (variable != path.variable)
                continue;
            fs::path resolved(value);
            if (resolved.is_relative())
                resolved = (exeDir / resolved).lexically_normal();
            std::error_code error;
            if (path.use == PathUse::File && resolved.has_parent_path())
                fs::create_directories(resolved.parent_path(), error);
            else if (path.use == PathUse::Directory)
                fs::create_directories(resolved, error);
            return resolved.string();
        }
        return value;
    }

    // PS2X_PAD1, PS2X_PAD1_CROSS, ...: the controller layout an older leveldie.ini carried (not PS2X_PAD_SCRIPT/_FIFO).
    bool padLayoutVariable(const std::string &variable)
    {
        return variable.size() >= 9u && variable.rfind("PS2X_PAD", 0) == 0 && variable[8] >= '1' && variable[8] <= '8' &&
               (variable.size() == 9u || variable[9] == '_');
    }

    // Reads leveldie.ini (written from the built-in default when missing). Returns the lines to log once the log is set
    // up ("ini: X=..." / "env: X=... (wins over leveldie.ini)"). PS2X_PAD<n>* lines are not exported: they go to
    // `padLayout`, which only seeds the controls file (controls.ini) when that does not exist yet.
    std::vector<std::string> loadSettings(const fs::path &iniPath, const fs::path &exeDir,
                                          std::vector<std::pair<std::string, std::string>> &padLayout)
    {
        std::vector<std::string> notes;
        if (!fs::exists(iniPath))
        {
            std::ofstream(iniPath, std::ios::binary) << godhand::kDefaultIni;
            notes.push_back("wrote the default " + iniPath.string());
        }
        std::ifstream file(iniPath);
        if (!file)
        {
            notes.push_back("cannot read " + iniPath.string() + "; using the environment only");
            return notes;
        }
        std::string section;
        std::string line;
        std::set<std::string> fromFile; // the variables this file set (the real environment had none)
        while (std::getline(file, line))
        {
            line = trimText(line);
            if (line.empty() || line[0] == '#' || line[0] == ';')
                continue;
            if (line.front() == '[' && line.back() == ']')
            {
                section = lowerText(trimText(line.substr(1, line.size() - 2)));
                continue;
            }
            const size_t equals = line.find('=');
            if (equals == std::string::npos)
                continue;
            const std::string key = trimText(line.substr(0, equals));
            const std::string value = trimText(line.substr(equals + 1));
            std::string variable;
            for (const IniSetting &setting : kIniSettings)
                if (section == setting.section && lowerText(key) == setting.key)
                    variable = setting.variable;
            if (variable.empty() && (key.rfind("PS2X_", 0) == 0 || key.rfind("GODHAND_", 0) == 0))
                variable = key;
            if (variable.empty() && (section == "mods" || section == "launcher" || (section == "nativerenderer" && lowerText(key) == "preset")))
                continue; // the launcher's and the Mods tab's own keys (Order, one per mod, its options)
            if (variable.empty())
            {
                notes.push_back("unknown setting [" + section + "] " + key + " (ignored)");
                continue;
            }
            if (value.empty())
                continue;
            if (padLayoutVariable(variable))
            {
                padLayout.emplace_back(variable, value);
                continue;
            }
            if (const char *current = std::getenv(variable.c_str()))
            {
                notes.push_back("env: " + variable + "=" + current + " (wins over leveldie.ini " + value + ")");
                continue;
            }
            const std::string resolved = resolvePath(exeDir, variable, value);
            setEnv(variable, resolved);
            fromFile.insert(variable);
            notes.push_back("ini: " + variable + "=" + resolved);
        }
        if (const char *native = std::getenv("GODHAND_NATIVE_RENDERER"); native && *native == '1')
            for (const NativeSwitch &s : kNativeSwitches)
                if ((s.overFile && fromFile.count(s.variable) != 0u) || !std::getenv(s.variable))
                {
                    setEnv(s.variable, s.value);
                    notes.push_back(std::string("native renderer: ") + s.variable + "=" + s.value);
                }
        return notes;
    }

    // GODHAND_LOG_FILE=<file>: stdout and stderr appended to that file (one handle, so the lines stay in order).
    void redirectOutput()
    {
#if defined(_WIN32)
        const char *path = std::getenv("GODHAND_LOG_FILE");
        if (!path || !*path)
            return;
        if (!std::freopen(path, "a", stdout))
            return;
        _dup2(_fileno(stdout), _fileno(stderr));
        std::setvbuf(stderr, nullptr, _IONBF, 0);
        const std::time_t now = std::time(nullptr);
        char stamp[64] = {};
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
        std::fprintf(stdout, "\n===== Level Die.exe run %s (pid %lu) =====\n", stamp, static_cast<unsigned long>(GetCurrentProcessId()));
        std::fflush(stdout);
#endif
    }

    std::atomic<PS2Runtime *> g_capRuntime{nullptr};

#if defined(_WIN32)
    // ---- run log and crash reports (the flawless port's crash reporter) ---------------------------------------------
    // GODHAND_CRASH_REPORT (default 1). When nothing else keeps the output (no LogFile, and not sent to a file or pipe by
    // a script or the launcher), every line also goes to logs/last_run.log, the run before kept as previous_run.log; the
    // console still shows it. A crash writes logs/crash_<time>.txt (what, where, the stack, the room, the log's last
    // lines) and crash_<time>.dmp, prints where, and outside hidden runs says so in a message box.
    fs::path g_logsDir;
    fs::path g_runLog; // the file the log goes to, whichever way, for the report's last lines
    bool g_crashHeadless = false;

    void startRunLog(const fs::path &exeDir)
    {
        g_logsDir = exeDir / "logs";
        if (const char *file = std::getenv("GODHAND_LOG_FILE"); file && *file)
        {
            g_runLog = file;
            return;
        }
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        const DWORD type = err && err != INVALID_HANDLE_VALUE ? GetFileType(err) : FILE_TYPE_UNKNOWN;
        if (type == FILE_TYPE_DISK || type == FILE_TYPE_PIPE || !envFlag("GODHAND_CRASH_REPORT", true))
            return;
        std::error_code ec;
        fs::create_directories(g_logsDir, ec);
        const fs::path log = g_logsDir / "last_run.log";
        fs::rename(log, g_logsDir / "previous_run.log", ec);
        FILE *file = _wfopen(log.c_str(), L"wb");
        HANDLE readEnd = nullptr, writeEnd = nullptr;
        if (!file || !CreatePipe(&readEnd, &writeEnd, nullptr, 0))
        {
            if (file)
                std::fclose(file);
            return;
        }
        HANDLE console = nullptr; // a copy: the dup2 below closes the CRT's own
        if (type == FILE_TYPE_CHAR)
            DuplicateHandle(GetCurrentProcess(), err, GetCurrentProcess(), &console, 0, FALSE, DUPLICATE_SAME_ACCESS);
        const int fd = _open_osfhandle(reinterpret_cast<intptr_t>(writeEnd), _O_WRONLY | _O_BINARY);
        if (fd < 0)
            return;
        std::fflush(stdout);
        std::fflush(stderr);
        // A windowed program (no console, GODHAND_CONSOLE=OFF) starts with stdout and stderr not open: given a stream
        // first, so the pipe can take their place.
        if (_fileno(stdout) < 0)
            (void)std::freopen("NUL", "w", stdout);
        if (_fileno(stderr) < 0)
            (void)std::freopen("NUL", "w", stderr);
        _dup2(fd, _fileno(stdout));
        _dup2(fd, _fileno(stderr));
        std::setvbuf(stdout, nullptr, _IONBF, 0); // a crash loses nothing waiting in a buffer
        std::setvbuf(stderr, nullptr, _IONBF, 0);
        g_runLog = log;
        std::thread([readEnd, file, console] {
            char buffer[4096];
            DWORD read = 0, written = 0;
            while (ReadFile(readEnd, buffer, sizeof(buffer), &read, nullptr) && read != 0)
            {
                std::fwrite(buffer, 1, read, file);
                std::fflush(file);
                if (console)
                    WriteFile(console, buffer, read, &written, nullptr);
            }
        }).detach();
    }

    const char *exceptionName(DWORD code)
    {
        switch (code)
        {
        case EXCEPTION_ACCESS_VIOLATION: return "access violation";
        case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
        case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
        case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
        case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
        case 0xC0000409u: return "stack buffer overrun / fail fast";
        default: return "exception";
        }
    }

    std::string whereIs(HANDLE process, DWORD64 address)
    {
        alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256] = {};
        auto *symbol = reinterpret_cast<SYMBOL_INFO *>(storage);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;
        DWORD64 displacement = 0;
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD lineDisplacement = 0;
        char module[MAX_PATH] = "?";
        HMODULE handle = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(address), &handle))
            GetModuleFileNameA(handle, module, MAX_PATH);
        const bool haveSymbol = SymFromAddr(process, address, &displacement, symbol) != FALSE;
        const bool haveLine = SymGetLineFromAddr64(process, address, &lineDisplacement, &line) != FALSE;
        char text[1024];
        std::snprintf(text, sizeof(text), "%s+0x%llx  %s+0x%llx  %s:%lu", fs::path(module).filename().string().c_str(),
                      static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(handle)), haveSymbol ? symbol->Name : "?",
                      static_cast<unsigned long long>(displacement), haveLine ? line.FileName : "", haveLine ? line.LineNumber : 0ul);
        return text;
    }

    // Runs on its own thread (the crashed one may have no stack left). info: null for abort and std::terminate.
    void writeCrashReport(EXCEPTION_POINTERS *info, DWORD threadId, const char *what)
    {
        Sleep(200); // the log thread writes out what is still in the pipe
        std::error_code ec;
        fs::create_directories(g_logsDir, ec);
        const std::time_t now = std::time(nullptr);
        char stamp[32] = {};
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", std::localtime(&now));
        const fs::path report = g_logsDir / (std::string("crash_") + stamp + ".txt");
        const fs::path dump = g_logsDir / (std::string("crash_") + stamp + ".dmp");
        HANDLE process = GetCurrentProcess();
        SymInitialize(process, nullptr, TRUE);
        if (FILE *out = _wfopen(report.c_str(), L"w"))
        {
            std::fprintf(out, "Level Die crash report, %s\n%s on thread %lu\n", stamp, what, static_cast<unsigned long>(threadId));
            if (info && info->ExceptionRecord)
            {
                const DWORD64 at = reinterpret_cast<DWORD64>(info->ExceptionRecord->ExceptionAddress);
                std::fprintf(out, "exception 0x%08lX (%s) at %s\n", static_cast<unsigned long>(info->ExceptionRecord->ExceptionCode),
                             exceptionName(info->ExceptionRecord->ExceptionCode), whereIs(process, at).c_str());
                if (info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && info->ExceptionRecord->NumberParameters >= 2)
                    std::fprintf(out, "  %s address 0x%llx\n", info->ExceptionRecord->ExceptionInformation[0] == 1 ? "writing" : "reading",
                                 static_cast<unsigned long long>(info->ExceptionRecord->ExceptionInformation[1]));
                CONTEXT context = *info->ContextRecord;
                STACKFRAME64 frame{};
                frame.AddrPC.Offset = context.Rip;
                frame.AddrStack.Offset = context.Rsp;
                frame.AddrFrame.Offset = context.Rbp;
                frame.AddrPC.Mode = frame.AddrStack.Mode = frame.AddrFrame.Mode = AddrModeFlat;
                HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, threadId);
                std::fprintf(out, "\nstack:\n");
                for (int i = 0; i < 48 && thread &&
                                StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &context, nullptr, SymFunctionTableAccess64,
                                            SymGetModuleBase64, nullptr) && frame.AddrPC.Offset != 0;
                     ++i)
                    std::fprintf(out, "  #%d %s\n", i, whereIs(process, frame.AddrPC.Offset).c_str());
                if (thread)
                    CloseHandle(thread);
            }
            if (PS2Runtime *runtime = g_capRuntime.load())
                std::fprintf(out, "\ngame: room 0x%x\n", *reinterpret_cast<const uint32_t *>(runtime->memory().getRDRAM() + 0x747A50u));
            // what led up to it: the log's last lines
            std::fprintf(out, "\nlast log lines (%s):\n", g_runLog.empty() ? "no log file" : g_runLog.string().c_str());
            if (!g_runLog.empty())
                if (std::ifstream log(g_runLog, std::ios::binary); log)
                {
                    log.seekg(0, std::ios::end);
                    const std::streamoff size = log.tellg(), from = std::max<std::streamoff>(0, size - 48 * 1024);
                    log.seekg(from);
                    std::string tail((std::istreambuf_iterator<char>(log)), std::istreambuf_iterator<char>());
                    size_t start = tail.size(), lines = 0;
                    while (start > 0 && lines < 200)
                        if (tail[--start] == '\n')
                            ++lines;
                    std::fwrite(tail.data() + start, 1, tail.size() - start, out);
                }
            std::fclose(out);
        }
        HANDLE file = CreateFileW(dump.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE)
        {
            MINIDUMP_EXCEPTION_INFORMATION exception{threadId, info, FALSE};
            MiniDumpWriteDump(process, GetCurrentProcessId(), file,
                              static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithIndirectlyReferencedMemory),
                              info ? &exception : nullptr, nullptr, nullptr);
            CloseHandle(file);
        }
        std::fprintf(stderr, "[crash] report: %s (and %s)\n", report.string().c_str(), dump.filename().string().c_str());
        if (!g_crashHeadless)
        {
            const std::wstring text = L"Level Die crashed. What happened was saved to\n" + report.wstring() +
                                      L"\n\nThe log before it is in that file too.";
            MessageBoxW(nullptr, text.c_str(), L"Level Die", MB_OK | MB_ICONERROR | MB_TOPMOST);
        }
    }

    void crashReport(EXCEPTION_POINTERS *info, const char *what)
    {
        static std::atomic<bool> once{false};
        if (once.exchange(true) || !envFlag("GODHAND_CRASH_REPORT", true))
            return;
        const DWORD threadId = GetCurrentThreadId();
        std::thread(writeCrashReport, info, threadId, what).join();
    }

    LONG WINAPI crashReportFilter(EXCEPTION_POINTERS *info)
    {
        const DWORD code = info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionCode : 0;
        std::fprintf(stderr, "[crash] unhandled exception 0x%08lX at %p on thread %lu\n", static_cast<unsigned long>(code),
                     info && info->ExceptionRecord ? info->ExceptionRecord->ExceptionAddress : nullptr, GetCurrentThreadId());
        crashReport(info, "unhandled exception");
        // Not _Exit: the DLLs' detach code then tears down a GS that is still open and faults again (the exit code became
        // 0xC0000005). After a crash nothing is left to close cleanly.
        TerminateProcess(GetCurrentProcess(), kExitCrash);
        return EXCEPTION_EXECUTE_HANDLER;
    }
#endif

    // Everything is written by now. Unloading pcsx2gs.dll with its GS still open faulted on every close
    // (GSTextureCache::SourceMap::RemoveAll from the DLL's static destructors), so the process used to be ended here.
    // Now the GS is closed first and the process exits normally (the flawless port's item 11). GODHAND_CLEAN_EXIT=0 ends
    // it the old way.
    [[noreturn]] void endProcess(int code)
    {
        std::fflush(stdout);
        std::fflush(stderr);
        if (const char *clean = std::getenv("GODHAND_CLEAN_EXIT"); !(clean && *clean == '0'))
        {
            GSPcsx2Backend::Shutdown();
            std::exit(code);
        }
#ifdef _WIN32
        TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
        std::_Exit(code);
    }

    PS2Runtime::MissingFunctionPolicy missingFunctionPolicy()
    {
        const char *value = std::getenv("GODHAND_MISSING_FUNCTION");
        const std::string policy = value ? lowerText(value) : std::string("stop");
        if (policy == "continue")
            return PS2Runtime::MissingFunctionPolicy::ContinueToTarget;
        if (policy == "break")
            return PS2Runtime::MissingFunctionPolicy::BreakOnce;
        if (policy == "skip")
            return PS2Runtime::MissingFunctionPolicy::SkipCallDebug;
        return PS2Runtime::MissingFunctionPolicy::Stop;
    }

    // The runtime writes PS2X_DUMP_RAM_ON_MISSING on the first missing call whatever the policy, so a fresh dump means
    // "stopped" only under Stop.
    bool stoppedOnMissingFunction()
    {
        if (missingFunctionPolicy() != PS2Runtime::MissingFunctionPolicy::Stop)
            return false;
        const char *dump = std::getenv("PS2X_DUMP_RAM_ON_MISSING");
        if (!dump || !*dump)
            return false;
        std::error_code error;
        const fs::file_time_type written = fs::last_write_time(dump, error);
        return !error && written >= g_startFileTime;
    }

    void printUsage()
    {
        std::cout << "usage: leveldie [--iso <path-to-" << godhand::kSerial << ".iso>] [--headless|--window]\n"
                  << "               [--write-settings]\n"
                  << "settings: leveldie.ini next to Level Die.exe (environment variables of the same name win)\n"
                  << "exit codes: 0 ok, 1 init failed, 2 no disc, 3 wrong disc, 4 CPU, 5 missing function (stop), 6 crash\n";
    }
}

namespace
{
    // Writes one [Game] Iso= line, keeping the rest of the file as it is.
    bool rememberIso(const fs::path &ini, const std::string &iso)
    {
        std::ifstream in(ini, std::ios::binary);
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);)
            lines.push_back(line);
        in.close();
        const auto bare = [](std::string line) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.pop_back();
            return lowerText(line);
        };
        size_t section = lines.size(), key = lines.size();
        bool inside = false;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const std::string line = bare(lines[i]);
            if (!line.empty() && line[0] == '[')
            {
                inside = line == "[game]";
                if (inside)
                    section = i;
            }
            else if (inside && line.rfind("iso=", 0) == 0)
                key = i;
        }
        const std::string ending = !lines.empty() && !lines[0].empty() && lines[0].back() == '\r' ? "\r" : "";
        if (key < lines.size())
            lines[key] = "Iso=" + iso + ending;
        else if (section < lines.size())
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(section) + 1, "Iso=" + iso + ending);
        else
        {
            lines.push_back("[Game]" + ending);
            lines.push_back("Iso=" + iso + ending);
        }
        std::ofstream out(ini, std::ios::binary | std::ios::trunc);
        for (const std::string &line : lines)
            out << line << '\n';
        return static_cast<bool>(out);
    }

#if defined(_WIN32)
    // Asks for the player's own disc image. `problem` says why it asks. Empty path: the player closed it.
    fs::path askForDisc(const std::wstring &problem)
    {
        const std::wstring text = problem + L"\n\nLevel Die comes without any game files. It needs the disc image (.iso) of your own copy: "
                                            L"the USA version, serial SLUS-21503.\n\nChoose the file now?";
        if (MessageBoxW(nullptr, text.c_str(), L"Level Die", MB_OKCANCEL | MB_ICONINFORMATION | MB_SETFOREGROUND) != IDOK)
            return {};
        wchar_t file[4096] = L"";
        OPENFILENAMEW ask{};
        ask.lStructSize = sizeof(ask);
        ask.lpstrFilter = L"PS2 disc image (*.iso)\0*.iso\0All files\0*.*\0";
        ask.lpstrFile = file;
        ask.nMaxFile = static_cast<DWORD>(std::size(file));
        ask.lpstrTitle = L"Choose your own disc image (SLUS-21503)";
        ask.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR | OFN_EXPLORER;
        return GetOpenFileNameW(&ask) ? fs::path(file) : fs::path();
    }
#endif
}

int main(int argc, char *argv[])
{
    const fs::path exeDir = executableDirectory();

    // Command line first: it wins over the environment, which wins over leveldie.ini.
    fs::path iso;
    bool writeSettingsOnly = false;
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if ((arg == "--iso" || arg == "-iso") && i + 1 < argc)
            iso = argv[++i];
        else if (arg == "--headless")
            setEnv("GODHAND_HEADLESS", "1");
        else if (arg == "--window")
            setEnv("GODHAND_HEADLESS", "0");
        else if (arg == "--write-settings")
            writeSettingsOnly = true;
        else if (arg == "--help" || arg == "-h")
        {
            printUsage();
            return kExitOk;
        }
        else if (iso.empty() && arg.rfind("-", 0) != 0)
            iso = arg;
    }

    // The self-test rewrites the controls file several times: only with a file named in the real environment.
    const bool controlsFileFromEnvironment = std::getenv("GODHAND_CONTROLS_FILE") && *std::getenv("GODHAND_CONTROLS_FILE");
    std::vector<std::pair<std::string, std::string>> padLayout;
    // The settings file's old name: taken over once, so an update keeps the player's settings.
    {
        std::error_code copyError;
        if (!fs::exists(exeDir / "leveldie.ini", copyError) && fs::exists(exeDir / "godhand.ini", copyError))
            fs::copy_file(exeDir / "godhand.ini", exeDir / "leveldie.ini", copyError);
    }
    const std::vector<std::string> settingNotes = loadSettings(exeDir / "leveldie.ini", exeDir, padLayout);
    if (writeSettingsOnly)
        return kExitOk;
    redirectOutput();
    const bool headless = envFlag("GODHAND_HEADLESS", false);
    if (!headless && envFlag("GODHAND_SPLASH", true))
        godhand::showSplash(exeDir / "splash.png");

#if defined(_WIN32)
    startRunLog(exeDir);
    g_crashHeadless = headless;
    if (headless)
        installHiddenRunErrorHandling();
    if (!checkCpu(!headless))
        return kExitCpu;
    installCrashReporter();
    if (envFlag("GODHAND_CRASH_REPORT", true))
        SetUnhandledExceptionFilter(crashReportFilter);
    // GODHAND_TEST_CRASH=<seconds> (test only): an access violation on a thread of its own after that long.
    if (const char *crash = std::getenv("GODHAND_TEST_CRASH"); crash && std::atoi(crash) > 0)
        std::thread([seconds = std::atoi(crash)] {
            std::this_thread::sleep_for(std::chrono::seconds(seconds));
            std::fprintf(stderr, "[crash] GODHAND_TEST_CRASH: crashing now on purpose\n");
            *static_cast<volatile int *>(nullptr) = 1;
        }).detach();
#endif
    godhand::log::configureFromEnvironment();
    for (const std::string &note : settingNotes)
        GH_INFO(Boot, "settings: " << note);
    if (!padLayout.empty())
        GH_INFO(Boot, "settings: " << padLayout.size() << " PS2X_PAD<n> line(s) in leveldie.ini are not used: the layout lives in the "
                                   "controls file (they only seed it when it is missing)");
    // Two players run at 60 FPS: above 60 the second Gene and online play are turned off (second_player.cpp), which left a
    // 120 FPS setup playing alone without a word. The owner, 2026-11-18: "if needed we can cap the game to 60fps for
    // multiplayer so it runs well". Only this run changes; leveldie.ini keeps its rate for one player.
    // GODHAND_MULTIPLAYER_60=0 keeps the set rate (and so plays alone above 60).
    {
        const char *fps = std::getenv("GODHAND_FPS");
        const char *coop = std::getenv("GODHAND_COOP");
        const char *net = std::getenv("GODHAND_NET");
        const bool twoPlayers = (coop && std::strcmp(coop, "1") == 0) || (net && (std::strcmp(net, "host") == 0 || std::strcmp(net, "join") == 0));
        if (twoPlayers && fps && std::atoi(fps) > 60 && envFlag("GODHAND_MULTIPLAYER_60", true))
        {
            GH_INFO(Boot, "settings: two players: " << fps << " FPS becomes 60 for this run (GODHAND_MULTIPLAYER_60=0 keeps it)");
            setEnv("GODHAND_FPS", "60");
        }
    }
    // GODHAND_CONTROLS_FILE: the bindings file the F1 Controls screen edits (default controls.ini next to the exe).
    {
        const char *controls = std::getenv("GODHAND_CONTROLS_FILE");
        const fs::path controlsPath = controls && *controls ? fs::path(controls) : exeDir / "controls.ini";
        std::error_code sameError;
        const fs::path playerControls = exeDir / "controls.ini";
        const bool playerFile = fs::exists(controlsPath, sameError) && fs::exists(playerControls, sameError) &&
                                fs::equivalent(controlsPath, playerControls, sameError);
        if (envFlag("GODHAND_CONTROLS_SELFTEST", false) && (!controlsFileFromEnvironment || playerFile))
        {
            GH_WARN(Boot, "GODHAND_CONTROLS_SELFTEST ignored: it needs GODHAND_CONTROLS_FILE=<scratch file> in the environment"
                          " (not the player's controls.ini)");
            setEnv("GODHAND_CONTROLS_SELFTEST", "0");
        }
        GH_INFO(Boot, "controls file: " << controlsPath.string());
        ps2_host_input::setControlsFile(controlsPath.string(), padLayout);
    }
    godhand::hangdump::startFromEnvironment();
    godhand::threadpolicy::startFromEnvironment(); // PS2X_THREAD_POLICY (leveldie.ini: off)

    if (iso.empty())
    {
        if (const char *env = std::getenv("GODHAND_ISO"); env && *env)
            iso = env;
    }
    if (iso.empty())
    {
        iso = godhand::findDiscImage({exeDir / "game", exeDir.parent_path() / "game", exeDir.parent_path().parent_path() / "game",
                                      exeDir.parent_path().parent_path().parent_path() / "game", fs::current_path() / "game",
                                      fs::current_path()});
    }
    const fs::path cacheDir = exeDir / "game_data";
    godhand::DiscCheckResult disc;
#if defined(_WIN32)
    // No image, one that has moved, or a wrong one: a window run asks for it, checks it and remembers it. A hidden run
    // (tests) and GODHAND_ASK_DISC=0 only report it, as before.
    if (!headless && envFlag("GODHAND_ASK_DISC", true))
    {
        bool asked = false;
        for (;;)
        {
            std::error_code missing;
            std::wstring problem;
            if (iso.empty())
                problem = L"No disc image has been chosen yet.";
            else if (!fs::exists(iso, missing))
                problem = L"The disc image is no longer at\n" + iso.wstring();
            else if (disc = godhand::verifyDiscAndPrepare(iso, cacheDir); disc.ok)
                break;
            else
            {
                GH_WARN(Boot, "disc image refused: " << disc.error);
                problem = L"This file is not the right disc:\n" + iso.wstring() + L"\n\n" + std::wstring(disc.error.begin(), disc.error.end());
            }
            godhand::waitForSplash(); // it is on top of every window
            iso = askForDisc(problem);
            if (iso.empty())
                return kExitNoDisc;
            asked = true;
        }
        if (asked)
        {
            try
            {
                if (!rememberIso(exeDir / "leveldie.ini", fs::absolute(iso).string()))
                    GH_WARN(Boot, "could not save the disc image's place in leveldie.ini; it will be asked for again");
            }
            catch (const std::exception &)
            {
                GH_WARN(Boot, "the disc image's path has characters leveldie.ini cannot hold; it will be asked for again");
            }
        }
    }
#endif
    if (iso.empty())
    {
        GH_ERROR(Boot, "no disc image found. Pass --iso <path> (or [Game] Iso=) to your own " << godhand::kGameTitle << " ("
                                                                                               << godhand::kSerial << ") disc image.");
        printUsage();
        return kExitNoDisc;
    }

    GH_INFO(Boot, "disc image: " << iso.u8string().size() << " characters, " << iso.filename().string());
    if (!disc.ok)
        disc = godhand::verifyDiscAndPrepare(iso, cacheDir);
    if (!disc.ok)
    {
        GH_ERROR(Boot, disc.error);
        return kExitBadDisc;
    }

    PS2Runtime::IoPaths paths;
    paths.elfPath = disc.bootElfPath;
    paths.elfDirectory = cacheDir;
    paths.hostRoot = cacheDir;
    paths.cdRoot = cacheDir;
    paths.mcRoot = exeDir / "memcards" / "mc0";
    // GODHAND_MC_DIR=<folder>: memory cards from another folder (test drivers use a copy).
    if (const char *mcDir = std::getenv("GODHAND_MC_DIR"); mcDir && *mcDir)
        paths.mcRoot = fs::path(mcDir) / "mc0";
    // Online, the second PC plays with the host's save in memory. It runs from a fresh copy of its cards, so that a save made there cannot
    // overwrite its own game.
    else if (const char *net = std::getenv("GODHAND_NET"); net && std::string_view(net) == "join")
    {
        std::error_code copyError;
        fs::copy(exeDir / "memcards", exeDir / "memcards_online", fs::copy_options::recursive | fs::copy_options::overwrite_existing, copyError);
        if (copyError)
            std::fprintf(stderr, "[net] could not copy the memory cards for the second PC: %s\n", copyError.message().c_str());
        paths.mcRoot = exeDir / "memcards_online" / "mc0";
    }
    setDefaultEnv("PS2X_GS_SHADER_CACHE_DIR", (cacheDir / "gs_shaders").string());
    paths.cdImage = fs::absolute(iso);
    // Disc image prefetch (2026-10-18): the game's disc reads are synchronous here (sceCdRead on the EE thread), so a
    // read that misses the OS file cache stalls the game; one took 1.2 s in stage 3. Reading the whole image once in
    // the background, at the lowest thread priority, puts it in the OS cache. GODHAND_ISO_PREFETCH=0 turns it off.
    if (!headless && envFlag("GODHAND_ISO_PREFETCH", true))
    {
        std::thread([image = paths.cdImage]
        {
#if defined(_WIN32)
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
            const auto started = std::chrono::steady_clock::now();
            std::ifstream file(image, std::ios::binary);
            std::vector<char> chunk(8u << 20u);
            uint64_t total = 0;
            while (file)
            {
                file.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                total += static_cast<uint64_t>(file.gcount());
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
            GH_INFO(Boot, "disc image prefetched into the OS file cache: " << (total >> 20) << " MB in " << ms << " ms");
        }).detach();
    }
    std::error_code error;
    fs::create_directories(paths.mcRoot, error);
    // GODHAND_QUICK_STATE=<file>: the F5/F9 save-state slot (default states/quick.state).
    const char *quickState = std::getenv("GODHAND_QUICK_STATE");
    ps2x::savestate::setQuickSlotPath(quickState && *quickState ? fs::path(quickState) : exeDir / "states" / "quick.state");

    // Runtime defaults both the SotC and the Urban Reign ports ship with (each still overridable: PS2X_GS_THREAD,
    // PS2X_GS_GPU, PS2X_GS_ASYNC_PRESENT, PS2X_EE_HOST_PACING, PS2X_MTVU). Urban's game-tuned values (EE loop cycles,
    // MTVU on, direct present, async readback, MCSERV switch) are left at the runtime's defaults.
    // PS2X_SIO2_RECV1=2: with the runtime default (0, sticky) one unanswered command in PADMAN's multi-port transfer
    // reports the whole transfer as no response, so God Hand's libpad never leaves DISCONN (padArea+0x70 = 0) and no
    // button reaches the game. Same PADMAN quirk Urban found. Hidden runs 2026-10-17 06:30-06:47: pad 0 mode 0x79,
    // padArea+0x70 = 6 (STABLE), title menus and gameplay take input. Still overridable.
    setDefaultEnv("PS2X_SIO2_RECV1", "2");
    // Audio time-stretch off by default (2026-10-17): during a slowdown the WSOLA stretch repeats 5-20 ms slices, which the
    // user heard as sounds "playing twice". With VU1 AOT + GPU GS the game holds 60 fps, so a rare stall now gives a short
    // dropout instead. PS2X_AUDIO_STRETCH=1 turns it back on.
    setDefaultEnv("PS2X_AUDIO_STRETCH", "0");
    GSThreadedBackend::SetEnabledByDefault(true);
    GSThreadedBackend::SetGpuByDefault(true);
    GSGpuBackend::SetAsyncPresentDefault(true);
    ps2x::asyncvif::setHostPacingDefault(true); // only matters with PS2X_MTVU=1 (MTVU itself stays off by default)
    EeScheduler::setHostPacingDefault(true);

    // Hidden runs: no visible window, no sound, no monitor-driven vsync, no dialogs.
    if (headless)
    {
        const godhand::hostwindow::HeadlessMethod method = godhand::hostwindow::requestHeadless();
        setDefaultEnv("PS2X_AUDIO_MUTE", "1"); // the audio device still opens without the runtime's setHeadless
        setDefaultEnv("PS2X_VSYNC", "0");      // the software 60 Hz limiter instead of a hidden window's swap interval
        GH_INFO(Boot, "headless: " << godhand::hostwindow::methodName(method) << "; PS2X_AUDIO_MUTE=" << std::getenv("PS2X_AUDIO_MUTE")
                                    << " PS2X_VSYNC=" << std::getenv("PS2X_VSYNC"));
    }

    try
    {
        // Never destroyed: the process ends with std::_Exit while it is alive, so other threads can always use it.
        PS2Runtime &runtime = *new PS2Runtime();
        g_capRuntime.store(&runtime);
#if defined(PS2X_ENABLE_DEBUG_UI)
        // ImGui runtime debugger from PS2Recomp: F12 toggles it (F1 = Controls screen); GODHAND_DEBUG_UI=1 opens it at start-up.
        static PS2DebugPanel debugPanel;
        debugPanel.setVisible(!headless && envFlag("GODHAND_DEBUG_UI", false));
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &, void *userData) { static_cast<PS2DebugPanel *>(userData)->initialize(); },
            [](PS2Runtime &rt, void *userData)
            {
                auto *panel = static_cast<PS2DebugPanel *>(userData);
                panel->draw(rt);
                // With PCSX2's GS its window covers this one: hidden while the debugger is open.
                GSPcsx2Backend::SetHostUiVisible(panel->isVisible() ||
                                                 (ps2_host_display::hostView() != nullptr && !ps2_host_display::hostViewSplit() && !ps2x::menu::isOpen()));
            },
            [](PS2Runtime &, void *userData) { static_cast<PS2DebugPanel *>(userData)->shutdown(); },
            &debugPanel);
#endif
        ps2_host_display::setStartMaximized(!headless && envFlag("GODHAND_START_MAXIMIZED", false));
        ps2_host_display::setStartFullscreen(!headless && envFlag("GODHAND_START_FULLSCREEN", false));
        godhand::waitForSplash();
#if GODHAND_GAME_DLL
        if (!godhand::loadGameLibrary(exeDir))
        {
            GH_ERROR(Boot, "game.dll is missing or was made by another version: run the setup");
            if (!headless)
                MessageBoxW(nullptr, L"The game has not been set up yet, or it was set up by another version.\n\nOpen Level Die Launcher and it will do that from your disc image.",
                            L"Level Die", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
            std::fflush(stdout);
            std::_Exit(kExitInitFailed);
        }
#endif
        if (!runtime.initialize("Level Die"))
        {
            GH_ERROR(Boot, "runtime initialization failed");
            std::fflush(stdout);
            std::_Exit(kExitInitFailed);
        }
        GH_INFO(Boot, "runtime initialized; loading " << disc.bootElfPath.string());
        if (!runtime.loadELF(disc.bootElfPath.string()))
        {
            GH_ERROR(Boot, "failed to load " << disc.bootElfPath.string());
            std::fflush(stdout);
            std::_Exit(kExitInitFailed);
        }
        GH_INFO(Boot, "ELF loaded, entry 0x" << std::hex << runtime.cpu().pc);
        // PS2X_PNACH=<file>[;<file>...]: PCSX2 patches, patch=0 lines now (patch=1 lines at every vblank). Off by default.
        // GODHAND_MODS_PNACH (the launcher's Mods page): the enabled mods' patch files, loaded after those.
        if (const char *mods = std::getenv("GODHAND_MODS_PNACH"); mods && *mods)
        {
            const char *own = std::getenv("PS2X_PNACH");
            const bool none = !own || !*own || std::strcmp(own, "none") == 0 || std::strcmp(own, "0") == 0;
            setEnv("PS2X_PNACH", none ? std::string(mods) : std::string(own) + ";" + mods);
        }
        if (ps2x::pnach::loadFromEnvironment() != 0u)
            ps2x::pnach::applyOnce(runtime.memory().getRDRAM());
        PS2Runtime::setIoPaths(paths);

        runtime.setMissingFunctionPolicy(missingFunctionPolicy());
        GH_INFO(Boot, "missing-function policy: " << (std::getenv("GODHAND_MISSING_FUNCTION") ? std::getenv("GODHAND_MISSING_FUNCTION") : "stop")
                                                  << "; RAM dump on missing: "
                                                  << (std::getenv("PS2X_DUMP_RAM_ON_MISSING") ? std::getenv("PS2X_DUMP_RAM_ON_MISSING") : "(off)"));
        godhand::FunctionHooks::instance().attach(runtime);
        godhand::FunctionHooks::instance().observeEntry(runtime.cpu().pc, "boot_entry", [](uint8_t *, R5900Context *, PS2Runtime *) {
            applyEeFloatingPointMode(); // on the game thread
            GH_INFO(Ee, "EE FPU host mode: round toward zero, denormals flushed");
        });
        godhand::installHleBindings(runtime); // port_prep/hle-bindings owns the God Hand table
#if GODHAND_HAS_VU1_PROGRAMS
        registerGeneratedVu1Programs();
#endif
        godhand::installDllLoadLogger(runtime); // observe only: [DLL] lines + GODHAND_DLL_LOG CSV
        godhand::installHiresFlipCopy(runtime); // PS2X_GS_SCALE > 1 only: flip copy without the flicker filter
        godhand::button_prompts::install(runtime); // the button prompts show the bound keys (GODHAND_PROMPTS=0: PS2 art)
        godhand::installMovieWatchdog(runtime); // sweep R3: ending/movie-list movie polls cannot spin forever
        godhand::installCheats(runtime);        // leveldie.ini: cheats that need a hook, the 60 FPS option
        godhand::installBossRush(runtime, exeDir);
        godhand::installSecondPlayer(runtime);
        godhand::installSkinVoices(runtime);    // GODHAND_SKIN_VOICES: a skinned Gene speaks with his character's lines
        godhand::installEngineCapture(runtime); // GODHAND_ENGINE_CAPTURE=1: prime directive 7 (docs/ENGINE.md)
        godhand::lua::install(runtime);         // script mods (GODHAND_MODS_LUA; GODHAND_LUA=0 turns them off)
        godhand::installModMenu(exeDir);        // F2: the in-game mod menu
        // TODO(godhand): a "game_frame" observer on God Hand's main-loop function (ps2_host_display::noteGameFrame for the
        // F3 overlay), as Urban did on 0x128dc0. The address is not known yet.
        godhand::hangdump::setRuntime(&runtime);
        godhand::calltrace::installFromEnvironment(runtime);
        godhand::FunctionHooks::instance().logBindings();
        godhand::callprofile::installFromEnvironment(runtime); // last: wraps whatever the slots hold now

        GH_INFO(Boot, "starting guest at 0x" << std::hex << runtime.cpu().pc);
        runtime.run();

        int code = kExitOk;
        const char *reason = "the runtime returned";
        if (stoppedOnMissingFunction())
        {
            code = kExitMissingFunction;
            reason = "stopped on a missing function (see [guest-branch:missing-target] above)";
        }
        GH_INFO(Boot, "runtime exited: " << reason << "; exit code " << code << " after " << godhand::log::elapsedSeconds() << " s");
        std::cout.flush();
        endProcess(code);
    }
    catch (const std::exception &e)
    {
        GH_ERROR(Boot, "fatal: " << e.what());
        std::cout.flush();
        std::fflush(stderr);
        std::_Exit(kExitInitFailed);
    }
}
