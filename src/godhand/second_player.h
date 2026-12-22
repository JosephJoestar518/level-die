#pragma once

#include "ps2_runtime.h"

namespace godhand
{
    void installSecondPlayer(PS2Runtime &runtime);
    // The second Gene's object, 0 when there is none (the costume per player in cheats.cpp asks).
    [[nodiscard]] uint32_t secondPlayerObject();
    // From the camera hook, once per gameplay frame.
    void secondPlayerFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    // Prime directive 5. True if the two players' last fight starts now: once, on the way to the ending. See docs/CO_OP.md.
    [[nodiscard]] bool showdownBegin();
    // Tells the second player's PC where the host is going in it, or -1 outside it.
    [[nodiscard]] int showdownRoomCode();
    void showdownForget();
    // Netplay: turns the picture to the second Gene on the second player's PC (true if it did); the caller puts it back after drawing the view.
    [[nodiscard]] bool secondPlayerView(float *target, float *eye);
    // Netplay: moves an object, and changes its health, by what it differs from the host's.
    void secondPlayerCorrect(uint32_t object, const float *by, int healthBy);
    // Netplay: who is down, as the host has it (bit 0 the first Gene, bit 1 the second).
    void secondPlayerHostFallen(uint32_t fallen);
    // Puts the showdown's note back on screen, or clears the screen if there is none, after the connection's own note.
    void secondPlayerRedrawNote();
    // From a hook: runs on from ctx->pc until the code returns to `ra` (following tail jumps), false if a thread switch cut
    // it short (then stop at once: the thread resumes in it).
    [[nodiscard]] bool gameRunUntil(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t ra);
    // From a hook: calls the game's `address` with the registers as set, returning to `ra`; false as above.
    [[nodiscard]] bool gameCallFromHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, uint32_t ra);
}
