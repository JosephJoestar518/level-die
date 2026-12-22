#pragma once

#include "ps2_runtime.h"

#include <filesystem>

namespace godhand
{
    // After installCheats (see boss_rush.cpp).
    void installBossRush(PS2Runtime &runtime, const std::filesystem::path &exeDir);
    // From the camera hook, once per gameplay frame.
    void bossRushFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    [[nodiscard]] bool bossRushActive();
    // Netplay. The number of the fight after the current one, or -1 outside a rush; the second player's PC starts the host's.
    [[nodiscard]] int bossRushNextFight();
    void bossRushFollowHost(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, int nextFight);
    // The arena with no enemies, for the two players' last fight (second_player.cpp).
    void bossRushArenaForTwo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);
    // The mod menu's switch (GODHAND_BOSS_RUSH_UNLOCK). Finishing the game unlocks it for good whatever this says.
    void setBossRushUnlocked(bool unlocked);
    // Above 0xFFFF: an arena battle (the low bits index the table at 0x3BE8B0). Goes now, also to the current room.
    void jumpToRoom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t room);
}
