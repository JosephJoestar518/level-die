#include "runtime/ps2_game_menu.h"

#include "ps2_host_backend.h"
#include "ps2_host_gamepads.h"
#include "ps2_host_input.h"
#include "runtime/gs/gs_pcsx2_backend.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

#if __has_include("pcsx2gs_api.h")
#include "pcsx2gs_api.h"
#define PS2X_HAS_GAME_MENU 1
#endif

namespace ps2x::menu
{
    namespace
    {
        struct Panel
        {
            std::string title;
            DrawPanel draw;
            std::function<void()> tick;
            std::string subtitle;
        };
        int g_selected = 0;                     // the page shown (GS thread)
        std::string g_helpTitle, g_helpText;    // what the page said about the row the player is on
        std::atomic<bool> g_inputHeld{false};

        std::mutex g_mutex; // panels and texts (registered before the menu can open, drawn on the GS thread)
        std::vector<Panel> g_panels;
        std::function<void(const std::vector<std::string> &)> g_onDrop;
        std::string g_title = "Menu";
        std::string g_hint;
        std::string g_empty;
        std::atomic<bool> g_open{false};
        std::atomic<bool> g_closedByWindow{false}; // the window's close button (GS thread)

        bool enabled()
        {
            static const bool on = []
            {
                const char *value = std::getenv("PS2X_GAME_MENU");
                return !(value && *value == '0');
            }();
            return on;
        }

#if defined(PS2X_HAS_GAME_MENU)
        // GS thread, at every present while the menu is open.
        void drawMenu(const Pcsx2GsUi *ui, void *)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            int open = 1;
            if (ui->begin_screen(g_title.c_str(), g_hint.c_str(), &open) && !g_panels.empty())
            {
                const int count = static_cast<int>(g_panels.size());
                if (const int step = ui->tab_step())
                    g_selected = (g_selected + step + count) % count;
                ui->begin_side();
                for (int i = 0; i < count; ++i)
                {
                    ui->push_id(i);
                    if (ui->side_item(g_panels[static_cast<size_t>(i)].title.c_str(), i == g_selected))
                        g_selected = i;
                    ui->pop_id();
                }
                ui->end_side();
                const Panel &panel = g_panels[static_cast<size_t>(g_selected)];
                g_helpTitle.clear(), g_helpText.clear();
                ui->begin_body(panel.title.c_str(), panel.subtitle.c_str());
                panel.draw(ui);
                ui->end_body();
                ui->help_box(g_helpTitle.c_str(), g_helpText.c_str(), "L1 / R1: page     Left / Right: change     B: close");
                if (ui->back_pressed())
                    open = 0;
            }
            ui->end_screen();
            if (!open)
                g_closedByWindow.store(true, std::memory_order_relaxed);
        }

        // PS2X_MENU_SCRIPT=<seconds>:<what>,... (tests): open (opens or closes the menu) or a button held for a tenth of a
        // second (up, down, left, right, a, b, l1, r1), by the time since the first host frame. No focus or keyboard needed.
        struct MenuScript
        {
            struct Step { double at; std::string what; bool done = false; };
            std::vector<Step> steps;
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            MenuScript()
            {
                const char *value = std::getenv("PS2X_MENU_SCRIPT");
                std::stringstream list(value ? value : "");
                for (std::string step; std::getline(list, step, ',');)
                    if (const size_t colon = step.find(':'); colon != std::string::npos)
                        steps.push_back({std::atof(step.c_str()), step.substr(colon + 1)});
            }
            double now() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); }
            bool open()
            {
                for (Step &step : steps)
                    if (!step.done && step.what == "open" && now() >= step.at)
                        return step.done = true;
                return false;
            }
            uint32_t pad() const
            {
                static const std::pair<const char *, uint32_t> names[] = {
                    {"up", PCSX2GS_PAD_UP}, {"down", PCSX2GS_PAD_DOWN}, {"left", PCSX2GS_PAD_LEFT}, {"right", PCSX2GS_PAD_RIGHT},
                    {"a", PCSX2GS_PAD_ACCEPT}, {"b", PCSX2GS_PAD_BACK}, {"l1", PCSX2GS_PAD_L1}, {"r1", PCSX2GS_PAD_R1}};
                uint32_t bits = 0u;
                for (const Step &step : steps)
                    if (const double t = now(); t >= step.at && t < step.at + 0.1)
                        for (const auto &[name, bit] : names)
                            if (step.what == name)
                                bits |= bit;
                return bits;
            }
        };
        MenuScript &menuScript()
        {
            static MenuScript script;
            return script;
        }

        // Keyboard, mouse and any controller, for the menu's navigation.
        Pcsx2GsMenuInput readInput()
        {
            Pcsx2GsMenuInput input{};
            input.pad = menuScript().pad();
            const Vector2 mouse = GetMousePosition();
            input.mouse_x = mouse.x;
            input.mouse_y = mouse.y;
            input.mouse_buttons = (IsMouseButtonDown(MOUSE_BUTTON_LEFT) ? 1u : 0u) | (IsMouseButtonDown(MOUSE_BUTTON_RIGHT) ? 2u : 0u) |
                                  (IsMouseButtonDown(MOUSE_BUTTON_MIDDLE) ? 4u : 0u);
            input.wheel = GetMouseWheelMove();
            const struct { int key; uint32_t bit; } keys[] = {
                {KEY_UP, PCSX2GS_KEY_UP}, {KEY_DOWN, PCSX2GS_KEY_DOWN}, {KEY_LEFT, PCSX2GS_KEY_LEFT},
                {KEY_RIGHT, PCSX2GS_KEY_RIGHT}, {KEY_ENTER, PCSX2GS_KEY_ENTER}, {KEY_KP_ENTER, PCSX2GS_KEY_ENTER},
                {KEY_SPACE, PCSX2GS_KEY_SPACE}, {KEY_ESCAPE, PCSX2GS_KEY_ESCAPE}, {KEY_TAB, PCSX2GS_KEY_TAB},
                {KEY_LEFT_SHIFT, PCSX2GS_KEY_SHIFT}, {KEY_RIGHT_SHIFT, PCSX2GS_KEY_SHIFT},
                {KEY_LEFT_CONTROL, PCSX2GS_KEY_CTRL}, {KEY_RIGHT_CONTROL, PCSX2GS_KEY_CTRL}};
            for (const auto &entry : keys)
                if (IsKeyDown(entry.key))
                    input.keys |= entry.bit;
            // Q and E are L1 and R1 on the keyboard, as in the game: they change the tab.
            if (IsKeyDown(KEY_Q))
                input.pad |= PCSX2GS_PAD_L1;
            if (IsKeyDown(KEY_E))
                input.pad |= PCSX2GS_PAD_R1;
            using namespace ps2_host_gamepads;
            for (int device = 0; device < kMaxDevices; ++device)
            {
                if (!connected(device))
                    continue;
                const float x = axis(device, LeftX);
                const float y = axis(device, LeftY);
                if (button(device, DPadUp) || y < -0.5f)
                    input.pad |= PCSX2GS_PAD_UP;
                if (button(device, DPadDown) || y > 0.5f)
                    input.pad |= PCSX2GS_PAD_DOWN;
                if (button(device, DPadLeft) || x < -0.5f)
                    input.pad |= PCSX2GS_PAD_LEFT;
                if (button(device, DPadRight) || x > 0.5f)
                    input.pad |= PCSX2GS_PAD_RIGHT;
                if (button(device, South))
                    input.pad |= PCSX2GS_PAD_ACCEPT;
                if (button(device, East))
                    input.pad |= PCSX2GS_PAD_BACK;
                if (button(device, LeftShoulder))
                    input.pad |= PCSX2GS_PAD_L1;
                if (button(device, RightShoulder))
                    input.pad |= PCSX2GS_PAD_R1;
            }
            return input;
        }

        void setOpen(bool open)
        {
            g_open.store(open, std::memory_order_relaxed);
            ps2_host_input::setOverlayOpen(open); // after closing, each player stays idle until its buttons are released
            GSPcsx2Backend::SetMenu(open ? reinterpret_cast<void *>(&drawMenu) : nullptr, nullptr);
            std::fprintf(stderr, "[menu] %s\n", open ? "opened" : "closed");
        }
#endif
    }

    void addPanel(std::string title, DrawPanel draw, std::function<void()> tick, std::string subtitle)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_panels.push_back({std::move(title), std::move(draw), std::move(tick), std::move(subtitle)});
    }

    void setHelp(const std::string &title, const std::string &text)
    {
        g_helpTitle = title, g_helpText = text; // from a panel's draw: the GS thread holds g_mutex
    }

    void onFilesDropped(std::function<void(const std::vector<std::string> &paths)> handler)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_onDrop = std::move(handler);
    }

    void holdInput(bool held)
    {
        g_inputHeld.store(held, std::memory_order_relaxed);
    }

    void setTitle(std::string title, std::string hint)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_title = std::move(title);
        g_hint = std::move(hint);
    }

    void setEmptyText(std::string text)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_empty = std::move(text);
    }

    bool available() noexcept
    {
#if defined(PS2X_HAS_GAME_MENU)
        return enabled() && GSPcsx2Backend::Active();
#else
        return false;
#endif
    }

    void setRunButton(bool enabled)
    {
        ps2_host_input::setRunButton(enabled);
    }

    bool isOpen() noexcept
    {
        return g_open.load(std::memory_order_relaxed);
    }

    void hostTick()
    {
#if defined(PS2X_HAS_GAME_MENU)
        if (!enabled() || !GSPcsx2Backend::Active())
            return;
        static bool chordWasDown = false;
        bool chordDown = false;
        for (int device = 0; device < ps2_host_gamepads::kMaxDevices; ++device)
            chordDown = chordDown || (ps2_host_gamepads::connected(device) && ps2_host_gamepads::button(device, ps2_host_gamepads::Back) &&
                                      ps2_host_gamepads::button(device, ps2_host_gamepads::Start));
        const bool chordPressed = chordDown && !chordWasDown && IsWindowFocused();
        chordWasDown = chordDown;
        const bool held = g_inputHeld.load(std::memory_order_relaxed);
        // F1 too (the final steps: the menu opens with F1): with this renderer the separate Controls screen cannot be
        // drawn, and the menu has a Controls tab. Not while a tab waits for a key to bind (it may be F1's neighbour).
        if (!held && (menuScript().open() || IsKeyPressed(KEY_F1) || IsKeyPressed(KEY_F2) || chordPressed))
            setOpen(!isOpen());
        else if (g_closedByWindow.exchange(false, std::memory_order_relaxed) && isOpen())
            setOpen(false);
        if (IsFileDropped())
        {
            FilePathList dropped = LoadDroppedFiles();
            std::vector<std::string> paths(dropped.paths, dropped.paths + dropped.count);
            UnloadDroppedFiles(dropped);
            bool handled = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if ((handled = static_cast<bool>(g_onDrop)))
                    g_onDrop(paths);
            }
            if (handled && !isOpen()) // outside the lock: the GS thread holds the DLL's menu lock while it draws
                setOpen(true);
        }
        if (isOpen())
        {
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                for (const Panel &panel : g_panels)
                    if (panel.tick)
                        panel.tick();
            }
            const Pcsx2GsMenuInput input = g_inputHeld.load(std::memory_order_relaxed) ? Pcsx2GsMenuInput{} : readInput();
            GSPcsx2Backend::SetMenuInput(&input);
        }
        else
            g_inputHeld.store(false, std::memory_order_relaxed);
#endif
    }
}
