#pragma once

#include <filesystem>

namespace godhand
{
    // Shows `file` (a PNG with transparency) as a splash window for a few seconds on a thread of its own. Does nothing if
    // the file is missing. The caller checks GODHAND_SPLASH and hidden runs.
    void showSplash(const std::filesystem::path &file);
    // Returns once the splash has closed (at once if none was shown): called right before the game's window opens.
    void waitForSplash();
}
