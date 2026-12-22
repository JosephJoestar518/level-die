// The in-game menu's Controls tab (the final steps' in-game menu: one menu, Controls among its tabs). With the PCSX2
// renderer the separate Controls screen (ps2_controls_screen.cpp, F1 there) cannot be drawn; this tab offers the same
// bindings (ps2_host_input::controls, the controls file) for players 1 and 2: a key and a controller button per action,
// set by pressing it, cleared, or all reset to the defaults. Changes are live and saved at once.
// The draw runs on the GS thread and the tick on the window thread, both under the menu's lock (ps2_game_menu.cpp), so
// the state here needs no lock of its own; the bindings model itself is only touched from the tick.
#include "runtime/ps2_game_menu.h"

#include "ps2_host_backend.h"
#include "ps2_host_gamepads.h"
#include "ps2_host_input.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#if __has_include("pcsx2gs_api.h")
#include "pcsx2gs_api.h"
#define PS2X_HAS_MENU_CONTROLS 1
#endif

namespace ps2x::menu
{
#if defined(PS2X_HAS_MENU_CONTROLS)
    namespace
    {
        namespace pc = ps2_host_input::controls;
        namespace pad = ps2_host_gamepads;

        // The Controls screen's rows (ps2_controls_screen.cpp kRows), the same order and names.
        struct Row
        {
            const char *key;    // PCSX2 [PadN] key
            const char *action; // what it does in God Hand, or the button's name
        };
        constexpr std::array<Row, 24> kRows{{
            {"Cross", "Attack / OK (Cross)"},       {"Circle", "Action / prompt (Circle)"},  {"Square", "Combo (Square)"},
            {"Triangle", "Attack / cancel (Triangle)"}, {"L1", "Turn around (L1)"},       {"R1", "God Reel (R1)"},
            {"L2", "Taunt (L2)"},                   {"R2", "Special (R2)"},             {"L3", "L3 (left stick click)"},
            {"R3", "R3 (right stick click)"},       {"Start", "Pause menu (Start)"},     {"Select", "Select"},
            {"Up", "Menu up (D-pad)"},              {"Down", "Menu down (D-pad)"},       {"Left", "Menu left (D-pad)"},
            {"Right", "Menu right (D-pad)"},        {"LUp", "Move forward (left stick)"}, {"LDown", "Step back (left stick)"},
            {"LLeft", "Move left (left stick)"},    {"LRight", "Move right (left stick)"}, {"RUp", "Duck (right stick)"},
            {"RDown", "Back flip (right stick)"},   {"RLeft", "Sidestep left (right stick)"},
            {"RRight", "Sidestep right (right stick)"},
        }};

        enum class Want
        { None, Any, ClearBoth, Reset };

        struct Shown
        {
            std::string keys, buttons;
        };

        int g_player = 0;          // 0 or 1
        int g_shownPlayer = -1;    // whose bindings `g_shown` holds
        std::array<Shown, 24> g_shown;
        std::string g_status = "";
        // Asked by the draw, done by the tick.
        Want g_want = Want::None;
        int g_wantRow = -1;
        // Waiting for a press (tick): everything must be let go first, so the press that chose "Set" does not count.
        bool g_waiting = false, g_released = false;

        void refresh()
        {
            g_shownPlayer = g_player;
            for (size_t row = 0; row < kRows.size(); ++row)
            {
                Shown shown;
                for (const std::string &binding : pc::bindings(static_cast<uint32_t>(g_player), kRows[row].key))
                {
                    std::string &into = pc::kindOf(binding) == pc::Kind::Controller ? shown.buttons : shown.keys;
                    into += (into.empty() ? "" : ", ") + pc::displayName(binding);
                }
                g_shown[row] = shown;
            }
        }

        // That row's bindings of one kind become `binding` (none if empty); the other kinds stay. Saved at once.
        void setRow(int row, bool controller, const std::string &binding)
        {
            const uint32_t player = static_cast<uint32_t>(g_player);
            std::vector<std::string> list;
            for (std::string &old : pc::bindings(player, kRows[static_cast<size_t>(row)].key))
                if ((pc::kindOf(old) == pc::Kind::Controller) != controller || pc::kindOf(old) == pc::Kind::Other)
                    list.push_back(std::move(old));
            if (!binding.empty())
                list.push_back(binding);
            pc::setBindings(player, kRows[static_cast<size_t>(row)].key, std::move(list));
            std::string message;
            g_status = pc::save(message) ? "Saved." : "Not saved: " + message;
            refresh();
        }

        bool anythingDown()
        {
            for (int key = KEY_SPACE; key <= KEY_KB_MENU; ++key)
                if (IsKeyDown(key))
                    return true;
            for (int device = 0; device < pad::kMaxDevices; ++device)
            {
                if (!pad::connected(device))
                    continue;
                for (int button = 0; button < pad::ButtonCount; ++button)
                    if (pad::button(device, static_cast<pad::Button>(button)))
                        return true;
                for (int axis = 0; axis < pad::AxisCount; ++axis)
                    if (std::abs(pad::axis(device, static_cast<pad::Axis>(axis))) > 0.3f)
                        return true;
            }
            return false;
        }

        // The binding of what is pressed now, of the kind wanted; empty if nothing.
        std::string pressed(bool controller)
        {
            if (!controller)
            {
                for (int key = GetKeyPressed(); key != 0; key = GetKeyPressed())
                    if (std::string binding = pc::keyBinding(key); !binding.empty())
                        return binding;
                for (int button = MOUSE_BUTTON_LEFT; button <= MOUSE_BUTTON_MIDDLE; ++button)
                    if (IsMouseButtonPressed(button))
                        if (std::string binding = pc::mouseBinding(button); !binding.empty())
                            return binding;
                return {};
            }
            for (int device = 0; device < pad::kMaxDevices; ++device)
            {
                if (!pad::connected(device))
                    continue;
                for (int button = 0; button < pad::ButtonCount; ++button)
                    if (pad::button(device, static_cast<pad::Button>(button)))
                        return pc::padButtonBinding(device, button);
                for (int axis = 0; axis < pad::AxisCount; ++axis)
                    if (const float value = pad::axis(device, static_cast<pad::Axis>(axis)); std::abs(value) > 0.6f)
                        return pc::padAxisBinding(device, axis, value < 0.0f);
            }
            return {};
        }

        void tick()
        {
            if (g_shownPlayer != g_player)
                refresh();
            if (g_want == Want::Reset)
            {
                pc::resetDefaults(static_cast<uint32_t>(g_player));
                std::string message;
                g_status = pc::save(message) ? "Player " + std::to_string(g_player + 1) + ": the default controls." : "Not saved: " + message;
                refresh();
                g_want = Want::None;
            }
            else if (g_want == Want::ClearBoth)
            {
                setRow(g_wantRow, false, {});
                setRow(g_wantRow, true, {});
                g_want = Want::None;
            }
            else if (g_want == Want::Any && !g_waiting)
            {
                g_waiting = true;
                g_released = false;
                holdInput(true);
                g_status = "Esc cancels.";
            }
            if (!g_waiting)
                return;
            if (IsKeyPressed(KEY_ESCAPE))
            {
                g_status = "Cancelled.";
                g_waiting = false;
                g_want = Want::None;
                holdInput(false);
                return;
            }
            if (!g_released)
            {
                g_released = !anythingDown();
                while (GetKeyPressed() != 0)
                {
                }
                return;
            }
            std::string binding = pressed(false);
            const bool controller = binding.empty();
            if (controller)
                binding = pressed(true);
            if (!binding.empty())
            {
                setRow(g_wantRow, controller, binding);
                g_status = std::string(kRows[static_cast<size_t>(g_wantRow)].action) + ": " + pc::displayName(binding) + ". " + g_status;
                g_waiting = false;
                g_want = Want::None;
                holdInput(false);
            }
        }

        void draw(const Pcsx2GsUi *ui)
        {
            const bool busy = g_want != Want::None;
            ui->begin_disabled(busy ? 1 : 0);
            ui->push_id(-1);
            Pcsx2GsSetting player{"Player", g_player == 0 ? "Player 1" : "Player 2", "", PCSX2GS_ROW_CHOICE, 0, 0.0f, 0};
            if (ui->setting(&player) != 0)
                g_player ^= 1;
            if (player.focused)
                setHelp("Player", "Whose keys and buttons the list shows.");
            ui->pop_id();
            for (size_t row = 0; row < kRows.size(); ++row)
            {
                ui->push_id(static_cast<int>(row));
                const Shown &shown = g_shown[row];
                const bool waiting = g_waiting && g_wantRow == static_cast<int>(row);
                const std::string value = waiting ? std::string("Press a key or a button...")
                                                  : (shown.keys.empty() ? std::string("-") : shown.keys) + "   |   " + (shown.buttons.empty() ? std::string("-") : shown.buttons);
                Pcsx2GsSetting line{kRows[row].action, value.c_str(), "", PCSX2GS_ROW_TEXT, 0, 0.0f, 0};
                const int result = ui->setting(&line);
                if (result != 0 && !busy)
                    g_want = result > 0 ? Want::Any : Want::ClearBoth, g_wantRow = static_cast<int>(row);
                if (line.focused || waiting)
                    setHelp(kRows[row].action, waiting ? g_status : "Keyboard and mouse at the left, controller at the right. Choose it, then press the new key or button: "
                                                                   "it replaces the one of its kind. Left on the pad or arrow keys clears both. " + g_status);
                ui->pop_id();
            }
            ui->push_id(-2);
            Pcsx2GsSetting reset{"Reset this player to the defaults", "", "", PCSX2GS_ROW_TEXT, 0, 0.0f, 0};
            if (ui->setting(&reset) > 0 && !busy)
                g_want = Want::Reset;
            if (reset.focused)
                setHelp("Reset", "Puts back every key and button of this player.");
            ui->pop_id();
            ui->end_disabled();
        }
    }

    void addControlsPanel()
    {
        addPanel("Controls", &draw, &tick, "Keys and buttons for both players");
    }
#else
    void addControlsPanel() {}
#endif
}
