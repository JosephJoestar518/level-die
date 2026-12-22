#pragma once

#include <functional>
#include <string>
#include <vector>

struct Pcsx2GsUi; // pcsx2gs_api.h: the UI calls a panel draws with

// In-game menu (F2 or Back+Start) over the image of PCSX2's GS: one window with a tab per registered panel. The game keeps running;
// while the menu is open the controllers and the keyboard drive the menu instead of the game. Panels draw on the GS
// thread with the DLL's UI table (Pcsx2GsUi). PS2X_GAME_MENU=0 turns it off.
namespace ps2x::menu
{
    using DrawPanel = std::function<void(const Pcsx2GsUi *ui)>;

    // Register before the game loop starts; tabs appear in this order. `tick`, if given, runs on the window thread at
    // every host frame while the menu is open (for work that must happen there, such as reading a key to bind).
    void addPanel(std::string title, DrawPanel draw, std::function<void()> tick = {}, std::string subtitle = {});
    // From a panel's draw: what the box under the page says (the row the player is on).
    void setHelp(const std::string &title, const std::string &text);
    // The Controls tab (ps2_menu_controls.cpp): the bindings of players 1 and 2, changed in the menu.
    void addControlsPanel();
    // Files dropped on the game window (the Mods tab's install): the handler runs on the window thread under the menu's
    // lock, and the menu opens.
    void onFilesDropped(std::function<void(const std::vector<std::string> &paths)> handler);
    // While held (a tab is waiting for a key or a button to bind), the menu gets no navigation input.
    void holdInput(bool held);
    // The window title (e.g. "Urban Reign") and the hint line under the tabs.
    void setTitle(std::string title, std::string hint);
    // Shown instead of the tabs when no panel is registered (e.g. "no mod is on").
    void setEmptyText(std::string text);
    [[nodiscard]] bool isOpen() noexcept;
    // Window thread, once per host frame: F2 or a controller's Back+Start opens/closes it, and the input goes to the
    // menu while it is open.
    void hostTick();
    // The menu can open: PCSX2's GS is the renderer. The Controls screen's Back+Start gate stays on for it.
    [[nodiscard]] bool available() noexcept;
    // L3 dash (GODHAND_RUN_BUTTON), changed from a panel while the game runs.
    void setRunButton(bool enabled);
}
