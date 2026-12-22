#pragma once

#include "ps2_runtime.h"

namespace godhand
{
    // Skins' voices (the launcher list: "when playing as new character it adds their sounds to the main gene moveset as
    // an option"): a skinned Gene speaks with his character's own lines. GODHAND_SKIN_VOICES=0 keeps Gene's voice.
    void installSkinVoices(PS2Runtime &runtime);
}
