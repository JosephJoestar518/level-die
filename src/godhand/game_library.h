#pragma once

#include <filesystem>

namespace godhand
{
    // Loads the player's game code (game.dll beside the program) into the function table; false when it is missing or was
    // made by a different version. Only in a GODHAND_GAME_DLL build.
    bool loadGameLibrary(const std::filesystem::path &folder);
}
