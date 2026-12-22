// Graphics options screen (F10). The settings live in leveldie.ini (read at start-up by the port's main.cpp); this file is
// the screen: input, drawing and saving. Window thread only.
#include "runtime/ps2_graphics_menu.h"
#include "runtime/ps2_display_options.h"
#include "ps2_host_backend.h"
#include "ps2_host_gamepads.h"
#include "ps2_host_input.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace ps2x::graphics
{
    namespace
    {
        using Clock = std::chrono::steady_clock;

        enum Row
        {
            RowResolution,
            RowFullscreen,
            RowFps,
            RowShape,
            RowVsync,
            RowVuThread,
            RowFrameRate,
            RowCount,
        };

        constexpr int kMinScale = 1;
        constexpr int kMaxScale = 4; // 5..8 still work from leveldie.ini
        constexpr auto kReleaseCap = std::chrono::seconds(2);

        bool g_open = false;
        bool g_initialized = false;
        int g_row = 0;
        int g_scale = 1;        // saved value
        int g_runningScale = 1; // what the renderer read at start-up
        bool g_vsync = true;
        bool g_runningVsync = true;
        bool g_vuThread = false; // PS2X_MTVU: the VU1 work on its own thread, a large speed-up on CPUs that fall behind
        bool g_runningVuThread = false;
        bool g_sixty = false; // GODHAND_FPS=60: the game draws every vblank instead of every second one
        bool g_runningSixty = false;
        bool g_fit = false;
        bool g_fpsShown = false; // hostTick's fpsVisible, for draw
        std::string g_status;
        std::array<bool, 6> g_padPrev{}; // up, down, left, right, accept, back
        bool g_waitRelease = false;      // closed: pads stay idle until released, so the closing press never reaches the game
        Clock::time_point g_closedAt{};

        bool envFlag(const char *name, bool fallback)
        {
            const char *value = std::getenv(name);
            return value && *value ? *value != '0' : fallback;
        }

        void initialize()
        {
            g_initialized = true;
            if (const char *value = std::getenv("PS2X_GS_SCALE"))
                g_scale = std::clamp(std::atoi(value), 1, 8);
            g_runningScale = g_scale;
            g_vsync = g_runningVsync = envFlag("PS2X_VSYNC", true);
            g_vuThread = g_runningVuThread = envFlag("PS2X_MTVU", false);
            if (const char *value = std::getenv("GODHAND_FPS"))
                g_sixty = g_runningSixty = std::atoi(value) == 60;
            g_fit = envFlag("GODHAND_FIT_WINDOW", false);
            ps2_host_display::setFitWindow(g_fit);
        }

        // One "Key=value" of leveldie.ini: replaced where it is, or added right after its section header. Comments and
        // the order of the file stay as they are.
        bool saveSetting(const std::string &section, const std::string &key, const std::string &value)
        {
            const std::filesystem::path path = std::filesystem::path(GetApplicationDirectory()) / "leveldie.ini";
            std::vector<std::string> lines;
            {
                std::ifstream input(path, std::ios::binary);
                if (!input)
                    return false;
                for (std::string line; std::getline(input, line);)
                {
                    if (!line.empty() && line.back() == '\r')
                        line.pop_back();
                    lines.push_back(line);
                }
            }
            const std::string header = "[" + section + "]";
            const std::string setting = key + "=" + value;
            bool inSection = false;
            bool done = false;
            size_t headerAt = lines.size();
            for (size_t i = 0; i < lines.size() && !done; ++i)
            {
                const std::string &line = lines[i];
                if (!line.empty() && line.front() == '[')
                {
                    inSection = line == header;
                    if (inSection)
                        headerAt = i;
                }
                else if (inSection && line.rfind(key + "=", 0) == 0)
                {
                    lines[i] = setting;
                    done = true;
                }
            }
            if (!done)
            {
                if (headerAt == lines.size())
                {
                    lines.push_back(header);
                    lines.push_back(setting);
                }
                else
                    lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(headerAt) + 1, setting);
            }
            std::filesystem::path temporary = path;
            temporary += ".tmp";
            {
                std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
                for (const std::string &line : lines)
                    output << line << "\r\n";
                if (!output)
                    return false;
            }
            std::error_code error;
            std::filesystem::rename(temporary, path, error);
            return !error;
        }

        void saved(bool ok, const std::string &message)
        {
            g_status = ok ? message : "Could not save leveldie.ini; this change will not last.";
            std::cerr << "[graphics] " << g_status << std::endl;
        }

        void setOpen(bool open)
        {
            g_open = open;
            g_status.clear();
            if (open)
            {
                g_waitRelease = false;
                ps2_host_input::setBlocked(true);
            }
            else
            {
                g_waitRelease = true;
                g_closedAt = Clock::now();
            }
        }

        // direction: -1 or +1 (Enter / A step forward).
        void change(int direction, bool &fpsVisible)
        {
            switch (g_row)
            {
            case RowResolution:
                g_scale = std::clamp(g_scale + direction, kMinScale, std::max(kMaxScale, g_runningScale));
                saved(saveSetting("Video", "InternalResolution", std::to_string(g_scale)),
                      g_scale == g_runningScale
                          ? std::string("Back to the resolution in use.")
                          : std::string("Restart to apply. First start at a new resolution can take minutes."));
                break;
            case RowFullscreen:
            {
                ps2_host_input::releaseMouse();
                ToggleBorderlessWindowed();
                const bool on = IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE);
                saved(saveSetting("Video", "StartFullscreen", on ? "1" : "0"), on ? "Full screen on." : "Full screen off.");
                break;
            }
            case RowFps:
                fpsVisible = !fpsVisible;
                saved(saveSetting("Runtime", "PS2X_SHOW_FPS", fpsVisible ? "1" : "0"), fpsVisible ? "FPS counter on." : "FPS counter off.");
                break;
            case RowShape:
                g_fit = !g_fit;
                ps2_host_display::setFitWindow(g_fit);
                saved(saveSetting("Runtime", "GODHAND_FIT_WINDOW", g_fit ? "1" : "0"), g_fit ? "Picture stretched to the window." : "Original 4:3 picture.");
                break;
            case RowVsync:
                g_vsync = !g_vsync;
                saved(saveSetting("Runtime", "PS2X_VSYNC", g_vsync ? "1" : "0"),
                      g_vsync == g_runningVsync ? std::string("Back to the setting in use.") : std::string("Restart to apply."));
                break;
            case RowVuThread:
                g_vuThread = !g_vuThread;
                saved(saveSetting("Runtime", "PS2X_MTVU", g_vuThread ? "1" : "0"),
                      g_vuThread == g_runningVuThread ? std::string("Back to the setting in use.") : std::string("Restart to apply."));
                break;
            case RowFrameRate:
                g_sixty = !g_sixty;
                saved(saveSetting("Runtime", "GODHAND_FPS", g_sixty ? "60" : "30"),
                      g_sixty == g_runningSixty ? std::string("Back to the setting in use.") : std::string("Restart to apply. 60 needs a fast CPU."));
                break;
            default:
                break;
            }
        }

        std::string valueText(int row)
        {
            switch (row)
            {
            case RowResolution:
                return std::to_string(g_scale) + "x  (" + std::to_string(512 * g_scale) + "x" + std::to_string(448 * g_scale) + ")" +
                       (g_scale != g_runningScale ? "  after restart" : "");
            case RowFullscreen:
                return IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE) ? "On" : "Off";
            case RowFps:
                return g_fpsShown ? "On" : "Off";
            case RowShape:
                return g_fit ? "Stretch to window" : "Original 4:3";
            case RowVsync:
                return std::string(g_vsync ? "On" : "Off") + (g_vsync != g_runningVsync ? "  after restart" : "");
            case RowVuThread:
                return std::string(g_vuThread ? "On" : "Off") + (g_vuThread != g_runningVuThread ? "  after restart" : "");
            case RowFrameRate:
                return std::string(g_sixty ? "60 FPS" : "30 FPS (original)") + (g_sixty != g_runningSixty ? "  after restart" : "");
            default:
                return {};
            }
        }

        // Any controller, read like the Controls screen: never while the window has no focus. D-pad or left stick.
        std::array<bool, 6> readPads()
        {
            using namespace ps2_host_gamepads;
            std::array<bool, 6> now{};
            if (!IsWindowFocused())
                return now;
            for (int device = 0; device < kMaxDevices; ++device)
            {
                if (!connected(device))
                    continue;
                const float x = axis(device, LeftX);
                const float y = axis(device, LeftY);
                now[0] = now[0] || button(device, DPadUp) || y < -0.6f;
                now[1] = now[1] || button(device, DPadDown) || y > 0.6f;
                now[2] = now[2] || button(device, DPadLeft) || x < -0.6f;
                now[3] = now[3] || button(device, DPadRight) || x > 0.6f;
                now[4] = now[4] || button(device, South);
                now[5] = now[5] || button(device, East);
            }
            return now;
        }

        bool anyHeld(const std::array<bool, 6> &pads)
        {
            return std::any_of(pads.begin(), pads.end(), [](bool held) { return held; }) || IsKeyDown(KEY_ENTER) || IsKeyDown(KEY_UP) ||
                   IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_RIGHT);
        }
    }

    bool isOpen() noexcept
    {
        return g_open;
    }

    void hostTick(bool drawable, bool &fpsVisible)
    {
        if (!g_initialized)
            initialize();
        const std::array<bool, 6> pads = readPads();
        auto edge = [&](size_t index) { return pads[index] && !g_padPrev[index]; };
        if (!g_open)
        {
            if (g_waitRelease && (!anyHeld(pads) || Clock::now() - g_closedAt >= kReleaseCap))
            {
                g_waitRelease = false;
                ps2_host_input::setBlocked(false);
            }
            if (drawable && IsKeyPressed(KEY_F10))
                setOpen(true);
        }
        else if (!drawable || IsKeyPressed(KEY_F10) || IsKeyPressed(KEY_ESCAPE) || edge(5))
            setOpen(false);
        else
        {
            if (IsKeyPressed(KEY_UP) || edge(0))
                g_row = (g_row + RowCount - 1) % RowCount;
            else if (IsKeyPressed(KEY_DOWN) || edge(1))
                g_row = (g_row + 1) % RowCount;
            else if (IsKeyPressed(KEY_LEFT) || edge(2))
                change(-1, fpsVisible);
            else if (IsKeyPressed(KEY_RIGHT) || IsKeyPressed(KEY_ENTER) || edge(3) || edge(4))
                change(1, fpsVisible);
        }
        g_padPrev = pads;
        g_fpsShown = fpsVisible;
    }

    void draw()
    {
        if (!g_open)
            return;
        const float screenW = static_cast<float>(GetScreenWidth());
        const float screenH = static_cast<float>(GetScreenHeight());
        constexpr int kLines = RowCount + 7; // title, blank, rows, blank, status, blank, 2 help lines
        const int fontSize = std::clamp(static_cast<int>(std::min((screenH - 24.0f) / (kLines * 1.5f), screenW / 36.0f)), 10, 26);
        const float size = static_cast<float>(fontSize);
        const float line = std::floor(size * 1.5f);
        const float margin = size;
        const float panelW = std::min(screenW - 16.0f, size * 38.0f);
        const float panelH = std::min(screenH - 8.0f, line * kLines + margin * 2.0f);
        const int x0 = static_cast<int>((screenW - panelW) * 0.5f);
        const int y0 = static_cast<int>((screenH - panelH) * 0.5f);
        const int smallSize = std::max(10, fontSize - 4);
        const Color text{232, 232, 236, 255};
        const Color dim{150, 156, 168, 255};
        const Color accent{255, 196, 64, 255};
        static constexpr std::array<const char *, RowCount> kLabels{"Internal resolution", "Full screen", "FPS counter", "Picture shape", "VSync", "3D on own thread", "Game frame rate"};

        DrawRectangle(0, 0, static_cast<int>(screenW), static_cast<int>(screenH), Fade(BLACK, 0.55f));
        DrawRectangle(x0, y0, static_cast<int>(panelW), static_cast<int>(panelH), Color{18, 20, 26, 238});
        DrawRectangleLines(x0, y0, static_cast<int>(panelW), static_cast<int>(panelH), Color{90, 80, 50, 255});

        const int innerX = x0 + static_cast<int>(margin);
        const int innerW = static_cast<int>(panelW - margin * 2.0f);
        const int valueX = innerX + MeasureText(kLabels[RowResolution], fontSize) + fontSize; // the longest label
        int y = y0 + static_cast<int>(margin);
        DrawText("Graphics", innerX, y, fontSize, accent);
        y += static_cast<int>(line * 2.0f);
        for (int row = 0; row < RowCount; ++row)
        {
            if (row == g_row)
            {
                DrawRectangle(innerX - 4, y - 3, innerW + 8, static_cast<int>(line), Color{255, 196, 64, 60});
                DrawRectangleLines(innerX - 4, y - 3, innerW + 8, static_cast<int>(line), accent);
            }
            DrawText(kLabels[static_cast<size_t>(row)], innerX, y, fontSize, text);
            const std::string value = (row == g_row ? "< " : "  ") + valueText(row) + (row == g_row ? " >" : "");
            DrawText(value.c_str(), valueX, y, fontSize, row == g_row ? accent : text);
            y += static_cast<int>(line);
        }
        y += static_cast<int>(line * 0.5f);
        if (!g_status.empty())
            DrawText(g_status.c_str(), innerX, y, smallSize, accent);
        y += static_cast<int>(line * 1.5f);
        DrawText("Up/Down: choose   Left/Right, Enter or A: change", innerX, y, smallSize, dim);
        y += static_cast<int>(line);
        DrawText("Esc, F10 or B: close   Changes save at once", innerX, y, smallSize, dim);
    }
}
