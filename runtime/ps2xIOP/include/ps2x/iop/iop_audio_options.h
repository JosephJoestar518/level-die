#pragma once

// Sound options the in-game menu changes while the game runs (iop_spu2.cpp).
#include <cstddef>
#include <cstdint>

namespace ps2x::iop
{
    // The SPU2's reverb (the PS2's room echo); starts as PS2X_SPU2_REVERB says (on unless "0"). Any thread.
    void setReverb(bool on);
    // A one-shot sound mixed into the SPU2's final output (the skins' voices): mono PCM at `rate`, resampled to 48 kHz.
    // A new one replaces the one playing. Any thread.
    void playHostSound(const int16_t *pcm, size_t count, uint32_t rate, float volume);
}
