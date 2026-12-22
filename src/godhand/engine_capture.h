#pragma once

#include "ps2_runtime.h"

#include <string>

namespace godhand
{
    // Prime directive 7, stage 1: what the game decided each update (camera, projection, every drawn model's bone
    // matrices), for the new engine's renderer. GODHAND_ENGINE_CAPTURE=1 turns it on. See docs/ENGINE.md.
    void installEngineCapture(PS2Runtime &runtime);

    // One of the view's settings by its environment variable, while the game runs (the in-game menu). False: not one
    // that can change live.
    bool setViewOption(const std::string &variable, const std::string &value);
}
