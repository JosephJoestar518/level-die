#pragma once

#include "ps2_runtime.h"

#include <string>
#include <vector>

// Script mods (the in-game menu list: "then scripting (Lua/Luau) with a sandboxed API"): a mod of type "script" lists
// .lua files in its mod.json; each enabled file runs in a Lua 5.4 state of its own on the game's thread, at every field
// (right after the patches). The sandbox: Lua's table, string, math, utf8 and coroutine libraries and the base functions
// without dofile, loadfile, load, collectgarbage and string.dump; no io, os, debug or package (no files, no programs, no
// other code). A script reaches the game only through the `game` table: the game's 32 MB of memory, its log, the
// message at the top of the screen. 16 MB of memory and 1,000,000 Lua steps per call each; a script past either stops,
// with the reason in its mod's log, and the game goes on. GODHAND_LUA=0 turns scripting off.
namespace godhand::lua
{
    struct Script
    {
        std::string mod;  // the mod's id (its folder in mods/)
        std::string file; // the .lua file
        bool operator==(const Script &) const = default;
    };

    // Before the game starts: the scripts listed in GODHAND_MODS_LUA ("id|file;id|file", the Mods page's) start at the
    // first field.
    void install(PS2Runtime &runtime);
    [[nodiscard]] bool enabled();
    // Any thread (the Mods tab): the enabled scripts, in load order, from the next field on. A script listed before keeps
    // running; one no longer listed stops; a new one starts.
    void setScripts(const std::vector<Script> &scripts);
    // Any thread: the last lines a mod's scripts logged (game.log, print, start, stop and errors), oldest first.
    std::vector<std::string> log(const std::string &mod);
    // GODHAND_MODS_LUA's text for a list, and back.
    std::string joinScripts(const std::vector<Script> &scripts);
    std::vector<Script> splitScripts(const std::string &text);
}
