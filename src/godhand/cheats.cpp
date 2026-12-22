// Options set by the launcher or the F10 screen in leveldie.ini [Runtime]. Cheats that only write game data live in
// cheats.pnach (PS2X_PNACH). The PS2 cheats below patch MIPS instructions, which do nothing here because the game runs as
// recompiled C++, so the same effect comes from wrapping the function:
// - GODHAND_CHEAT_HEALTH=1 (PS2 code: 0x12C290 subu -> nop). func_0012C0F8(a0 = character) subtracts the damage from the
//   health at +0x54A and starts the death when it reaches 0. Health is raised for the call, so no hit can be lethal,
//   and put back afterwards.
// - GODHAND_CHEAT_DOUBLE_GOD_HAND=1 (PS2 code: 0x1FC0BC delay slot -> ori v0,v0,1). cCoreSave_getCostumeNo returns with bit 0 set.
// - GODHAND_CHARACTER=<0..7>: cCoreSave_getCostumeNo returns this slot, without changing the save.
// GODHAND_FPS=60: the game's draw divisor at 0x747A09 (2 = 30 FPS, 1 = 60 FPS), from DevSeville's godhand60fps patch. Its
// other lines (sceGsResetGraph, sceGsSetDefDispEnv: progressive 480p) are instructions too and are not needed here.
#include "godhand/boss_rush.h"
#include "godhand/second_player.h"
#include "godhand/cheats.h"
#include "godhand/function_hooks.h"
#include "godhand/log.h"
#include "ps2_runtime_macros.h" // GPR_U32 / SET_GPR_U32
#include "ps2x/iop/iop_audio_options.h"
#include "runtime/gs/gs_aspect.h"
#include "runtime/ps2_async_vif.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_game_menu.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_pnach.h"
#include "runtime/ee_scheduler.h"

#include <algorithm>
#include <cmath>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace godhand
{
    namespace
    {
        constexpr uint32_t kDamage = 0x12C0F8u;
        constexpr uint32_t kGetCostumeNo = 0x1FC0A8u;
        constexpr uint32_t kHealthOffset = 0x54Au;
        constexpr uint16_t kSafeHealth = 0x7FFFu;
        constexpr const char *kSixtyFpsPatch = "patch=1,EE,00747A09,extended,00000001\n";

        constexpr uint32_t kMotionSeqStart = 0x2C7FD0u;
        constexpr uint32_t kMotionSeqEnd = 0x2C8AD8u;
        constexpr int kCostumes = 8; // the game's costume code handles slots 0..7

        // func_0030AC40 waits for the next frame with `while (vblanks < target) func_002B4BC0();`, about 72000 polls a
        // field that keep one core busy and the CPU hot. Each poll from there now also charges EE cycles, so the EE
        // reaches the vblank's cycle quickly and the scheduler sleeps until its real time (like an emulator's idle
        // loop skip). GODHAND_IDLE_SKIP=0 turns it off.
        // 60 FPS physics. The patch makes game logic run twice as often. moveMotion halves animation for that, but
        // cEmManage_GetSpeedRate does not: objects store its result at +0x5A8 and step by it (y += v * rate; v -= g * rate),
        // so launches reached the same height in half the time. Its result is halved here. Code that also passes that
        // rate to SetMotionStep gets it back, or moveMotion would halve those animations twice.
        // GODHAND_60_PHYSICS=0 turns this off.
        constexpr uint32_t kGetSpeedRate = 0x292F50u;
        constexpr uint32_t kSetMotionStep = 0x158288u;
        constexpr uint32_t kRateCallWindow = 0x100u; // the SetMotionStep call shortly after GetSpeedRate in the same function
        constexpr uint32_t kRateOffset = 0x5A8u;
        constexpr uint32_t kPlayerPointer = 0x747A94u; // Getplayer
        constexpr uint32_t kGlobalRate = 0x747A14u;
        constexpr uint32_t kEnemyManagerMain = 0x290250u;
        constexpr uint32_t kEnemyManager = 0x5864F0u;
        GuestFunction g_enemyManagerMain = nullptr;
        float g_halfEnemyRate = 0.5f;
        uint32_t guestWord(uint32_t address);
        GuestFunction g_getSpeedRate = nullptr;
        GuestFunction g_setMotionStep = nullptr;
        uint32_t g_rateCallReturn = 0u;
        float g_lastHalvedRate = 0.0f;

        void speedRateAt60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_rateCallReturn = GPR_U32(ctx, 31);
            g_getSpeedRate(rdram, ctx, runtime);
            ctx->f[0] *= 0.5f;
            g_lastHalvedRate = ctx->f[0];
        }

        void motionStepAt60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // A step taken from the halved rate, just read from GetSpeedRate or from the object's own +0x5A8.
            const float ownRate = *reinterpret_cast<const float *>(rdram + ((GPR_U32(ctx, 4) + kRateOffset) & 0x01FFFFFCu));
            const bool fromCall = GPR_U32(ctx, 31) - g_rateCallReturn < kRateCallWindow;
            const bool fromOwnRate = ctx->f[12] == ownRate && ctx->f[12] == g_halfEnemyRate;
            if (fromCall || fromOwnRate)
                ctx->f[12] *= 2.0f;
            g_setMotionStep(rdram, ctx, runtime);
        }

        // cEmManage_Main sets every enemy's rate without GetSpeedRate (manager +0x548 * 0x747A14). States that set a rate
        // of their own keep it unless it equals that value. Comparing makes this safe if Main skips a tick.
        void enemyManagerAt60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_enemyManagerMain(rdram, ctx, runtime);
            const auto floatAt = [rdram](uint32_t address) -> float & { return *reinterpret_cast<float *>(rdram + (address & 0x01FFFFFCu)); };
            const float fullRate = floatAt(kEnemyManager + 0x548u) * floatAt(kGlobalRate);
            g_halfEnemyRate = fullRate * 0.5f;
            uint32_t node = guestWord(kEnemyManager + 0x500u);
            for (uint32_t count = 0u; node != 0u && count < 64u; ++count, node = guestWord(node + 4u))
                if (const uint32_t fighter = guestWord(node + 8u))
                {
                    float &rate = floatAt(fighter + kRateOffset);
                    if (rate == fullRate)
                        rate = g_halfEnemyRate;
                }
        }

        // The rest of the godhand60fps patch: the game opens the display as progressive 480p instead of interlaced, which at
        // 60 updates a second shows lines of two different moments (it looks like tearing). The patch rewrites the
        // argument shifts of these two functions; the same values are passed here. GODHAND_60_PROGRESSIVE=0 turns it off.
        constexpr uint32_t kResetGraph = 0x3951F8u;
        constexpr uint32_t kSetDefDispEnv = 0x396570u;
        GuestFunction g_resetGraph = nullptr;
        GuestFunction g_setDefDispEnv = nullptr;

        void resetGraphProgressive(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            SET_GPR_U32(ctx, 5, 0u);     // non-interlaced
            SET_GPR_U32(ctx, 6, 0x50u);  // 480p
            SET_GPR_U32(ctx, 7, 1u);     // frame mode
            g_resetGraph(rdram, ctx, runtime);
        }

        void setDefDispEnvProgressive(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            SET_GPR_U32(ctx, 9, 0x10u);
            g_setDefDispEnv(rdram, ctx, runtime);
        }

        // GODHAND_WIDESCREEN=<display aspect> (1.778, 2.389): Trans_Clipmatrix_set builds the projection at 0x4A6940 every
        // frame; a smaller horizontal scale shows more at the sides of the same camera, for a picture stretched to that shape.
        constexpr uint32_t kClipMatrixSet = 0x1538F0u;
        constexpr uint32_t kProjectionMatrix = 0x4A6940u;
        GuestFunction g_clipMatrixSet = nullptr;
        float g_widescreenScale = 1.0f;

        void clipMatrixWide(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_clipMatrixSet(rdram, ctx, runtime);
            *reinterpret_cast<float *>(rdram + kProjectionMatrix) *= g_widescreenScale;
        }

        constexpr uint32_t kFrameDraw = 0x15FBA8u;
        constexpr uint32_t kFrameWaitPoll = 0x2B4BC0u;
        constexpr uint32_t kFrameWaitStart = 0x30AC40u;
        constexpr uint32_t kFrameWaitEnd = 0x30B090u;
        constexpr uint32_t kIdlePollCycles = 4096u; // about 14 us of EE time
        GuestFunction g_frameWaitPoll = nullptr;

        bool g_idleSkip = true, g_menuPause = true;

        void frameWaitPollWithSkip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t returnAddress = GPR_U32(ctx, 31);
            const bool inFrameWait = returnAddress >= kFrameWaitStart && returnAddress < kFrameWaitEnd;
            // The in-game menu pauses the game (the final steps; GODHAND_MENU_PAUSE=0 lets it run): while the menu is open the
            // main thread waits here, in the game's own wait for the next frame, so every task stops between two frames. The
            // last picture is shown again meanwhile (the menu is drawn at each present), as netplay's waits do. Afterwards the
            // runtime does not race to catch up: far behind, it re-anchors at the next vblank (EeScheduler::hostCatchUp).
            if (g_menuPause && inFrameWait && ps2x::menu::isOpen())
            {
                GH_INFO(Game, "menu: game paused");
                while (ps2x::menu::isOpen() && !runtime->isStopRequested())
                {
                    runtime->gs().vblank();
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                }
                GH_INFO(Game, "menu: game resumed");
            }
            g_frameWaitPoll(rdram, ctx, runtime);
            if (g_idleSkip && inFrameWait)
                runtime->eeCheckpointDue(kIdlePollCycles); // a due event unwinds in the dispatcher as after any call
        }

        // GODHAND_FRAME_AHEAD (default 1): the draw code (0x15FC10) waits in sceGsSyncPath (0x3950F8) until DMA, VIF1, VU1
        // and the GIF are idle before it sends the next frame, and with the VU thread that means waiting for all of the last
        // frame (about 7 ms of each 16 ms update in the Stage 2 alley fight). The VU thread copies what it is given and
        // keeps its order, so here only the frame before last must be finished: the last one is drawn while the game
        // builds the next. Every other caller, and every VU memory or register access (they sync themselves), is as before.
        constexpr uint32_t kSyncPath = 0x3950F8u, kDrawSyncReturn = 0x15FC44u;
        GuestFunction g_syncPath = nullptr;
        uint64_t g_lastFrameMark = 0u;
        void syncPathOneFrameAhead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            uint64_t mark = 0u;
            if (GPR_U32(ctx, 31) != kDrawSyncReturn || !ps2x::asyncvif::frameMark(runtime->memory(), mark))
            {
                g_syncPath(rdram, ctx, runtime);
                return;
            }
            ps2x::asyncvif::waitFrameMark(runtime->memory(), g_lastFrameMark);
            g_lastFrameMark = mark;
            SET_GPR_U64(ctx, 2, 0u);
            ctx->pc = GPR_U32(ctx, 31);
        }

        // GODHAND_MOTION_LOG=<file> (diagnostic): at every vblank, the position of each enemy (cEmManage list at +0x500: node
        // +4 next, +8 fighter; position pointer at fighter +0xF0), to compare physics between frame rates.
        uint8_t *g_rdram = nullptr;
        FILE *g_motionLog = nullptr;
        uint64_t g_motionField = 0u;
        constexpr uint32_t kFighterDumpBytes = 0x2000u;
        FILE *g_motionDump = nullptr;
        std::unordered_map<uint32_t, float> g_previousY;
        uint32_t g_dumpFighter = 0u, g_dumpLeft = 0u, g_dumpsDone = 0u;

        uint32_t guestWord(uint32_t address)
        {
            return *reinterpret_cast<uint32_t *>(g_rdram + (address & 0x01FFFFFCu));
        }

        void logFighter(uint32_t fighter)
        {
            const uint32_t pointer = guestWord(fighter + 0xF0u);
            if ((pointer & 0x01FFFFFFu) < 0x100000u)
                return;
            const auto *position = reinterpret_cast<const float *>(g_rdram + (pointer & 0x01FFFFFCu));
            const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            std::fprintf(g_motionLog, "%llu %x %.3f %.3f %.3f %.4f\n", static_cast<unsigned long long>(g_motionField), fighter, position[0], position[1], position[2], seconds);
            // GODHAND_MOTION_DUMP=<file>: when a fighter starts rising, its whole structure for the next ticks, to find the
            // fields that hold its velocity.
            if (!g_motionDump)
                return;
            float &previous = g_previousY[fighter];
            const bool rising = position[1] - previous > 0.02f && previous < 0.2f;
            previous = position[1];
            if (g_dumpLeft == 0u && rising && g_dumpsDone < 40u)
            {
                g_dumpFighter = fighter;
                g_dumpLeft = 90u;
                ++g_dumpsDone;
            }
            if (g_dumpLeft != 0u && fighter == g_dumpFighter)
            {
                --g_dumpLeft;
                const uint32_t header[2] = {static_cast<uint32_t>(g_motionField), fighter};
                std::fwrite(header, sizeof(header), 1u, g_motionDump);
                std::fwrite(&position[1], sizeof(float), 1u, g_motionDump);
                std::fwrite(g_rdram + (fighter & 0x01FFFFFCu), kFighterDumpBytes, 1u, g_motionDump);
            }
        }

        void logMotion()
        {
            ++g_motionField;
            uint32_t node = guestWord(kEnemyManager + 0x500u);
            for (uint32_t count = 0u; node != 0u && count < 64u; ++count, node = guestWord(node + 4u))
                if (const uint32_t fighter = guestWord(node + 8u))
                    logFighter(fighter);
            if (const uint32_t player = guestWord(kPlayerPointer))
                logFighter(player);
            if (g_motionField % 120u == 0u)
                std::fflush(g_motionLog);
        }

        int g_character = -1;
        bool g_doubleGodHand = false;
        bool g_cheatHealth = false;
        GuestFunction g_damage = nullptr;
        GuestFunction g_getCostumeNo = nullptr;
        // The call can be left half-way when the game switches threads; it then finishes with the raised health.
        uint32_t g_lastCharacter = 0u;
        uint16_t g_lastHealth = 0u;

        bool flag(const char *name)
        {
            const char *value = std::getenv(name);
            return value && *value && *value != '0';
        }

        uint16_t *healthOf(uint8_t *rdram, uint32_t character)
        {
            return reinterpret_cast<uint16_t *>(rdram + ((character + kHealthOffset) & 0x01FFFFFEu));
        }

        void damageWithoutLoss(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!g_cheatHealth)
            {
                g_damage(rdram, ctx, runtime);
                return;
            }
            const uint32_t character = GPR_U32(ctx, 4);
            uint16_t *health = healthOf(rdram, character);
            const uint16_t before = *health;
            g_lastCharacter = character;
            g_lastHealth = before;
            *health = kSafeHealth;
            g_damage(rdram, ctx, runtime);
            *health = before;
        }

        // GODHAND_CHEAT_KNOCKOUTS: 2 = an enemy hit (its health down since the last field, above 0) is left at 1, so the
        // next hit finishes it the game's way, money and all; 1 = it goes to 0 at once and goes down, but drops no money
        // (the game pays from the finishing hit). The enemies' hits do not go through func_0012C0F8 (Infinite health's),
        // so this watches their health (enemy manager list: next +4, fighter +8) at each field instead.
        int g_knockouts = 0;
        std::unordered_map<uint32_t, uint16_t> g_enemyHealth;

        void knockoutsFrame()
        {
            if (g_knockouts == 0)
            {
                g_enemyHealth.clear();
                return;
            }
            std::unordered_map<uint32_t, uint16_t> seen;
            uint32_t node = guestWord(kEnemyManager + 0x500u);
            for (uint32_t count = 0u; node != 0u && count < 64u; ++count, node = guestWord(node + 4u))
                if (const uint32_t fighter = guestWord(node + 8u))
                {
                    uint16_t *health = healthOf(g_rdram, fighter);
                    const auto it = g_enemyHealth.find(fighter);
                    const uint16_t floor = g_knockouts == 1 ? 0u : 1u;
                    if (it != g_enemyHealth.end() && *health < it->second && *health > floor)
                        *health = floor;
                    seen[fighter] = *health;
                }
            g_enemyHealth = std::move(seen);
        }

        // GODHAND_CHEAT_DOUBLE_MONEY=1: money picked up counts twice. At each field a rise of the money (0x5686F0, the
        // value Infinite gold holds) is added once more, up to 999,999. Only in gameplay rooms, and not a rise above
        // 50,000 at once (a save loaded or a casino payout), so only what is picked up is doubled.
        bool g_doubleMoney = false;
        uint32_t g_lastMoney = 0xFFFFFFFFu; // none yet

        void doubleMoneyFrame()
        {
            constexpr uint32_t kMoney = 0x5686F0u, kMoneyMax = 999999u, kRiseLimit = 50000u;
            constexpr uint32_t kCurrentRoom = 0x747A50u, kFirstGameplayRoom = 0x40u;
            uint32_t &money = *reinterpret_cast<uint32_t *>(g_rdram + kMoney);
            const bool gameplay = guestWord(kCurrentRoom) >= kFirstGameplayRoom;
            if (g_doubleMoney && gameplay && g_lastMoney != 0xFFFFFFFFu && money > g_lastMoney && money - g_lastMoney <= kRiseLimit)
                money = std::min(money + (money - g_lastMoney), kMoneyMax);
            g_lastMoney = gameplay ? money : 0xFFFFFFFFu;
        }

        void restoreHealthAfterSwitch()
        {
            if (g_lastCharacter == 0u || !g_cheatHealth)
                return;
            uint16_t *health = healthOf(g_rdram, g_lastCharacter);
            if (*health >= 0x4000u)
                *health = g_lastHealth;
        }

        // GODHAND_CHARACTER_P2=<0..7> (final steps, launcher: a costume per player): the second Gene's costume. The game asks
        // with its player global (0x747A94) pointing at the Gene it is working on (second_player.cpp swaps it for his
        // setup and updates), so the answer goes by that.
        int g_secondCharacter = -1;

        void costumeOverride(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t returnAddress = GPR_U32(ctx, 31);
            g_getCostumeNo(rdram, ctx, runtime);
            const uint32_t second = secondPlayerObject();
            const bool forSecond = second != 0u && guestWord(0x747A94u) == second;
            // GODHAND_COSTUME_LOG=1 (study): each place that asks, once per Gene.
            static const bool costumeLog = flag("GODHAND_COSTUME_LOG");
            if (costumeLog)
            {
                static std::unordered_map<uint64_t, bool> seen;
                if (!seen[(static_cast<uint64_t>(returnAddress) << 1) | (forSecond ? 1u : 0u)])
                {
                    seen[(static_cast<uint64_t>(returnAddress) << 1) | (forSecond ? 1u : 0u)] = true;
                    GH_INFO(Game, "costume asked from " << std::hex << returnAddress << " for the " << (forSecond ? "second" : "first") << " Gene");
                }
            }
            // Motion_seq_ctr picks animations by costume: it keeps the real value, so a chosen character moves like Gene.
            if (returnAddress >= kMotionSeqStart && returnAddress < kMotionSeqEnd)
                return;
            const int character = forSecond && g_secondCharacter >= 0 ? g_secondCharacter : g_character;
            if (character >= 0)
                SET_GPR_U32(ctx, 2, static_cast<uint32_t>(character));
            if (g_doubleGodHand)
                SET_GPR_U32(ctx, 2, GPR_U32(ctx, 2) | 1u);
        }

        // GODHAND_CAMERA_ZOOM=<percent>: the gameplay camera (cPlCamera, vtable at +0x35C) sits that much farther from what it
        // looks at. cCamera_calcViewMatrix builds the view from the eye (+0x210) and target (+0x200); for that call the eye
        // moves back horizontally (x, z), keeping its height so it cannot go through the floor. The game's own eye is
        // restored afterwards, so its camera logic and cutscene cameras are unchanged. Seeing more around Gene with the
        // normal field of view avoids the stray polygons of GODHAND_WIDESCREEN and keeps models out of the near fade.
        constexpr uint32_t kCalcViewMatrix = 0x138648u;
        constexpr uint32_t kPlCameraVtable = 0x41DBB0u;
        // 120 FPS: gameplay while the player's camera is in use and no other camera (cutscenes, the credits) is.
        uint32_t g_fieldsSinceGameplayCamera = 1000u, g_fieldsSinceOtherCamera = 1000u;
        GuestFunction g_calcViewMatrix = nullptr;
        float g_cameraZoom = 1.0f;
        float g_viewSqueeze = 1.0f;

        // GODHAND_ROOM_TOUR=<seconds>:<hex room>,<hex room>... (diagnostic, off by default): jumps through the rooms with
        // cScenario_beginRoomJumpForce and logs the enemies alive shortly before leaving each one, to find the boss rooms.
        std::vector<uint32_t> g_tourRooms;
        size_t g_tourNext = 0u;
        int g_tourSeconds = 0;
        bool g_tourLogged = true;
        std::chrono::steady_clock::time_point g_tourLast{};

        void logTourEnemies()
        {
            uint32_t node = guestWord(kEnemyManager + 0x500u);
            for (uint32_t count = 0u; node != 0u && count < 64u; ++count, node = guestWord(node + 4u))
                if (const uint32_t fighter = guestWord(node + 8u))
                {
                    const uint16_t health = *reinterpret_cast<const uint16_t *>(g_rdram + ((fighter + kHealthOffset) & 0x01FFFFFEu));
                    const uint16_t type = *reinterpret_cast<const uint16_t *>(g_rdram + ((fighter + 0x2FEu) & 0x01FFFFFEu));
                    GH_INFO(Game, "room tour: enemy type 0x" << std::hex << type << std::dec << " health " << health);
                }
        }

        void stepRoomTour(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (const uint32_t player = guestWord(kPlayerPointer))
                *healthOf(rdram, player) = 120u; // nothing may end the survey
            const auto now = std::chrono::steady_clock::now();
            const auto since = std::chrono::duration_cast<std::chrono::seconds>(now - g_tourLast).count();
            if (!g_tourLogged && since >= g_tourSeconds - 2)
            {
                g_tourLogged = true;
                logTourEnemies();
            }
            if (since < g_tourSeconds || g_tourNext >= g_tourRooms.size())
                return;
            const uint32_t room = g_tourRooms[g_tourNext++];
            g_tourLast = now;
            g_tourLogged = false;
            jumpToRoom(rdram, ctx, runtime, room);
        }

        // GODHAND_ROOM_WALK=<hex room> (test, off by default): walks to that room through the rooms' own doors, so Gene
        // arrives at the real entrance of each (a forced jump to a room alone puts him at 0,0,0, out of bounds). In each
        // room, 2 s into gameplay, its door table (cDoor_getJumpData's: SearchData(room data, "<table name>"), 20-byte
        // entries: x, y, z in 1/100, the facing, the target room at +8) gives the door to the target, or else to the
        // next room number up; the forced jump then gets that door's position, facing and room.
        uint32_t g_walkGoal = 0u;
        std::chrono::steady_clock::time_point g_walkSince{};
        uint32_t g_walkRoom = 0u;
        std::vector<uint32_t> g_walkVisited;

        void stepRoomWalk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            constexpr uint32_t kCurrentRoom = 0x747A50u, kRoomData = 0x7474A0u + 0x5ACu, kTableName = 0x42C768u;
            constexpr uint32_t kSearchData = 0x31CCF0u, kRoomJumpForce = 0x2C4578u;
            const uint32_t room = guestWord(kCurrentRoom) & 0xFFFFu;
            const auto now = std::chrono::steady_clock::now();
            if (room != g_walkRoom)
            {
                g_walkRoom = room;
                g_walkSince = now;
                if (room >= 0x40u && std::find(g_walkVisited.begin(), g_walkVisited.end(), room) == g_walkVisited.end())
                {
                    g_walkVisited.push_back(room);
                    GH_INFO(Game, "room walk: room " << std::dec << g_walkVisited.size() << " of the walk is 0x" << std::hex << room);
                }
                return;
            }
            if (room < 0x40u) // the title and menus have no doors
                return;
            if (room == g_walkGoal && now - g_walkSince >= std::chrono::seconds(2))
            {
                // GODHAND_ROOM_WALK_TO_DOOR=1 (test): in the goal room, slides Gene toward its first door out, stopping
                // 1.5 short, so a scene set off near that door plays (Olivia's flashback before the Stage 2 boss).
                static const bool toDoor = [] { const char *v = std::getenv("GODHAND_ROOM_WALK_TO_DOOR"); return v && *v == '1'; }();
                const uint32_t player = guestWord(0x747A94u);
                const uint32_t posAt = player ? guestWord(player + 0xF0u) : 0u;
                if (!toDoor || posAt == 0u)
                    return;
                static float door[3] = {0.0f, 0.0f, 0.0f};
                static uint32_t doorRoom = 0u;
                if (doorRoom != room)
                {
                    const R5900Context kept = *ctx;
                    SET_GPR_U32(ctx, 4, guestWord(kRoomData));
                    SET_GPR_U32(ctx, 5, kTableName);
                    SET_GPR_U32(ctx, 6, 0u);
                    runtime->lookupFunction(kSearchData)(rdram, ctx, runtime);
                    const uint32_t table = GPR_U32(ctx, 2);
                    *ctx = kept;
                    for (uint32_t i = 0u; table && i < guestWord(table) && i < 64u; ++i)
                    {
                        const uint32_t entry = table + 4u + i * 0x14u;
                        const auto *e = reinterpret_cast<const int16_t *>(rdram + (entry & 0x01FFFFFFu));
                        if (static_cast<uint16_t>(e[4]) != room)
                        {
                            door[0] = e[0] * 0.01f, door[1] = e[1] * 0.01f, door[2] = e[2] * 0.01f;
                            GH_INFO(Game, "room walk: heading for door " << std::dec << i << " at " << door[0] << " " << door[1] << " " << door[2]);
                            break;
                        }
                    }
                    doorRoom = room;
                }
                auto *pos = reinterpret_cast<float *>(rdram + (posAt & 0x01FFFFFCu));
                const float dx = door[0] - pos[0], dz = door[2] - pos[2], d = std::sqrt(dx * dx + dz * dz);
                if (d > 1.5f)
                {
                    const float step = std::min(0.08f, d - 1.5f) / d;
                    pos[0] += dx * step, pos[2] += dz * step;
                }
                return;
            }
            if (room == g_walkGoal || now - g_walkSince < std::chrono::seconds(2))
                return;
            const R5900Context saved = *ctx;
            SET_GPR_U32(ctx, 4, guestWord(kRoomData));
            SET_GPR_U32(ctx, 5, kTableName);
            SET_GPR_U32(ctx, 6, 0u);
            runtime->lookupFunction(kSearchData)(rdram, ctx, runtime);
            const uint32_t table = GPR_U32(ctx, 2);
            *ctx = saved;
            g_walkSince = now + std::chrono::seconds(30); // one try per room; a jump resets it
            if (table == 0u)
            {
                GH_WARN(Game, "room walk: room 0x" << std::hex << room << " has no door table");
                return;
            }
            const uint32_t count = guestWord(table);
            int pick = -1;
            uint32_t pickRoom = 0u;
            std::string doors;
            for (uint32_t i = 0u; i < count && i < 64u; ++i)
            {
                const uint32_t entry = table + 4u + i * 0x14u;
                const uint32_t target = *reinterpret_cast<const uint16_t *>(rdram + ((entry + 8u) & 0x01FFFFFFu));
                doors += " " + std::to_string(i) + "->" + [&] { char t[8]; std::snprintf(t, sizeof(t), "%x", target); return std::string(t); }();
                // The goal if a door leads there; else the first door to a room not visited yet (room numbers do not
                // follow the stage's order: Stage 2 starts in 0x204, whose way on is 0x201).
                const bool fresh = target != room && std::find(g_walkVisited.begin(), g_walkVisited.end(), target) == g_walkVisited.end();
                const bool better = target == g_walkGoal || (pick < 0 && fresh);
                if (better)
                    pick = static_cast<int>(i), pickRoom = target;
            }
            GH_INFO(Game, "room walk: in 0x" << std::hex << room << ", doors:" << doors);
            if (pick < 0)
            {
                GH_WARN(Game, "room walk: no door toward 0x" << std::hex << g_walkGoal);
                return;
            }
            // The game's own door jump (cScenario_beginRoomJump: door number, then the bytes kept at +0x17, +0x18 and +0x3A
            // of the jump, here 0, 0 and 1 = go now, as the forced jump has them): it also takes the door's spawn byte
            // (+0xA), which the forced jump leaves at 0xFF and which put Gene inside a wall in 0x205.
            constexpr uint32_t kRoomJumpByDoor = 0x2C4510u;
            SET_GPR_U32(ctx, 5, static_cast<uint32_t>(pick));
            SET_GPR_U32(ctx, 6, 0u);
            SET_GPR_U32(ctx, 7, 0u);
            SET_GPR_U32(ctx, 8, 1u);
            GH_INFO(Game, "room walk: door " << std::dec << pick << " to 0x" << std::hex << pickRoom);
            runtime->lookupFunction(kRoomJumpByDoor)(rdram, ctx, runtime);
            *ctx = saved;
            (void)kRoomJumpForce;
        }

        // GODHAND_ID_LOG=1 also dumps each message once as 16-bit font codes.
        GuestFunction g_setBodyData = nullptr;
        void setBodyDataLogged(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static std::unordered_map<uint32_t, bool> seen;
            const uint32_t text = GPR_U32(ctx, 5);
            if (text != 0u && !seen[text])
            {
                seen[text] = true;
                char line[900];
                int used = std::snprintf(line, sizeof(line), "message at %x:", text);
                for (uint32_t offset = 0u; offset < 120u && used < 880; offset += 2u)
                    used += std::snprintf(line + used, sizeof(line) - used, " %04x", *reinterpret_cast<const uint16_t *>(rdram + ((text + offset) & 0x01FFFFFEu)));
                GH_INFO(Game, line);
            }
            g_setBodyData(rdram, ctx, runtime);
        }

        void calcViewMatrixZoomed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t camera = GPR_U32(ctx, 4);
            if (guestWord(camera + 0x35Cu) == kPlCameraVtable)
                g_fieldsSinceGameplayCamera = 0u;
            else
                g_fieldsSinceOtherCamera = 0u;
            auto *target = reinterpret_cast<float *>(rdram + ((camera + 0x200u) & 0x01FFFFFCu));
            auto *eye = reinterpret_cast<float *>(rdram + ((camera + 0x210u) & 0x01FFFFFCu));
            const bool gameplay = guestWord(camera + 0x35Cu) == kPlCameraVtable && g_cameraZoom != 1.0f;
            const float eyeX = eye[0], eyeZ = eye[2];
            const float keptTarget[3] = {target[0], target[1], target[2]}, keptEye[3] = {eye[0], eye[1], eye[2]};
            const bool otherView = guestWord(camera + 0x35Cu) == kPlCameraVtable && secondPlayerView(target, eye);
            if (gameplay && !otherView)
            {
                eye[0] = target[0] + (eyeX - target[0]) * g_cameraZoom;
                eye[2] = target[2] + (eyeZ - target[2]) * g_cameraZoom;
            }
            g_calcViewMatrix(rdram, ctx, runtime);
            if (g_walkGoal != 0u && guestWord(camera + 0x35Cu) == kPlCameraVtable)
                stepRoomWalk(rdram, ctx, runtime);
            if (!g_tourRooms.empty() && guestWord(camera + 0x35Cu) == kPlCameraVtable)
                stepRoomTour(rdram, ctx, runtime);
            if (guestWord(camera + 0x35Cu) == kPlCameraVtable)
                secondPlayerFrame(rdram, ctx, runtime);
            if (bossRushActive() && guestWord(camera + 0x35Cu) == kPlCameraVtable)
                bossRushFrame(rdram, ctx, runtime);
            if (gameplay && !otherView)
            {
                eye[0] = eyeX;
                eye[2] = eyeZ;
            }
            if (otherView)
            {
                std::copy(keptTarget, keptTarget + 3, target);
                std::copy(keptEye, keptEye + 3, eye);
            }
            // GODHAND_ANAMORPHIC=<display aspect>: squeeze view-space x, so what the stretched picture widens again keeps
            // its shape and more of the world fits. The view matrix (+0x140) feeds culling, clipping and projection alike,
            // so they all agree. Only drawing changes: physics and hitboxes use world space.
            if (g_viewSqueeze != 1.0f)
            {
                auto *view = reinterpret_cast<float *>(rdram + ((camera + 0x140u) & 0x01FFFFFCu));
                for (int column = 0; column < 4; ++column)
                    view[column * 4] *= g_viewSqueeze;
            }
        }

        // GODHAND_HUD_ASPECT=<display aspect>: keeps the gameplay HUD its original shape when the picture is stretched
        // (PS2X_PCSX2_STRETCH). Stretching widens everything by aspect / (4/3), so each HUD piece is first narrowed by the
        // inverse towards its nearest screen edge (the screen is 512 wide here). All pieces go through cIDBase_trans, which
        // draws them by type with x at +0x50 and x scale at +0x58. Only pieces from the callers that draw the gameplay HUD
        // change (skull and bars, radar, gold counter); menus use other callers and stay centred.
        // Exact callers, because the pause screens and the map draw from nearby addresses and must stay as they are.
        constexpr uint32_t kHudCallers[] = {0x143134u, 0x143404u, 0x14340Cu, 0x1439E0u, 0x143A4Cu, 0x144658u, 0x144A50u, 0x144A70u, 0x144A8Cu};
        constexpr float kHudWidth = 512.0f;
        constexpr uint32_t kIdTrans = 0x2AAC28u;
        constexpr uint32_t kIdPieces[] = {0x2AAEF0u, 0x2AAFF0u, 0x2AB0B8u, 0x2AB2A0u}; // texture, sprite, text, icon
        GuestFunction g_idTrans = nullptr;
        GuestFunction g_idPiece[4] = {};
        float g_hudNarrow = 1.0f;
        // GODHAND_HUD_AREA=<aspect> ([Video] HudArea, final steps item 8): the HUD pinned to the edges of a box of that shape in
        // the middle of the picture instead of the screen's edges (1.333: where the PS2 has it; 1.778: a 16:9 box on a 21:9
        // screen). g_hudInset is how far in that box's edges are, in the HUD's 512 units; 0 = the screen's edges.
        float g_hudInset = 0.0f;
        bool g_hudCaller = false;

        // A HUD x pinned to the nearer edge (of the screen, or of the HudArea box), narrowed back to its shape.
        float hudLeftX(float x) { return g_hudInset + x * g_hudNarrow; }
        float hudRightX(float x) { return kHudWidth - g_hudInset - (kHudWidth - x) * g_hudNarrow; }

        template <int Type>
        void idPieceNarrowed(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // GODHAND_ID_LOG=1 (diagnostic): dumps each menu piece once, per room.
            static const bool idLog = flag("GODHAND_ID_LOG");
            if (idLog)
            {
                static std::unordered_map<uint64_t, bool> seen;
                constexpr int kRegister = Type <= 1 ? 6 : 5;
                const uint32_t piece = GPR_U32(ctx, kRegister);
                const uint64_t key = (static_cast<uint64_t>(guestWord(0x747A50u) & 0xFFFFu) << 32) | piece;
                if (!seen[key])
                {
                    seen[key] = true;
                    char line[400];
                    int used = std::snprintf(line, sizeof(line), "id piece room %x type %d at %x:", guestWord(0x747A50u) & 0xFFFFu, Type, piece);
                    for (uint32_t offset = 0x28u; offset < 0x98u && used < 380; offset += 4u)
                        used += std::snprintf(line + used, sizeof(line) - used, " %08x", guestWord(piece + offset));
                    GH_INFO(Game, line);
                }
            }
            if (!g_hudCaller)
            {
                g_idPiece[Type](rdram, ctx, runtime);
                return;
            }
            constexpr int entryRegister = Type <= 1 ? 6 : 5; // the piece: a2 for textures and sprites, a1 for text and icons
            const uint32_t entry = GPR_U32(ctx, entryRegister);
            float &x = *reinterpret_cast<float *>(rdram + ((entry + 0x50u) & 0x01FFFFFCu));
            float &scaleX = *reinterpret_cast<float *>(rdram + ((entry + 0x58u) & 0x01FFFFFCu));
            // Full-screen overlays stay as they are.
            if (*reinterpret_cast<float *>(rdram + ((entry + 0x68u) & 0x01FFFFFCu)) * scaleX >= 200.0f)
            {
                g_idPiece[Type](rdram, ctx, runtime);
                return;
            }
            const float originalX = x, originalScale = scaleX;
            x = x < kHudWidth * 0.5f ? hudLeftX(x) : hudRightX(x);
            scaleX *= g_hudNarrow;
            // Sprites are digit strings: each digit advances by its width plus the spacing at +0x70, which narrows with it.
            float &spacing = *reinterpret_cast<float *>(rdram + ((entry + 0x70u) & 0x01FFFFFCu));
            const float originalSpacing = spacing;
            if (Type == 1)
                spacing *= g_hudNarrow;
            g_idPiece[Type](rdram, ctx, runtime);
            x = originalX;
            scaleX = originalScale;
            spacing = originalSpacing;
        }

        // The radar's enemy dots skip those pieces: func_00144368 passes four corners (x at a0 + i * 0x10) to
        // Gp_draw_polyFT4, so they get the same change when called from there.
        constexpr uint32_t kDrawPolyFT4 = 0x15BCF0u;
        constexpr uint32_t kRadarDotReturn = 0x144988u;
        GuestFunction g_drawPolyFT4 = nullptr;

        void drawPolyFT4Hud(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kRadarDotReturn)
            {
                const uint32_t corners = GPR_U32(ctx, 4);
                for (uint32_t i = 0u; i < 4u; ++i)
                {
                    float &x = *reinterpret_cast<float *>(rdram + ((corners + i * 0x10u) & 0x01FFFFFCu));
                    x = hudRightX(x);
                }
            }
            g_drawPolyFT4(rdram, ctx, runtime);
        }

        // The Level Die gauge fill is a fan of a3 points (x at a0 + i * 0x10) that func_001430E8 draws around the skull.
        constexpr uint32_t kDrawFan = 0x15C410u;
        constexpr uint32_t kLevelGaugeReturn = 0x1433DCu;
        GuestFunction g_drawFan = nullptr;

        void drawFanHud(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 31) == kLevelGaugeReturn)
            {
                const uint32_t points = GPR_U32(ctx, 4);
                const uint32_t count = GPR_U32(ctx, 7);
                for (uint32_t i = 0u; i < count; ++i)
                {
                    float &x = *reinterpret_cast<float *>(rdram + ((points + i * 0x10u) & 0x01FFFFFCu));
                    x = hudLeftX(x);
                }
            }
            g_drawFan(rdram, ctx, runtime);
        }

        void idTransHud(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t caller = GPR_U32(ctx, 31);
            g_hudCaller = std::find(std::begin(kHudCallers), std::end(kHudCallers), caller) != std::end(kHudCallers);
            g_idTrans(rdram, ctx, runtime);
        }

        // The game fades some models close to the camera: cModel_Trans sets the alpha byte +0x2BC from the depth and the
        // model's near distance +0x2B8 (cubic, down to invisible, when flag 0x40000000 of +0x254 is on). Materials that use
        // model alpha show the scene through (user, 2026-11-03: "a few big enemies are transparent"). It is the game's own
        // behaviour at any frame rate, so it is an option: GODHAND_NO_NEAR_FADE=1 keeps those models solid (launcher).
        // GODHAND_NEAR_FADE_LOG=1 counts faded models (for testing, also with the option off).
        constexpr uint32_t kModelTrans = 0x14A3E8u;
        GuestFunction g_modelTrans = nullptr;
        bool g_noNearFade = false;
        bool g_nearFadeLog = false;

        void modelTransNearFade(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t model = GPR_U32(ctx, 4);
            uint8_t &alpha = rdram[(model + 0x2BCu) & 0x01FFFFFFu];
            if (g_nearFadeLog)
            {
                static uint64_t calls = 0u, faded = 0u;
                static uint32_t lowest = 255u;
                ++calls;
                if (alpha < 255u)
                {
                    ++faded;
                    lowest = std::min<uint32_t>(lowest, alpha);
                }
                if ((calls & 0x3FFFu) == 0u)
                {
                    std::fprintf(stderr, "[near-fade] %llu draws, %llu faded, lowest alpha %u\n", static_cast<unsigned long long>(calls),
                                 static_cast<unsigned long long>(faded), lowest);
                    faded = 0u;
                    lowest = 255u;
                }
            }
            if (g_noNearFade)
            {
                *reinterpret_cast<float *>(rdram + ((model + 0x2B8u) & 0x01FFFFFCu)) = 0.0f; // the fade is skipped when this is 0
                alpha = 255u;
            }
            g_modelTrans(rdram, ctx, runtime);
            // GODHAND_NEAR_FADE_LOG=2 (study): each faded model's alpha after the call, 600 lines from second 70.
            static const bool alphaLog = [] { const char *v = std::getenv("GODHAND_NEAR_FADE_LOG"); return v && *v == '2'; }();
            if (alphaLog && alpha < 255u)
            {
                static const auto start = std::chrono::steady_clock::now();
                static uint32_t lines = 0u;
                if (std::chrono::steady_clock::now() - start > std::chrono::seconds(70) && lines++ < 600u)
                    std::fprintf(stderr, "[near-fade] model %08x alpha %u near %.2f\n", model, alpha,
                                 *reinterpret_cast<const float *>(rdram + ((model + 0x2B8u) & 0x01FFFFFCu)));
            }
        }

        // 60 FPS effects. The effect engine (emitters and Esp sprites, stepped by MoveEffect) advances once per logic tick,
        // and the patch doubles the ticks, so effects played at twice the speed: the aura burst of God Hand and hit
        // impacts were over almost at once (user, 2026-11-03: "missing"). At 60 FPS it steps every other tick, the timing
        // of the 30 FPS game. GODHAND_60_EFFECTS=0 turns this off.
        constexpr uint32_t kMoveEffect = 0x30F228u;
        constexpr uint32_t kDrawDivisor = 0x747A09u;
        GuestFunction g_moveEffect = nullptr;
        bool g_effectsFix = true;
        uint32_t g_ticksPerEffectStep = 2u; // 4 at 120 FPS
        uint32_t g_effectTick = 0u;

        // The default (GODHAND_60_EFFECTS=1; 3 = the old way above): every tick instead, with the effects' speed (0x741DC0, which the effect code multiplies
        // with the game's step; MoveEffect puts it back to 1 after its calls) divided by the ticks per step. The effect
        // code builds what it draws while it steps, so a skipped step left the effects out of that frame (2026-11-30:
        // the fire flickered).
        uint32_t g_effectsMode = 2u;
        constexpr uint32_t kEffectSpeed = 0x741DC0u;

        void moveEffectAt60(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const bool fast = g_effectsFix && rdram[kDrawDivisor] == 1u;
            if (fast && g_effectsMode == 2u)
            {
                float &speed = *reinterpret_cast<float *>(rdram + kEffectSpeed);
                speed /= static_cast<float>(g_ticksPerEffectStep);
                g_moveEffect(rdram, ctx, runtime);
                return;
            }
            g_effectTick = fast ? (g_effectTick + 1u) % g_ticksPerEffectStep : 0u;
            if (g_effectTick != 0u)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_moveEffect(rdram, ctx, runtime);
        }

        // 120 FPS (experimental), in gameplay only: cutscenes, the credits and kill cameras run as the 60 FPS mode, since they keep
        // time with the sound. g_at120 is true while fields come twice as often.
        bool g_at120 = false;

        // GODHAND_120_FALLBACK (default 1): at 120 each update moves the game half as far, so an update that needs two fields
        // plays at half speed (user, 2026-11-20: "why is this 120 fps build running in slow motion?"). When 3 of the last 8
        // drawn frames took two or three fields, the game goes back to 60 at normal speed and tries 120 again after a hold:
        // 3 s, doubled after each failed try up to 30 s, back to 3 s once 120 has held for 20 s. 0: the old behaviour.
        bool g_fallback120 = true;
        std::atomic<uint32_t> g_framesDrawn{0u}; // Trans (kFrameDraw) calls
        struct Fallback120
        {
            uint32_t lastDrawn = 0u, fields = 0u;
            uint8_t history = 0u; // one bit per drawn frame: it took 2 or 3 fields
            int holdSeconds = 3;
            std::chrono::steady_clock::time_point holdUntil{}, at120Since{};
            std::chrono::steady_clock::time_point windowStart{}; // the real-time check, every quarter second
            uint32_t windowDrawn = 0u;
        } g_fallback;
        // Fewer drawn frames a second than this at 120 is slow motion. Fields alone missed it once the game ran a frame
        // ahead (GODHAND_FRAME_AHEAD): the fields then slowed with the game (80 a second), so each frame still took one.
        constexpr double kMin120Rate = 108.0;

        // Called once per field; false while 120 is on hold.
        bool fallback120Allows(bool at120)
        {
            if (!g_fallback120)
                return true;
            Fallback120 &f = g_fallback;
            const auto now = std::chrono::steady_clock::now();
            if (now < f.holdUntil)
                return false;
            const uint32_t drawn = g_framesDrawn.load(std::memory_order_relaxed);
            if (!at120)
            {
                f = Fallback120{drawn, 0u, 0u, f.holdSeconds, f.holdUntil, now, now, drawn};
                return true;
            }
            bool slow = false;
            if (const double seconds = std::chrono::duration<double>(now - f.windowStart).count(); seconds >= 0.25)
            {
                // not in the first half second at 120: the frames of the switch still come at the old rate
                slow = now - f.at120Since >= std::chrono::milliseconds(500) && (drawn - f.windowDrawn) / seconds < kMin120Rate;
                f.windowStart = now;
                f.windowDrawn = drawn;
            }
            ++f.fields;
            if (!slow)
            {
                if (drawn == f.lastDrawn)
                    return true;
                f.lastDrawn = drawn;
                if (f.fields <= 3u) // 4 or more: a load or a one-off hitch, not the steady cost
                    f.history = static_cast<uint8_t>((f.history << 1) | (f.fields >= 2u ? 1u : 0u));
                f.fields = 0u;
                if (std::popcount(f.history) < 3)
                    return true;
            }
            if (now - f.at120Since > std::chrono::seconds(20))
                f.holdSeconds = 3;
            f.holdUntil = now + std::chrono::seconds(f.holdSeconds);
            GH_INFO(Game, "120 FPS can't keep up here: 60 FPS for " << f.holdSeconds << " s");
            f.holdSeconds = std::min(f.holdSeconds * 2, 30);
            f.history = 0u;
            return false;
        }

        // setMotionInfo (0x157568) turns a new motion's blend length (a3, in frames) into ticks, doubled at 60 FPS. At 120 it is
        // doubled once more here, or every move snaps into the next one.
        constexpr uint32_t kSetMotionInfo = 0x157568u;
        GuestFunction g_setMotionInfo = nullptr;
        void motionInfoAt120(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const int32_t blend = static_cast<int32_t>(GPR_U32(ctx, 7));
            if (g_at120 && blend > 0 && blend < 0x10000)
                SET_GPR_U32(ctx, 7, static_cast<uint32_t>(blend * 2));
            g_setMotionInfo(rdram, ctx, runtime);
        }

        // func_002D9C10 and func_002D9CA8 add 1 to a counter every other tick at 60 FPS. At 120 every other call is skipped.
        constexpr uint32_t kHalfTickCounterA = 0x2D9C10u, kHalfTickCounterB = 0x2D9CA8u;
        GuestFunction g_halfTickCounterA = nullptr, g_halfTickCounterB = nullptr;
        void halfTickCounterA(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static bool skip = false;
            skip = g_at120 && !skip;
            if (skip)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_halfTickCounterA(rdram, ctx, runtime);
        }
        void halfTickCounterB(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            static bool skip = false;
            skip = g_at120 && !skip;
            if (skip)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_halfTickCounterB(rdram, ctx, runtime);
        }

        // Music split into two misaligned copies (user, 2026-11-03: starts in fights, ends at the next cutscene). CRI's
        // adxsjd_get_wr takes a free chunk per channel (at +0x1C, 8 bytes each: address, bytes) but gives the decoder only
        // the left one's size as its room. With the game loaded the right chunk was sometimes shorter. The decoder then
        // wrote the left's amount to both, while func_00327048 advanced each channel by at most its own chunk, so the
        // right channel's position stayed behind for good and it played data one buffer (8192 samples, 170.7 ms) off
        // until the stream restarted. ADXB's room (+0x6C) now becomes the smaller of the two, just before the decode
        // starts (func_0033D3D0): a wrapper around get_wr can run before a get_wr that a thread switch interrupted has
        // finished. GODHAND_ADX_STEREO_FIX=0 turns this off.
        constexpr uint32_t kAdxbEvoke = 0x33D3D0u;
        constexpr uint32_t kAdxSjdGetWr = 0x326B98u;
        GuestFunction g_adxbEvoke = nullptr;

        void adxbEvokeBothChannels(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t adxb = GPR_U32(ctx, 4);
            if (guestWord(adxb + 0x78u) == kAdxSjdGetWr && static_cast<int8_t>(rdram[(adxb + 0xEu) & 0x01FFFFFFu]) >= 2)
            {
                const uint32_t decoder = guestWord(adxb + 0x7Cu);
                const uint32_t rightRoom = guestWord(decoder + 0x28u) / 2u;
                if (rightRoom < guestWord(adxb + 0x6Cu))
                    *reinterpret_cast<uint32_t *>(rdram + ((adxb + 0x6Cu) & 0x01FFFFFCu)) = rightRoom;
            }
            g_adxbEvoke(rdram, ctx, runtime);
        }
    }

    namespace
    {
        // GODHAND_WEAPON_LOG=1 (diagnostic, off by default): logs each weapon event, to line up with the frame stats.
        struct WeaponCall
        {
            uint32_t address;
            const char *name;
        };
        constexpr WeaponCall kWeaponCalls[] = {
            {0x1CF160u, "setParent"}, {0x1CF340u, "resetHold"}, {0x1CF4A8u, "setFall"}, {0x1CF6E0u, "kickOff"},
            {0x1CF8B0u, "dropToGround"}, {0x1CFA20u, "setThrow"}, {0x1CFC48u, "setThrowPL"}, {0x1D07F0u, "SetDamage"},
            {0x1D0818u, "SetBreak"}, {0x26ADF8u, "attachGripB"}, {0x28D3D8u, "attachGrip"}, {0x26BB70u, "breakHeld"},
            {0x12AC60u, "playerDiscard"}};
        GuestFunction g_weaponCalled[std::size(kWeaponCalls)] = {};

        template <size_t Index>
        void weaponLogged(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            GH_INFO(Game, "weapon: " << kWeaponCalls[Index].name << " a0 0x" << std::hex << GPR_U32(ctx, 4) << std::dec);
            g_weaponCalled[Index](rdram, ctx, runtime);
        }

        template <size_t... Index>
        void installWeaponLog(FunctionHooks &hooks, PS2Runtime &runtime, std::index_sequence<Index...>)
        {
            ((g_weaponCalled[Index] = runtime.lookupFunction(kWeaponCalls[Index].address),
              hooks.replace(kWeaponCalls[Index].address, kWeaponCalls[Index].name, &weaponLogged<Index>, ReplacementStatus::Native, "weapon log")),
             ...);
        }
    }

    void applyLiveOption(const std::string &id, const std::string &value)
    {
        if (id == "camera_zoom")
            g_cameraZoom = 1.0f + static_cast<float>(std::atoi(value.c_str())) / 100.0f;
        else if (id == "solid_enemies")
            g_noNearFade = value == "1";
        else if (id == "effects_60")
            g_effectsFix = value != "0", g_effectsMode = value == "3" ? 1u : 2u;
        else if (id == "cheat_health")
            g_cheatHealth = value == "1";
        else if (id == "cheat_knockouts")
            g_knockouts = std::clamp(std::atoi(value.c_str()), 0, 2);
        else if (id == "cheat_double_money")
            g_doubleMoney = value == "1";
        else if (id == "boss_rush_unlock")
            setBossRushUnlocked(value == "1");
        else if (id == "run_button")
            ps2x::menu::setRunButton(value == "1");
        else if (id == "show_fps")
            ps2_host_display::setFpsVisible(value == "1");
        else if (id == "widescreen")
        {
            // Live (the menu): the 3D squeeze and the HUD's narrowing for the new shape, and the picture stretched to the
            // window (or 4:3 again), as a start with that GODHAND_ANAMORPHIC / GODHAND_HUD_ASPECT / PS2X_PCSX2_STRETCH has.
            const float aspect = static_cast<float>(std::atof(value.c_str()));
            const bool wide = aspect > 1.34f;
            g_viewSqueeze = wide ? (4.0f / 3.0f) / aspect : 1.0f;
            g_hudNarrow = wide ? (4.0f / 3.0f) / aspect : 1.0f;
            _putenv_s("GODHAND_ANAMORPHIC", value.c_str());
            _putenv_s("GODHAND_HUD_ASPECT", wide ? value.c_str() : "");
            _putenv_s("PS2X_PCSX2_STRETCH", wide ? "1" : "0");
            ps2x::gs::setAspect(wide ? ps2x::gs::Aspect::Stretch : ps2x::gs::Aspect::R4_3);
            const char *area = std::getenv("GODHAND_HUD_AREA");
            applyLiveOption("hud_area", area ? area : "");
        }
        else if (id == "reverb")
            ps2x::iop::setReverb(value != "0");
        else if (id == "hud_area")
        {
            // As at the start (installCheats), when the HUD is widened at all (GODHAND_HUD_ASPECT): the box's inset.
            _putenv_s("GODHAND_HUD_AREA", value.c_str()); // for a later live widescreen change
            const char *hud = std::getenv("GODHAND_HUD_ASPECT");
            const float aspect = hud ? static_cast<float>(std::atof(hud)) : 0.0f;
            const float area = static_cast<float>(std::atof(value.c_str()));
            g_hudInset = aspect > 1.34f && area > 0.0f ? kHudWidth * 0.5f * (1.0f - std::clamp(area, 4.0f / 3.0f, aspect) / aspect) : 0.0f;
        }
    }

    void setDoubleGodHand(bool on)
    {
        static const bool cheat = g_doubleGodHand;
        g_doubleGodHand = cheat || on;
    }

    namespace
    {
        // [Run] SkipLogos (GODHAND_SKIP_LOGOS): the title room (r020) shows its company logos and warnings step by step
        // (cR020::MoveLogo; the step is the byte at +1). Its first step only blacks the screen; from there it goes straight
        // to its last one (43), which waits for that, hides the pictures and hands over to the title, as after the logos.
        constexpr uint32_t kMoveLogo = 0x79BF00u;
        GuestFunction g_moveLogo = nullptr;
        // The title starts its music as it opens. While a track from before is still ending (the opening movie's leaves the
        // list 15 updates into this room), cSnd_BgmEventStart resumes that one instead, and the title stays silent. Behind
        // the logos it was long gone (measured 2026-12-21). The list of tracks is at +0x18 of the sound manager.
        bool oldTracksGone()
        {
            constexpr uint32_t kSoundTracks = 0x5FEE00u + 0x18u;
            return guestWord(kSoundTracks) == 0u;
        }
        void moveLogoSkipped(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            uint8_t &step = rdram[(GPR_U32(ctx, 4) + 1u) & 0x01FFFFFFu];
            static uint32_t waited = 0u;
            if (step == 0u)
                waited = 0u;
            else if (step == 1u)
            {
                if (waited < 600u && !oldTracksGone()) // ten seconds at most
                {
                    ++waited;
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                step = 43u;
            }
            g_moveLogo(rdram, ctx, runtime);
        }
    }

    void installCheats(PS2Runtime &runtime)
    {
        FunctionHooks &hooks = FunctionHooks::instance();
        if (const char *skip = std::getenv("GODHAND_SKIP_LOGOS"); !(skip && *skip == '0'))
            hooks.replaceInModule("r020.elf", kMoveLogo, &moveLogoSkipped, &g_moveLogo);
        g_rdram = runtime.memory().getRDRAM();
        if (const char *stereo = std::getenv("GODHAND_ADX_STEREO_FIX"); !(stereo && *stereo == '0'))
        {
            g_adxbEvoke = runtime.lookupFunction(kAdxbEvoke);
            if (g_adxbEvoke)
                hooks.replace(kAdxbEvoke, "adx_stereo_room", &adxbEvokeBothChannels, ReplacementStatus::Native, "music fix");
        }
        if (const char *walk = std::getenv("GODHAND_ROOM_WALK"); walk && *walk)
            g_walkGoal = static_cast<uint32_t>(std::strtoul(walk, nullptr, 16));
        if (const char *tour = std::getenv("GODHAND_ROOM_TOUR"); tour && *tour)
        {
            char *next = nullptr;
            g_tourSeconds = static_cast<int>(std::strtol(tour, &next, 10));
            while (next && *next)
            {
                const uint32_t room = static_cast<uint32_t>(std::strtoul(next + 1, &next, 16));
                g_tourRooms.push_back(room);
            }
            g_tourLast = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        }
        if (flag("GODHAND_ID_LOG"))
        {
            g_setBodyData = runtime.lookupFunction(0x2AF628u);
            hooks.replace(0x2AF628u, "message_log", &setBodyDataLogged, ReplacementStatus::Native, "message log");
        }
        if (const char *weapons = std::getenv("GODHAND_WEAPON_LOG"); weapons && *weapons == '1')
            installWeaponLog(hooks, runtime, std::make_index_sequence<std::size(kWeaponCalls)>{});
        if (const char *zoom = std::getenv("GODHAND_CAMERA_ZOOM"); zoom && std::atoi(zoom) > 0)
            g_cameraZoom = 1.0f + static_cast<float>(std::atoi(zoom)) / 100.0f;
        if (const char *wide = std::getenv("GODHAND_ANAMORPHIC"); wide && std::atof(wide) > 1.34)
            g_viewSqueeze = (4.0f / 3.0f) / static_cast<float>(std::atof(wide));
        {
            g_calcViewMatrix = runtime.lookupFunction(kCalcViewMatrix);
            if (g_calcViewMatrix)
                hooks.replace(kCalcViewMatrix, "camera_view", &calcViewMatrixZoomed, ReplacementStatus::Native, "camera view");
        }
        if (const char *hud = std::getenv("GODHAND_HUD_ASPECT"); hud && std::atof(hud) > 1.34)
        {
            g_hudNarrow = (4.0f / 3.0f) / static_cast<float>(std::atof(hud));
            if (const char *area = std::getenv("GODHAND_HUD_AREA"); area && std::atof(area) > 0.0)
                g_hudInset = kHudWidth * 0.5f * (1.0f - std::clamp(static_cast<float>(std::atof(area)), 4.0f / 3.0f, static_cast<float>(std::atof(hud))) /
                                                           static_cast<float>(std::atof(hud)));
        }
        // Installed always, so widescreen can be turned on in the menu (narrowing 1 and no inset change nothing).
        {
            g_idTrans = runtime.lookupFunction(kIdTrans);
            for (int i = 0; i < 4; ++i)
                g_idPiece[i] = runtime.lookupFunction(kIdPieces[i]);
            if (g_idTrans && g_idPiece[0] && g_idPiece[1] && g_idPiece[2] && g_idPiece[3])
            {
                hooks.replace(kIdTrans, "hud_caller", &idTransHud, ReplacementStatus::Native, "hud shape");
                g_drawFan = runtime.lookupFunction(kDrawFan);
                if (g_drawFan)
                    hooks.replace(kDrawFan, "hud_level_gauge", &drawFanHud, ReplacementStatus::Native, "hud shape");
                g_drawPolyFT4 = runtime.lookupFunction(kDrawPolyFT4);
                if (g_drawPolyFT4)
                    hooks.replace(kDrawPolyFT4, "hud_radar_dots", &drawPolyFT4Hud, ReplacementStatus::Native, "hud shape");
                hooks.replace(kIdPieces[0], "hud_tex", &idPieceNarrowed<0>, ReplacementStatus::Native, "hud shape");
                hooks.replace(kIdPieces[1], "hud_sprite", &idPieceNarrowed<1>, ReplacementStatus::Native, "hud shape");
                hooks.replace(kIdPieces[2], "hud_text", &idPieceNarrowed<2>, ReplacementStatus::Native, "hud shape");
                hooks.replace(kIdPieces[3], "hud_icon", &idPieceNarrowed<3>, ReplacementStatus::Native, "hud shape");
            }
        }
        g_noNearFade = flag("GODHAND_NO_NEAR_FADE");
        g_nearFadeLog = flag("GODHAND_NEAR_FADE_LOG");
        {
            g_modelTrans = runtime.lookupFunction(kModelTrans);
            if (g_modelTrans)
                hooks.replace(kModelTrans, "near_fade", &modelTransNearFade, ReplacementStatus::Native, "near fade option");
        }
        g_cheatHealth = flag("GODHAND_CHEAT_HEALTH");
        if (const char *knockouts = std::getenv("GODHAND_CHEAT_KNOCKOUTS"))
            g_knockouts = std::clamp(std::atoi(knockouts), 0, 2);
        g_doubleMoney = flag("GODHAND_CHEAT_DOUBLE_MONEY");
        {
            g_damage = runtime.lookupFunction(kDamage);
            if (g_damage && hooks.replace(kDamage, "cheat_infinite_health", &damageWithoutLoss, ReplacementStatus::Native, "cheat"))
            {
                ps2x::pnach::addFrameHook(&restoreHealthAfterSwitch);
                if (g_cheatHealth)
                    GH_INFO(Game, "cheat on: infinite health");
            }
        }
        // Always, so the menu can turn them on (off, each reads a word or less).
        ps2x::pnach::addFrameHook(&doubleMoneyFrame);
        ps2x::pnach::addFrameHook(&knockoutsFrame);
        if (g_doubleMoney)
            GH_INFO(Game, "cheat on: double money");
        if (g_knockouts != 0)
            GH_INFO(Game, "cheat on: knockouts in " << (g_knockouts == 1 ? "one hit" : "two hits"));
        g_doubleGodHand = flag("GODHAND_CHEAT_DOUBLE_GOD_HAND");
        if (const char *character = std::getenv("GODHAND_CHARACTER"); character && *character)
            g_character = std::atoi(character) >= 0 && std::atoi(character) < kCostumes ? std::atoi(character) : -1;
        if (const char *second = std::getenv("GODHAND_CHARACTER_P2"); second && *second)
            g_secondCharacter = std::atoi(second) >= 0 && std::atoi(second) < kCostumes ? std::atoi(second) : -1;
        if (g_doubleGodHand || g_character >= 0 || flag("GODHAND_COOP") || std::getenv("GODHAND_NET")) // the showdown wants it too
        {
            g_getCostumeNo = runtime.lookupFunction(kGetCostumeNo);
            if (g_getCostumeNo && hooks.replace(kGetCostumeNo, "cheat_costume", &costumeOverride, ReplacementStatus::Native, "cheat"))
                GH_INFO(Game, "cheat on: costume override, character " << g_character << ", double God Hand " << g_doubleGodHand);
        }
        if (const char *motionLog = std::getenv("GODHAND_MOTION_LOG"); motionLog && *motionLog)
        {
            g_motionLog = std::fopen(motionLog, "w");
            if (const char *motionDump = std::getenv("GODHAND_MOTION_DUMP"); motionDump && *motionDump)
                g_motionDump = std::fopen(motionDump, "wb");
            if (g_motionLog)
                ps2x::pnach::addFrameHook(&logMotion);
        }
        // The FPS counter's "Game" number: Trans (0x15FBA8) runs once per frame the game draws.
        hooks.observeEntry(kFrameDraw, "game_frame", [](uint8_t *, R5900Context *, PS2Runtime *) {
            ps2_host_display::noteGameFrame();
            g_framesDrawn.fetch_add(1u, std::memory_order_relaxed);
        });
        // PS2X_VU1_SPLIT_STUDY (docs/VU1_THREADS_PLAN.md): each VU job carries the drawn frame it belongs to.
        if (const char *study = std::getenv("PS2X_VU1_SPLIT_STUDY"); study && *study == '1')
            ps2x::asyncvif::setStampProvider([] { return g_framesDrawn.load(std::memory_order_relaxed); });
        if (const char *wide = std::getenv("GODHAND_WIDESCREEN"); wide && std::atof(wide) > 1.34)
        {
            g_widescreenScale = static_cast<float>((4.0 / 3.0) / std::atof(wide));
            g_clipMatrixSet = runtime.lookupFunction(kClipMatrixSet);
            if (g_clipMatrixSet && hooks.replace(kClipMatrixSet, "widescreen", &clipMatrixWide, ReplacementStatus::Native, "widescreen"))
                GH_INFO(Game, "widescreen on: horizontal scale " << g_widescreenScale);
        }
        const char *idleSkip = std::getenv("GODHAND_IDLE_SKIP");
        const char *menuPause = std::getenv("GODHAND_MENU_PAUSE");
        g_idleSkip = !(idleSkip && *idleSkip == '0');
        g_menuPause = !(menuPause && *menuPause == '0');
        if (g_idleSkip || g_menuPause)
        {
            g_frameWaitPoll = runtime.lookupFunction(kFrameWaitPoll);
            if (g_frameWaitPoll && hooks.replace(kFrameWaitPoll, "idle_skip", &frameWaitPollWithSkip, ReplacementStatus::Native, "speed"))
                GH_INFO(Game, "frame wait hook on: idle loop skip " << (g_idleSkip ? "on" : "off") << ", menu pause " << (g_menuPause ? "on" : "off"));
        }
        if (const char *ahead = std::getenv("GODHAND_FRAME_AHEAD"); !(ahead && *ahead == '0'))
        {
            g_syncPath = runtime.lookupFunction(kSyncPath);
            if (g_syncPath && hooks.replace(kSyncPath, "frame_ahead", &syncPathOneFrameAhead, ReplacementStatus::Native, "speed"))
            {
                ps2x::asyncvif::setOrderedVsync(true); // each vsync then shows the frame queued before it
                GH_INFO(Game, "draw sync: the game runs one frame ahead of the VU thread");
            }
        }
        const char *fps = std::getenv("GODHAND_FPS");
        // GODHAND_FPS=120 (experimental): the 60 FPS mode with fields twice as often. The game's global speed (0x747A14, 1.0; animation,
        // enemy rates and countdowns scale by it) is halved, and effects step every 4th tick. Anything that counts plain ticks runs twice as fast.
        const bool oneTwenty = fps && std::atoi(fps) == 120;
        if (oneTwenty)
        {
            const char *fallback = std::getenv("GODHAND_120_FALLBACK");
            g_fallback120 = !(fallback && *fallback == '0');
#ifdef _WIN32
            _putenv_s("PS2X_VSYNC_LOCK", "0"); // that lock assumes 59.94 fields a second
            // VSync On waits for the screen at every frame, so a 60 Hz screen held the game to 60 updates a second: everything
            // ran at half speed (user, 2026-11-05: "it runs awful"). Low lag (mailbox) shows the newest frame and never waits.
            if (const char *vsync = std::getenv("PS2X_PCSX2_VSYNC"); vsync && std::strcmp(vsync, "1") == 0)
                _putenv_s("PS2X_PCSX2_VSYNC", "2");
#endif
            static uint8_t *const rdram = runtime.memory().getRDRAM();
            static EeScheduler *const scheduler = &runtime.eeScheduler();
            ps2x::pnach::addFrameHook([] {
                // Gameplay while the player's camera has been in use within the last few frames.
                if (g_fieldsSinceGameplayCamera < 1000u)
                    ++g_fieldsSinceGameplayCamera;
                if (g_fieldsSinceOtherCamera < 1000u)
                    ++g_fieldsSinceOtherCamera;
                // Rooms below 0x40 are the title, the menus and the ending (its credits run with the player's camera still going).
                constexpr uint32_t kCurrentRoom = 0x747A50u, kFirstGameplayRoom = 0x40u;
                const bool gameplay = g_fieldsSinceGameplayCamera <= 8u && g_fieldsSinceOtherCamera > 8u &&
                                      *reinterpret_cast<const uint32_t *>(rdram + kCurrentRoom) >= kFirstGameplayRoom &&
                                      fallback120Allows(g_at120);
                float &speed = *reinterpret_cast<float *>(rdram + kGlobalRate);
                static float base = 1.0f;
                if (speed != (g_at120 ? base * 0.5f : base))
                    base = speed; // the game set it anew (it starts at 1.0)
                if (gameplay != g_at120)
                {
                    g_at120 = gameplay;
                    scheduler->setVBlankRateMultiplier(gameplay ? 2u : 1u);
                    g_ticksPerEffectStep = gameplay ? 4u : 2u;
                }
                speed = g_at120 ? base * 0.5f : base;
            });
            g_setMotionInfo = runtime.lookupFunction(kSetMotionInfo);
            if (g_setMotionInfo)
                hooks.replace(kSetMotionInfo, "120fps_motion_blend", &motionInfoAt120, ReplacementStatus::Native, "120 fps");
            g_halfTickCounterA = runtime.lookupFunction(kHalfTickCounterA);
            if (g_halfTickCounterA)
                hooks.replace(kHalfTickCounterA, "120fps_counter_a", &halfTickCounterA, ReplacementStatus::Native, "120 fps");
            g_halfTickCounterB = runtime.lookupFunction(kHalfTickCounterB);
            if (g_halfTickCounterB)
                hooks.replace(kHalfTickCounterB, "120fps_counter_b", &halfTickCounterB, ReplacementStatus::Native, "120 fps");
            GH_INFO(Game, "frame rate: experimental 120 FPS in gameplay, 60 in cutscenes");
        }
        if (fps && (std::atoi(fps) == 60 || oneTwenty))
        {
            ps2x::pnach::addGroup("60 FPS", kSixtyFpsPatch, true);
            GH_INFO(Game, "frame rate: 60 FPS patch on");
            const char *progressive = std::getenv("GODHAND_60_PROGRESSIVE");
            if (!(progressive && *progressive == '0'))
            {
                g_resetGraph = runtime.lookupFunction(kResetGraph);
                g_setDefDispEnv = runtime.lookupFunction(kSetDefDispEnv);
                if (g_resetGraph && g_setDefDispEnv &&
                    hooks.replace(kResetGraph, "60fps_progressive", &resetGraphProgressive, ReplacementStatus::Native, "60 fps display") &&
                    hooks.replace(kSetDefDispEnv, "60fps_progressive_env", &setDefDispEnvProgressive, ReplacementStatus::Native, "60 fps display"))
                    GH_INFO(Game, "60 FPS progressive display on");
            }
            const char *effects = std::getenv("GODHAND_60_EFFECTS");
            g_effectsFix = !(effects && *effects == '0');
            g_effectsMode = effects && *effects == '3' ? 1u : 2u;
            {
                g_moveEffect = runtime.lookupFunction(kMoveEffect);
                if (g_moveEffect && hooks.replace(kMoveEffect, "60fps_effects", &moveEffectAt60, ReplacementStatus::Native, "60 fps effects"))
                    GH_INFO(Game, "60 FPS effect timing on");
            }
            const char *physics = std::getenv("GODHAND_60_PHYSICS");
            if (!(physics && *physics == '0'))
            {
                g_getSpeedRate = runtime.lookupFunction(kGetSpeedRate);
                g_setMotionStep = runtime.lookupFunction(kSetMotionStep);
                g_enemyManagerMain = runtime.lookupFunction(kEnemyManagerMain);
                if (g_enemyManagerMain)
                    hooks.replace(kEnemyManagerMain, "60fps_enemy_rate", &enemyManagerAt60, ReplacementStatus::Native, "60 fps physics");
                if (g_getSpeedRate && g_setMotionStep &&
                    hooks.replace(kGetSpeedRate, "60fps_speed_rate", &speedRateAt60, ReplacementStatus::Native, "60 fps physics") &&
                    hooks.replace(kSetMotionStep, "60fps_motion_step", &motionStepAt60, ReplacementStatus::Native, "60 fps physics"))
                    GH_INFO(Game, "60 FPS physics correction on");
            }
        }
    }
}
