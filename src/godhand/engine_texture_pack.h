#pragma once

#include "godhand/engine_textures.h"

#include <cstdint>
#include <string>
#include <vector>

// Replacement textures for the native renderer (final steps, item 4): files in a folder, named as PCSX2 names its
// texture dumps (TextureRef::packHash and the rest), so a pack made for PCSX2 works as it is. 32-bit DDS and PNG.
// The files are read on a thread of their own; the folder is looked through again every two seconds, so a changed or
// added file shows while the game runs.
namespace godhand::engine::pack
{
    // Every mipmap level of a picture, level 0 first: each the mean of 2 x 2 texels, the colors weighted by alpha so
    // the see-through texels of a cut-out do not darken its edge. Returns how many levels.
    int buildLevels(const uint8_t *rgba, int width, int height, std::vector<uint8_t> &out);

    // Sets the folder (and the folders in it) to load from; several separated by ';', the first the highest. Once; later calls do nothing. The loader thread starts at
    // the first take(), which must be called on the view's thread with its OpenGL context current.
    void start(const std::string &folder);

    // The view made a texture for `ref`: load its file if there is one, now or when one appears.
    void request(const TextureRef &ref);

    struct Loaded
    {
        uint64_t id = 0u; // TextureRef::id
        int width = 0, height = 0, count = 0, lowestAlpha = 255;
        // The texture as the loader thread sent it (all its levels, bilinear; 0 = not sent: `levels` holds it then), and
        // the fence it waited on (cleared by take).
        unsigned int texture = 0u;
        void *fence = nullptr;
        // Blue, green, red, alpha, the order of the pack's DDS files. Alpha as the GS has it (0x80 = opaque), as the
        // files of a PCSX2 pack are.
        std::vector<uint8_t> levels;
    };
    // A file that finished loading (or loading again after it changed) and, when the loader sent it, that the graphics
    // card has. False when there is none.
    bool take(Loaded &out);

    // For the log: files found in the folder, textures asked for, textures a file was loaded for.
    void counts(uint32_t &files, uint32_t &asked, uint32_t &loaded);
}
