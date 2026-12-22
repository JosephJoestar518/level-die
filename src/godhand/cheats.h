#pragma once

#include "ps2_runtime.h"

#include <string>

namespace godhand
{
    // The options that plain .pnach data writes cannot do in recompiled code (see cheats.cpp). After FunctionHooks::attach.
    void installCheats(PS2Runtime &runtime);
    // The other arm's God Hand as well, whatever the cheat says (the two players' last fight).
    void setDoubleGodHand(bool on);
    // Applies a settings.json item marked "live" while the game runs (the in-game menu). Any thread.
    void applyLiveOption(const std::string &id, const std::string &value);
}
