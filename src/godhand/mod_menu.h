#pragma once

#include <filesystem>

namespace godhand
{
    // The in-game mod menu (F2), built from tools/launcher/settings.json. Call before the game loop starts.
    void installModMenu(const std::filesystem::path &exeDir);
}
