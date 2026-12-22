#pragma once

#include <cstdint>

// Sees every GIF packet as PS2Memory::submitGifPacket gets it (path 1 = VU1 XGKICK, 2 = VIF1 DIRECT, 3 = EE), in the order
// the GS gets them (a path 3 packet held back by the path 3 mask is seen when the mask lets it through), on whichever thread
// submits them (the VU thread for paths 1 and 2 with MTVU). For tools that follow
// the GS state themselves, like God Hand's new engine (texture settings and uploads). nullptr removes it.
namespace ps2x::gifobserver
{
    using Observer = void (*)(int path, const uint8_t *data, uint32_t sizeBytes);
    void set(Observer observer);
}
