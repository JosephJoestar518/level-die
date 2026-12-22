#pragma once

#include "ps2_runtime.h"

#include <array>

// Two PCs, each running the whole game, playing together (prime directive 4). See docs/CO_OP.md.
namespace godhand
{
#pragma pack(push, 1)
    struct NetObjectState
    {
        uint32_t object = 0u;
        std::array<float, 3> position{};
        int16_t health = 0;
    };

    // Where the Genes and enemies are after a frame's updates.
    struct NetSnapshot
    {
        uint32_t count = 0u;
        uint32_t frameCounter = 0u;
        uint32_t fallen = 0u;
        std::array<NetObjectState, 10> entries{};
    };
#pragma pack(pop)

    void installNetplay();
    [[nodiscard]] bool netplayOn();
    // Enemies take turns by the low 3 bits of the frame count, which has run a different time on each PC. The game has timers on the real
    // count (changing it breaks room loading), so what an enemy's update sees is the count plus this.
    [[nodiscard]] uint32_t netplayFrameCounterOffset();
    // True on the PC of the second player: there Gene 2 is the one the camera and HUD follow.
    [[nodiscard]] bool netplayIsSecondPlayer();
    // A room is about to load: waits for the other PC to reach it, and gives both the same random numbers. True if they are together.
    [[nodiscard]] bool netplayRoomStart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t room, int bossRushFight);
    // Once a frame: while not playing together, keeps the player told how the connection stands.
    void netplayFrame();
    // The second player's PC, once a frame: true once for each room the host has started and this PC must go to.
    [[nodiscard]] bool netplayHostMoved(uint32_t &room, int &bossRushFight);
    // The host's PC: the second player is in the game and waiting, and the two are not playing together yet.
    [[nodiscard]] bool netplayPartnerWaiting();
    // Both PCs are playing together in this room.
    [[nodiscard]] bool netplayTogether();
    // Before the game reads the pads, once a frame: waits for the other player's input, and puts each player's on their port.
    void netplayInputFrame(uint8_t *rdram);
    // The game reads port 2 from the controller after port 1 has been used, so its input goes in again before port 2 is used.
    void netplaySecondPort(uint8_t *rdram);
    // After the objects have updated. The host sends it; the second player's PC corrects any difference from it.
    void netplaySnapshot(const NetSnapshot &snapshot);
}
