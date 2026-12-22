#include "godhand/second_player.h"
#include "godhand/boss_rush.h"
#include "godhand/cheats.h"
#include "runtime/ps2_display_options.h"
#include "godhand/function_hooks.h"
#include "godhand/log.h"
#include "godhand/netplay.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

// A second Gene (prime directive 4). The game knows one player: Getplayer() reads one global (0x747A94). Each update of the second
// Gene runs with that global, and the input, swapped for his, so to the player code he is the player. Enemies get the nearer Gene
// as "the player" in the same way, and a Gene who falls waits for the other to come and stand by him. The camera stays with the first Gene.
// GODHAND_COOP=1 turns it on; he is created in each room two seconds after the first Gene.
namespace godhand
{
    namespace
    {
        constexpr uint32_t kPlayerPointer = 0x747A94u;
        constexpr uint32_t kCreateObject = 0x30FA98u;
        constexpr uint32_t kPlayerType = 0x100u;
        constexpr uint32_t kPlayerInit = 0x107F58u;
        constexpr uint32_t kPlayerUpdate = 0x108AB0u;
        constexpr uint32_t kMoveObjects = 0x30F090u, kGameFlags = 0x747A78u, kObjectsStopped = 0x20000u;
        constexpr uint32_t kHealth = 0x54Au, kMaxHealth = 0x548u;
        constexpr uint32_t kPlayerDamage = 0x12C0F8u;
        constexpr uint32_t kPlayerState = 0x2F4u, kStateKnockedDown = 0x301u, kHitImmunity = 0x54Cu;
        constexpr uint8_t kStateGettingUp = 4u;
        constexpr int kFallFrames = 300;
        constexpr int kCreateFrames = 120;
        constexpr uint32_t kFrameCounter = 0x7476B0u;
        constexpr uint32_t kFacing = 0x104u;
        constexpr uint32_t kTensionMax = 0x5CB000u, kTensionNow = 0x5CB004u;
        constexpr float kShowdownSideways = 1.2f;
        constexpr uint32_t kDrawEnemyCounter = 0x1F2990u;
        constexpr float kViewTurn = 0.06f;
        constexpr uint16_t kEffectsType = 0x101u;
        constexpr uint32_t kLoadSlot = 0x2BE708u; // (a1 = room)
        constexpr uint32_t kFirstGameplayRoom = 0x40u, kEndingRoom = 0x23u; // below are the title and the ending
        constexpr uint32_t kGamePhase = 0x30EEE8u;
        constexpr uint32_t kPlCameraVtable = 0x41DBB0u;
        constexpr uint32_t kCurrentRoom = 0x747A50u, kRandomPlace = 0x3C3D08u;
        constexpr uint32_t kSave = 0x569B70u, kGodItems = 0xA8u, kUseGodItem = 0x1FAC00u;
        constexpr float kReviveDistance = 2.5f;
        constexpr int kReviveFrames = 120;

        uint8_t *g_rdram = nullptr;
        GuestFunction g_playerInit = nullptr, g_playerUpdate = nullptr, g_moveObjects = nullptr, g_playerDamage = nullptr;
        bool g_enabled = false;
        uint32_t g_first = 0u, g_second = 0u;
        bool g_wanted = false;
        int g_createIn = 0; // frames
        bool g_fallen[2] = {};
        // The showdown: first to two rounds. A round ends some time after a Gene falls, and each starts by reloading the arena.
        constexpr int kRoundsToWin = 2, kRoundEndFrames = 240, kShowdownCreateFrames = 30;
        constexpr int kRoundCode = 1000, kWinnerCode = 2000;
        constexpr float kShowdownApart = 5.0f;
        constexpr uint32_t kShowdownDamageDivisor = 2u;
        bool g_showdown = false, g_showdownDone = false;
        int g_wins[2] = {}, g_roundEnd = 0, g_winner = -1;
        int g_fallFrames[2] = {};
        int g_reviving = 0;

        uint32_t &word(uint32_t address)
        {
            return *reinterpret_cast<uint32_t *>(g_rdram + (address & 0x01FFFFFCu));
        }

        int16_t &health(uint32_t object)
        {
            return *reinterpret_cast<int16_t *>(g_rdram + ((object + kHealth) & 0x01FFFFFEu));
        }

        float *position(uint32_t object)
        {
            return reinterpret_cast<float *>(g_rdram + (word(object + 0xF0u) & 0x01FFFFFCu));
        }

        float distanceSquared(uint32_t a, uint32_t b)
        {
            const float *pa = position(a), *pb = position(b);
            const float dx = pa[0] - pb[0], dz = pa[2] - pb[2];
            return dx * dx + dz * dz;
        }

        // classPAD_WORK reads both ports, and func_0031B560(pad, block, mode) turns one into a block of the global work area: port 1
        // (mode 1) into +0, and a second block at +0x7C, which the game leaves empty (mode 0) although mode 2 is port 2. Here it
        // gets port 2. func_0031AFE0(pad, merged, block) then makes the block the player really reads, at +0x178; he gets one of
        // his own from the second block, in unused RAM, since the function works in guest memory. Both change places around his update.
        constexpr uint32_t kBuildInput = 0x31B560u, kMergeInput = 0x31AFE0u;
        constexpr uint32_t kInputBlock = 0x7474A0u, kInputBlockSize = 0x7Cu;
        constexpr uint32_t kMergedBlock = kInputBlock + 0x178u, kMergedSize = 0x88u, kSecondMerged = 0x8A0000u - 0x400u;
        GuestFunction g_buildInput = nullptr, g_mergeInput = nullptr;

        void buildInputBoth(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (GPR_U32(ctx, 5) == kInputBlock)
                netplayInputFrame(rdram);
            else if (GPR_U32(ctx, 5) == kInputBlock + kInputBlockSize)
                netplaySecondPort(rdram);
            if (g_second != 0u && GPR_U32(ctx, 5) == kInputBlock + kInputBlockSize && GPR_U32(ctx, 6) == 0u)
                SET_GPR_U32(ctx, 6, 2u);
            g_buildInput(rdram, ctx, runtime);
        }

        void mergeInputBoth(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t mergedInto = GPR_U32(ctx, 5);
            const R5900Context saved = *ctx;
            g_mergeInput(rdram, ctx, runtime);
            if (g_second == 0u || mergedInto != kMergedBlock)
                return;
            const R5900Context after = *ctx;
            *ctx = saved;
            SET_GPR_U32(ctx, 5, kSecondMerged);
            SET_GPR_U32(ctx, 6, kInputBlock + kInputBlockSize);
            g_mergeInput(rdram, ctx, runtime);
            *ctx = after;
        }

        // The Gene this PC follows, for the camera and the HUD. All that both PCs must do alike sees the first Gene.
        uint32_t localGene()
        {
            return netplayIsSecondPlayer() && g_second != 0u ? g_second : g_first;
        }

        void swapInput()
        {
            uint8_t *block = g_rdram + (kInputBlock & 0x01FFFFFFu);
            std::swap_ranges(block, block + kInputBlockSize, block + kInputBlockSize);
            uint8_t *merged = g_rdram + (kMergedBlock & 0x01FFFFFFu);
            std::swap_ranges(merged, merged + kMergedSize, g_rdram + kSecondMerged);
        }

        // A room starts loading. Both PCs must load it with the same random numbers, since what it loads and what it
        // later spawns go together.
        GuestFunction g_loadSlot = nullptr;
        void swapRandom();

        void roomLoadTogether(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

        // Effects and other things that differ between PCs also draw random numbers, one call more or less now and then. What decides the
        // game (object updates and hits) has a stream of its own, so those calls cannot change it. Mersenne twister at 0x754250.
        constexpr uint32_t kRandomState = 0x754250u, kRandomWords = 624u;
        uint32_t g_ownRandom[kRandomWords + 1u] = {};
        bool g_ownRandomOn = false;

        void swapRandom()
        {
            if (!g_ownRandomOn)
                return;
            uint32_t *state = &word(kRandomState);
            std::swap_ranges(state, state + kRandomWords, g_ownRandom);
            std::swap(word(kRandomPlace), g_ownRandom[kRandomWords]);
        }

        struct AttackValues
        {
            uint32_t power, kind, extra;
        };

        // An enemy a Gene has just hit is launched while it is in the air or flying fast. If it reaches the other Gene it hits him too.
        struct Launched
        {
            uint32_t enemy = 0u, attacker = 0u;
            AttackValues attack{};
            int16_t lastHealth = 0;
            float startHeight = 0.0f, lastX = 0.0f, lastZ = 0.0f;
            int frames = 0;
        };
        Launched g_launched[8];

        void playerInitKept(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t object = GPR_U32(ctx, 4);
            g_playerInit(rdram, ctx, runtime);
            if (g_second != 0u && object == g_second)
            {
                word(kPlayerPointer) = g_first; // his setup claims the global for itself
                return;
            }
            // A new room: everything of the old one is gone.
            g_first = object;
            g_second = 0u;
            g_wanted = word(kCurrentRoom) != kEndingRoom; // the ending has a Gene of its own for its film
            std::fill(std::begin(g_launched), std::end(g_launched), Launched{});
            g_fallen[0] = g_fallen[1] = false;
            g_reviving = 0;
            g_createIn = g_showdown ? kShowdownCreateFrames : kCreateFrames;
        }

        // A blow that would finish a Gene while the other still stands knocks him down instead: the game must not see a death, or it
        // starts its death scene and the Continue screen. With no one left standing it goes through as usual. func_0012C0F8 takes the
        // damage from the health and starts the death, so it gets plenty of health to work on, and the rest is worked out here.
        std::string g_note;

        void setNote(const std::string &note)
        {
            g_note = note;
            ps2_host_display::setOverlayNote(g_note.c_str());
        }

        void knockDown(int index)
        {
            health(index ? g_second : g_first) = 1;
            g_fallen[index] = true;
            g_fallFrames[index] = 0;
            g_reviving = 0;
            GH_INFO(Game, "co-op: Gene " << index + 1 << " has fallen");
            if (g_showdown)
            {
                ++g_wins[1 - index];
                g_roundEnd = kRoundEndFrames;
                const std::string note = g_wins[1 - index] >= kRoundsToWin ? "PLAYER " + std::to_string(2 - index) + " WINS" : "PLAYER " + std::to_string(2 - index) + " TAKES THE ROUND";
                setNote(note);
                GH_INFO(Game, "showdown: " << note << ", " << g_wins[0] << " to " << g_wins[1]);
            }
        }

        void playerDamaged(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t object = GPR_U32(ctx, 4);
            if (g_second == 0u || (object != g_first && object != g_second) || g_fallen[object == g_second ? 0 : 1])
            {
                g_playerDamage(rdram, ctx, runtime);
                return;
            }
            const uint32_t other = g_first + g_second - object;
            if ((g_showdown && g_roundEnd > 0) || g_fallen[object == g_second ? 1 : 0])
            {
                ctx->pc = GPR_U32(ctx, 31); // the round is over, or he is already down
                return;
            }
            constexpr int kPlenty = 30000;
            const int before = health(object);
            health(object) = kPlenty;
            g_playerDamage(rdram, ctx, runtime);
            // The Devil Hand: in the showdown, hits land twice as hard from a Gene under a third of his health.
            const int devil = g_showdown && health(other) * 3 < *reinterpret_cast<const int16_t *>(rdram + ((other + kMaxHealth) & 0x01FFFFFEu)) ? 2 : 1;
            const int left = before - (kPlenty - health(object)) * devil;
            health(object) = static_cast<int16_t>(std::max(left, 1));
            if (left <= 0 && !netplayIsSecondPlayer()) // there the host decides, in case the two games differ
                knockDown(object == g_second ? 1 : 0);
        }

        // A fallen Gene plays the knockdown of a heavy hit, and stays on the floor from the moment it would have him get up.
        void playerUpdateFallen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t object = GPR_U32(ctx, 4);
            const int index = object == g_second ? 1 : 0;
            if (g_second == 0u || (object != g_first && object != g_second) || !g_fallen[index])
            {
                g_playerUpdate(rdram, ctx, runtime);
                return;
            }
            *reinterpret_cast<float *>(rdram + ((object + kHitImmunity) & 0x01FFFFFCu)) = 1.0f;
            if (++g_fallFrames[index] == 1)
                word(object + kPlayerState) = kStateKnockedDown;
            if (rdram[(object + kPlayerState + 1u) & 0x01FFFFFFu] == kStateGettingUp || g_fallFrames[index] > kFallFrames)
                ctx->pc = GPR_U32(ctx, 31);
            else
                g_playerUpdate(rdram, ctx, runtime);
        }

        // Hits between players, and from a launched enemy, are not in the game's own collision: its players only hit enemies. Each is given
        // the way func_001FCF20 gives one: the attack's values go to the damage unit taken at +0x678 (hit flags at +0x60), and his own update
        // then reacts as to any hit.
        constexpr uint32_t kGiveUnits[] = {0x5B0u, 0x5B8u, 0x5C0u, 0x5C8u, 0x5D0u};
        constexpr uint32_t kTakeUnit = 0x678u;
        constexpr float kFriendlyReach = 0.9f, kFlyingReach = 1.3f, kFlyingRise = 0.5f, kFlyingSpeed = 0.1f;
        constexpr int kLaunchFrames = 100;

        AttackValues attackValues(uint32_t give)
        {
            return {word(give + 0x40u), word(give + 0x44u), word(give + 0x4Cu)};
        }

        void giveHit(uint32_t target, uint32_t attacker, const AttackValues &attack, const float *from)
        {
            const uint32_t take = word(target + kTakeUnit);
            if (take == 0u)
                return;
            float *direction = reinterpret_cast<float *>(g_rdram + ((take + 0x10u) & 0x01FFFFFCu));
            float *at = reinterpret_cast<float *>(g_rdram + ((take + 0x20u) & 0x01FFFFFCu));
            const float *body = position(target);
            direction[0] = body[0] - from[0];
            direction[1] = 0.0f;
            direction[2] = body[2] - from[2];
            at[0] = from[0];
            at[1] = from[1];
            at[2] = from[2];
            word(take + 0x40u) = attack.power;
            word(take + 0x44u) = attack.kind;
            word(take + 0x4Cu) = attack.extra;
            word(take + 0x34u) = attacker;
            word(take + 0x60u) |= 3u;
        }

        bool canBeHit(int index)
        {
            const uint32_t gene = index ? g_second : g_first;
            return !g_fallen[index] && *reinterpret_cast<const float *>(g_rdram + ((gene + kHitImmunity) & 0x01FFFFFCu)) <= 0.0f;
        }

        // Friendly fire (GODHAND_COOP_FRIENDLY_FIRE=1): a live hit sphere of one Gene on the other. One swing hits once.
        void friendlyFire()
        {
            static bool landed[2] = {};
            for (int index = 0; index < 2; ++index)
            {
                const uint32_t gene = index ? g_second : g_first, other = index ? g_first : g_second;
                const float *body = position(other);
                bool swinging = false;
                for (const uint32_t slot : kGiveUnits)
                {
                    const uint32_t give = word(gene + slot);
                    if (give == 0u)
                        continue;
                    for (uint32_t sphere = word(give + 0x3Cu), count = 0u; sphere != 0u && count < 32u; sphere = word(sphere + 0x24u), ++count)
                    {
                        const uint32_t solid = word(sphere + 0x28u);
                        if (solid == 0u || (word(solid) & 0x203u) != 3u)
                            continue;
                        swinging = true;
                        const float *center = reinterpret_cast<const float *>(g_rdram + (sphere & 0x01FFFFFCu));
                        const float dx = center[0] - body[0], dz = center[2] - body[2];
                        if (!landed[index] && canBeHit(index ? 0 : 1) && dx * dx + dz * dz < kFriendlyReach * kFriendlyReach)
                        {
                            landed[index] = true;
                            AttackValues attack = attackValues(give);
                            if (g_showdown)
                                attack.extra = std::max(attack.extra / kShowdownDamageDivisor, 1u); // a Gene takes far more from these than an enemy needs
                            giveHit(other, gene, attack, center);
                            GH_INFO(Game, "co-op: Gene " << index + 1 << " hit the other");
                        }
                    }
                }
                if (!swinging)
                    landed[index] = false;
            }
        }

        GuestFunction g_giveHits = nullptr;

        void giveHitsRecorded(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t give = GPR_U32(ctx, 4);
            g_giveHits(rdram, ctx, runtime);
            const uint32_t owner = word(give + 0x30u), enemy = word(give + 0x34u);
            if (g_second == 0u || (owner != g_first && owner != g_second) || enemy == 0u || enemy == g_first || enemy == g_second)
                return;
            Launched *entry = nullptr;
            for (Launched &one : g_launched)
                if (one.enemy == enemy)
                    entry = &one;
            if (entry && entry->lastHealth == health(enemy))
                return;
            if (!entry)
                for (Launched &one : g_launched)
                    if (one.enemy == 0u)
                        entry = &one;
            if (!entry)
                return;
            const float *at = position(enemy);
            *entry = {enemy, owner, attackValues(give), health(enemy), at[1], at[0], at[2], 0};
        }

        void launchedEnemies()
        {
            for (Launched &one : g_launched)
            {
                if (one.enemy == 0u)
                    continue;
                if (++one.frames > kLaunchFrames)
                {
                    one = {};
                    continue;
                }
                const float *at = position(one.enemy);
                const float moveX = at[0] - one.lastX, moveZ = at[2] - one.lastZ;
                one.lastX = at[0];
                one.lastZ = at[2];
                if (at[1] < one.startHeight + kFlyingRise && moveX * moveX + moveZ * moveZ < kFlyingSpeed * kFlyingSpeed)
                    continue;
                const int index = one.attacker == g_first ? 1 : 0;
                const uint32_t other = index ? g_second : g_first;
                const float *body = position(other);
                const float dx = at[0] - body[0], dz = at[2] - body[2];
                if (canBeHit(index) && dx * dx + dz * dz < kFlyingReach * kFlyingReach)
                {
                    giveHit(other, one.enemy, one.attack, at);
                    GH_INFO(Game, "co-op: a launched enemy hit Gene " << index + 1);
                    one = {};
                }
            }
        }

        void addToSnapshot(NetSnapshot &snapshot, uint32_t object)
        {
            if (object == 0u || snapshot.count >= snapshot.entries.size())
                return;
            const float *at = position(object);
            snapshot.entries[snapshot.count++] = {object, {at[0], at[1], at[2]}, health(object)};
        }

        // Off screen, a model's bones stop moving, and with them the hit spheres on it, and enemies act differently too. With two players what
        // happens must not depend on what one of them can see, so Genes and enemies always count as in view.
        GuestFunction g_outOfView = nullptr;
        void outOfViewNeverForFighters(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t object = GPR_U32(ctx, 4);
            const uint16_t type = *reinterpret_cast<const uint16_t *>(rdram + ((object + 0x2FEu) & 0x01FFFFFEu));
            if (g_second != 0u && (object == g_first || object == g_second || (type >= 0x200u && type < 0x300u)))
            {
                SET_GPR_U32(ctx, 2, 0u);
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_outOfView(rdram, ctx, runtime);
        }

        // The damage step clears the hit flags of last frame and comes just before the updates, so this is the place for hits of our own.
        GuestFunction g_damageStep = nullptr;
        void damageStepThenOurHits(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_damageStep(rdram, ctx, runtime);
            if (g_second == 0u)
                return;
            static const char *friendly = std::getenv("GODHAND_COOP_FRIENDLY_FIRE");
            if (g_showdown || (friendly && *friendly == '1'))
                friendlyFire();
            launchedEnemies();
        }

        // The game's update loop (MoveObj) calls each object's Update in turn. It runs here instead, so that each Update sees
        // the right player: the second Gene is the player, with his input, for all of his, and an enemy sees the nearer standing Gene.
        // With the game's "objects stopped" flag set, MoveObj skips its loop, which is how it is made to do only the rest of its work.
        uint32_t g_updating = 0u; // the object whose update runs now, in the loop below (0: none)

        // Study (GODHAND_SE_LOG=1): every sound call, with the object being updated, to tell Gene's voice from the rest.
        void logSoundCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *)
        {
            const uint32_t object = g_updating;
            std::fprintf(stderr, "[se] %06x bank %x no %x a2 %x a3 %08x t0 %x t1 %x ra %06x by %03x%s\n", ctx->pc, GPR_U32(ctx, 4),
                         GPR_U32(ctx, 5) & 0xFFFFu, GPR_U32(ctx, 6) & 0xFFFFu, GPR_U32(ctx, 7), GPR_U32(ctx, 8) & 0xFFFFu,
                         GPR_U32(ctx, 9) & 0xFFFFu, GPR_U32(ctx, 31),
                         object ? *reinterpret_cast<const uint16_t *>(rdram + ((object + 0x2FEu) & 0x01FFFFFEu)) : 0u,
                         object == 0u ? "" : object == g_second ? " (second Gene)" : object == g_first ? " (Gene)" : "");
        }

        // What a pass cut short by a thread switch (below) left on; undone when the next pass starts.
        bool g_cutInputSwapped = false, g_cutRandomSwapped = false, g_cutPass = false;
        uint32_t g_cutCounterAdded = 0u;

        void updateObjectsOnePlayerEach(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            g_updating = 0u; // a cut pass left it on its object
            if (g_cutPass)
            {
                static int cuts = 0;
                if (++cuts <= 20)
                    GH_INFO(Game, "co-op: an update pass was cut short by a thread switch; the game finished it (" << cuts << ")");
                if (g_cutInputSwapped)
                    swapInput();
                if (g_cutRandomSwapped)
                    swapRandom();
                word(kFrameCounter) -= g_cutCounterAdded;
                word(kPlayerPointer) = g_first;
                g_cutPass = g_cutInputSwapped = g_cutRandomSwapped = false;
                g_cutCounterAdded = 0u;
            }
            const uint32_t flags = word(kGameFlags);
            if ((g_second == 0u && (!netplayOn() || g_first == 0u)) || (flags & kObjectsStopped) != 0u)
            {
                g_moveObjects(rdram, ctx, runtime);
                return;
            }
            if ((flags & 0x08000000u) == 0u)
                *reinterpret_cast<float *>(rdram + 0x754C48u) = 1.0f;
            const R5900Context saved = *ctx;
            NetSnapshot snapshot;
            snapshot.frameCounter = word(kFrameCounter) + netplayFrameCounterOffset();
            addToSnapshot(snapshot, g_first);
            addToSnapshot(snapshot, g_second);
            const uint32_t list = word(0x754C30u);
            const uint32_t end = word(list + 8u);
            // Every call into the game is a scheduler checkpoint: an update can be cut short (an interrupt, a higher thread
            // ready), and its thread resumes inside it later; it then returns to 0x30F16C, inside MoveObj's own loop. So each
            // update runs on MoveObj's frame and loop registers, as its prologue (0x30F090..0x30F134) builds them, and the game
            // finishes a cut pass itself. This loop stops at once when that happens: going on (the scheduler stays unwinding)
            // let every later update leave a frame behind, and 78 of them ran the main task's stack off its bottom onto the
            // task records, which froze the game (a skin run in 3 of 15, 2026-11-18).
            const uint32_t frame = GPR_U32(ctx, 29) - 0xA0u;
            WRITE128(frame + 0x90u, GPR_VEC(ctx, 16));
            WRITE128(frame + 0x80u, GPR_VEC(ctx, 17));
            WRITE128(frame + 0x70u, GPR_VEC(ctx, 18));
            WRITE128(frame + 0x60u, GPR_VEC(ctx, 19));
            WRITE128(frame + 0x50u, GPR_VEC(ctx, 20));
            WRITE128(frame + 0x40u, GPR_VEC(ctx, 21));
            WRITE128(frame + 0x30u, GPR_VEC(ctx, 22));
            WRITE128(frame + 0x20u, GPR_VEC(ctx, 23));
            WRITE128(frame + 0x10u, GPR_VEC(ctx, 30));
            WRITE64(frame, GPR_U64(ctx, 31));
            SET_GPR_U32(ctx, 29, frame);
            SET_GPR_S32(ctx, 18, static_cast<int32_t>(0xFFFFFFFCu));
            SET_GPR_S32(ctx, 19, static_cast<int32_t>(end));
            SET_GPR_S32(ctx, 20, static_cast<int32_t>(0x80000000u));
            SET_GPR_S32(ctx, 21, 0x750000);
            SET_GPR_S32(ctx, 22, 0x450000);
            SET_GPR_S32(ctx, 23, 0x740000);
            SET_GPR_S32(ctx, 30, 0x750000);
            for (uint32_t entry = word(list + 4u); entry != end; entry += 4u)
            {
                const uint32_t object = word(entry);
                const uint32_t state = word(object + 0x250u);
                if ((state & 0x8000u) != 0u || (state & 0x80000000u) != 0u)
                    continue;
                const uint32_t table = word(object + 0x214u);
                const int16_t delta = *reinterpret_cast<const int16_t *>(rdram + ((table + 0x50u) & 0x01FFFFFEu));
                const uint32_t update = word(table + 0x54u);
                const bool second = object == g_second;
                const uint16_t type = *reinterpret_cast<const uint16_t *>(rdram + ((object + 0x2FEu) & 0x01FFFFFEu));
                const bool enemy = type >= 0x200u && type < 0x300u;
                word(kPlayerPointer) = g_first;
                if (second)
                {
                    word(kPlayerPointer) = g_second;
                    swapInput();
                }
                else if (enemy && g_second != 0u && !g_fallen[1] && (g_fallen[0] || distanceSquared(object, g_second) < distanceSquared(object, g_first)))
                    word(kPlayerPointer) = g_second;
                SET_GPR_U32(ctx, 4, object + static_cast<int32_t>(delta));
                SET_GPR_U32(ctx, 5, object);
                SET_GPR_S32(ctx, 17, static_cast<int32_t>(entry));      // MoveObj's s1: this entry
                SET_GPR_S32(ctx, 16, static_cast<int32_t>(entry + 4u)); // and s0: the next
                SET_GPR_U32(ctx, 31, 0x30F16Cu);
                ctx->pc = update;
                const bool cosmetic = type == kEffectsType; // its particles differ between PCs
                const uint32_t counterOffset = enemy ? netplayFrameCounterOffset() : 0u;
                if (cosmetic)
                    swapRandom();
                word(kFrameCounter) += counterOffset;
                // Set before the call: a switch can also leave by an exception thrown through here.
                g_cutPass = true;
                g_cutInputSwapped = second;
                g_cutRandomSwapped = cosmetic;
                g_cutCounterAdded = counterOffset;
                g_updating = object;
                runtime->lookupFunction(update)(rdram, ctx, runtime);
                g_updating = 0u;
                if (ctx->pc != 0x30F16Cu || runtime->eeScheduler().unwinding() || runtime->eeScheduler().transferPending())
                    return; // cut short: the context stays as it is, for the thread to resume in the update. shortcut: no net snapshot this frame
                g_cutPass = g_cutInputSwapped = g_cutRandomSwapped = false;
                g_cutCounterAdded = 0u;
                word(kFrameCounter) -= counterOffset;
                if (cosmetic)
                    swapRandom();
                if (second)
                    swapInput();
                word(object + 0x2F0u) &= 0xFFFFFFFCu;
                if (enemy)
                    addToSnapshot(snapshot, object);
            }
            word(kPlayerPointer) = g_first;
            snapshot.fallen = (g_fallen[0] ? 1u : 0u) | (g_fallen[1] ? 2u : 0u);
            netplaySnapshot(snapshot);
            *ctx = saved;
            word(kGameFlags) |= kObjectsStopped;
            g_moveObjects(rdram, ctx, runtime);
            word(kGameFlags) &= ~kObjectsStopped;
        }
    }

    namespace
    {
        void roomLoadTogether(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t room = GPR_U32(ctx, 5) & 0xFFFFu;
            if (room >= kFirstGameplayRoom || room == kEndingRoom)
            {
                g_first = g_second = 0u; // the last room's are about to go
                g_ownRandomOn = netplayRoomStart(rdram, ctx, runtime, room, bossRushNextFight());
                if (g_ownRandomOn)
                {
                    const uint32_t *state = &word(kRandomState);
                    std::copy(state, state + kRandomWords, g_ownRandom);
                    g_ownRandom[kRandomWords] = word(kRandomPlace);
                }
            }
            g_loadSlot(rdram, ctx, runtime);
        }

        // Everything that decides the game happens in Move (func_0030EEE8): the enemy manager, hits, object updates. There both PCs must see
        // the same player, random numbers and frame count. Outside it, drawing and the HUD see this PC's Gene.
        GuestFunction g_gamePhase = nullptr;

        void gamePhaseShared(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_first == 0u || !g_ownRandomOn)
            {
                g_gamePhase(rdram, ctx, runtime);
                return;
            }
            word(kPlayerPointer) = g_first;
            swapRandom();
            g_gamePhase(rdram, ctx, runtime);
            swapRandom();
            word(kPlayerPointer) = localGene();
        }
    }

    bool showdownBegin()
    {
        // Only with two players really there (the owner: the versus fight "should not exist in a 1 player build. At the
        // end of a one-player game, it should just go straight to credits"): a second Gene in the room, and online both PCs
        // together. Else the door goes on to the ending, as alone.
        if (!g_enabled || g_showdownDone || g_first == 0u || g_second == 0u || (netplayOn() && !netplayTogether()))
            return false;
        g_showdown = true;
        g_showdownDone = true;
        g_wins[0] = g_wins[1] = 0;
        g_roundEnd = 0;
        setDoubleGodHand(true); // the Devil Hand: the other arm too
        GH_INFO(Game, "showdown: begins");
        return true;
    }

    int showdownRoomCode()
    {
        if (g_winner >= 0)
            return kWinnerCode + g_winner;
        return g_showdown ? kRoundCode + g_wins[0] * 10 + g_wins[1] : -1;
    }

    void showdownForget()
    {
        g_showdown = false;
        g_showdownDone = false;
        g_winner = -1;
        setNote("");
    }

    uint32_t secondPlayerObject()
    {
        return g_second;
    }

    void secondPlayerRedrawNote()
    {
        ps2_host_display::setOverlayNote(g_note.c_str());
    }

    bool secondPlayerView(float *target, float *eye)
    {
        if (!netplayIsSecondPlayer() || g_second == 0u || g_first == 0u)
            return false;
        // The game's camera follows the first Gene on both PCs, since what happens depends on it. Only the picture on the second player's
        // PC is taken from behind the second Gene: as far back and as high as the game's camera, swinging round after him.
        static float yaw = 0.0f;
        static uint32_t following = 0u;
        const float *gene = position(g_second);
        const float *first = position(g_first);
        const float fromX = eye[0] - target[0], fromZ = eye[2] - target[2];
        const float reach = std::sqrt(fromX * fromX + fromZ * fromZ);
        const float height = eye[1] - target[1], aim = target[1] - first[1];
        const float facing = *reinterpret_cast<const float *>(g_rdram + ((g_second + kFacing) & 0x01FFFFFCu));
        const float behind = facing + 3.14159265f;
        if (following != g_second)
        {
            following = g_second;
            yaw = behind;
        }
        yaw += std::remainder(behind - yaw, 6.28318531f) * kViewTurn;
        target[0] = gene[0];
        target[1] = gene[1] + aim;
        target[2] = gene[2];
        eye[0] = gene[0] + std::sin(yaw) * reach;
        eye[1] = target[1] + height;
        eye[2] = gene[2] + std::cos(yaw) * reach;
        return true;
    }

    void secondPlayerHostFallen(uint32_t fallen)
    {
        if (g_second == 0u)
            return;
        for (int index = 0; index < 2; ++index)
        {
            const bool down = (fallen >> index & 1u) != 0u;
            if (down && !g_fallen[index])
                knockDown(index);
            else if (!down && g_fallen[index])
            {
                g_fallen[index] = false;
                word((index ? g_second : g_first) + kPlayerState) = 0u;
            }
        }
    }

    void secondPlayerCorrect(uint32_t object, const float *by, int healthBy)
    {
        float *at = position(object);
        at[0] += by[0];
        at[1] += by[1];
        at[2] += by[2];
        health(object) = static_cast<int16_t>(health(object) + healthBy);
    }

    namespace
    {
        // Each round: facing each other across the arena, at full health, with all the God Hand orbs and a full tension gauge.
        // The arena's ENEMIES counter means nothing with none to fight.
        GuestFunction g_drawEnemyCounter = nullptr;
        // func_00124EC0(player) points the one shared camera at a player's body for a move (the parts camera of the global
        // cCamManager at 0x463050, through func_00138E38 and cPartsCamera_SetParts) and sets bit 2 of player+0x15F4, which
        // pl00_clearMotionCam later checks before putting the normal camera back. For the second Gene neither happens, so his
        // suplexes and other camera moves leave the camera on the first Gene (on both PCs, which must agree).
        GuestFunction g_partsCamera = nullptr;
        constexpr uint32_t kPartsCameraForPlayer = 0x124EC0u;

        void partsCameraFirstGeneOnly(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_second != 0u && GPR_U32(ctx, 4) == g_second)
            {
                static int logged = 0;
                if (logged < 20)
                {
                    ++logged;
                    std::fprintf(stderr, "[co-op] camera stays on the first Gene during a second Gene's move (ra %08x)\n",
                                 GPR_U32(ctx, 31));
                }
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_partsCamera(rdram, ctx, runtime);
        }

        // The other Gene's health in green above his head, as the game shows enemies' (the owner, 2026-11-18: "the 1p should
        // be able to see player 2s hp bar above their head like a normal enemy but green"); on each PC the other player's.
        // Drawn after the player's own bar (cCockPlBar's draw, 0x143998) with the game's 2D drawer (cScrSpriteDraw: drawInit
        // 0x2C54E8, drawPolyF 0x2C6590 with the context at *0x3C2FB0, as cCockEventEdge draws its strips), where
        // cCamera_getScreenPos (0x138470, the camera at *0x5CAFF0, as ScreenMarker uses it) puts his head.
        // GODHAND_COOP_PARTNER_BAR=0 turns it off.
        constexpr uint32_t kPlBarDraw = 0x143998u, kSpriteContext = 0x3C2FB0u, kDrawInit = 0x2C54E8u, kDrawPolyF = 0x2C6590u,
                           kScreenPos = 0x138470u, kCamera = 0x5CAFF0u, kScreenHeight = 0x3C118Cu;
        constexpr uint32_t kBarScratch = 0x8803E0u; // two vectors in Boss Rush's free scratch (boss_rush.cpp: kScratch + 0x3E0)
        GuestFunction g_plBarDraw = nullptr;

        // One call into the game from a hook; false if a thread switch cut it short (the caller must then stop at once:
        // the thread resumes in it, and it returns to `ra`, the hooked function's caller).
        // Runs on from ctx->pc until the code returns to `ra`: a function that ends in a tail jump hands the jump's target back
        // (direct_tail_calls is off), and the scheduler would run it next. False if a thread switch cut it short.
        bool runUntil(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t ra)
        {
            for (int hops = 0; hops < 64; ++hops)
            {
                if (runtime->eeScheduler().unwinding() || runtime->eeScheduler().transferPending())
                    return false;
                if (ctx->pc == ra)
                    return true;
                if (ctx->pc == 0u || !runtime->hasFunction(ctx->pc))
                    return false;
                runtime->lookupFunction(ctx->pc)(rdram, ctx, runtime);
            }
            return false;
        }

        bool callFromHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, uint32_t ra)
        {
            SET_GPR_U32(ctx, 31, ra);
            ctx->pc = address;
            runtime->lookupFunction(address)(rdram, ctx, runtime);
            return runUntil(rdram, ctx, runtime, ra);
        }

        void drawRect(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t ra, uint32_t color, float x, float y, float w, float h, bool &ok)
        {
            if (!ok)
                return;
            SET_GPR_U32(ctx, 4, word(kSpriteContext));
            SET_GPR_U32(ctx, 5, color);
            ctx->f[12] = x, ctx->f[13] = y, ctx->f[14] = w, ctx->f[15] = h;
            ok = callFromHook(rdram, ctx, runtime, kDrawPolyF, ra);
        }

        void playerBarThenPartner(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            g_plBarDraw(rdram, ctx, runtime);
            static const bool on = [] { const char *v = std::getenv("GODHAND_COOP_PARTNER_BAR"); return !(v && *v == '0'); }();
            const uint32_t other = localGene() == g_first ? g_second : g_first;
            if (!runUntil(rdram, ctx, runtime, ra))
                return; // cut short (the thread resumes in it) or somewhere we do not follow: nothing more here
            if (!on || other == 0u || g_first == 0u || g_showdown || word(kSpriteContext) == 0u || word(kCamera) == 0u)
                return;
            const R5900Context saved = *ctx;
            SET_GPR_U32(ctx, 4, word(kSpriteContext));
            bool ok = callFromHook(rdram, ctx, runtime, kDrawInit, ra);
            constexpr float kLift = 1.9f; // just over his head (seen in the alley)
            const float *at = position(other);
            float *head = reinterpret_cast<float *>(rdram + kBarScratch), *screen = head + 4;
            head[0] = at[0], head[1] = at[1] + kLift, head[2] = at[2], head[3] = 1.0f;
            SET_GPR_U32(ctx, 4, kBarScratch + 16u);
            SET_GPR_U32(ctx, 5, word(kCamera));
            SET_GPR_U32(ctx, 6, kBarScratch);
            if (ok)
                ok = callFromHook(rdram, ctx, runtime, kScreenPos, ra);
            const int16_t now = *reinterpret_cast<const int16_t *>(rdram + ((other + kHealth) & 0x01FFFFFEu));
            const int16_t most = *reinterpret_cast<const int16_t *>(rdram + ((other + kMaxHealth) & 0x01FFFFFEu));
            const float screenHeight = static_cast<float>(word(kScreenHeight));
            if (ok && screen[2] > 0.0f && most > 0 && screenHeight > 0.0f)
            {
                constexpr uint32_t back = 0xFF000000u, fill = 0xFF00C000u; // 0xAABBGGRR: black, green
                constexpr float kWidth = 48.0f, kHeight = 4.0f;
                const float x = screen[0] - kWidth * 0.5f, y = screen[1] * 448.0f / screenHeight;
                const float part = std::clamp(static_cast<float>(now) / static_cast<float>(most), 0.0f, 1.0f);
                // No two pieces overlap: the sprites do not come out in the order they are given (a back drawn first hid
                // the fill).
                if (part > 0.0f)
                    drawRect(rdram, ctx, runtime, ra, fill, x, y, kWidth * part, kHeight, ok);
                if (part < 1.0f)
                    drawRect(rdram, ctx, runtime, ra, back, x + kWidth * part, y, kWidth * (1.0f - part), kHeight, ok);
                drawRect(rdram, ctx, runtime, ra, back, x - 1.0f, y - 1.0f, kWidth + 2.0f, 1.0f, ok);
                drawRect(rdram, ctx, runtime, ra, back, x - 1.0f, y + kHeight, kWidth + 2.0f, 1.0f, ok);
                drawRect(rdram, ctx, runtime, ra, back, x - 1.0f, y, 1.0f, kHeight, ok);
                drawRect(rdram, ctx, runtime, ra, back, x + kWidth, y, 1.0f, kHeight, ok);
            }
            if (ok)
                *ctx = saved; // else the thread resumes in the cut call, which returns to the caller
        }

        void enemyCounterUnlessShowdown(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_showdown)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_drawEnemyCounter(rdram, ctx, runtime);
        }

        void startRound(uint8_t *rdram)
        {
            static const char *apartText = std::getenv("GODHAND_SHOWDOWN");
            const float apart = apartText && std::atof(apartText) > 0.0 ? static_cast<float>(std::atof(apartText)) : kShowdownApart;
            const float *start = position(g_first);
            const float x = start[0];
            for (int index = 0; index < 2; ++index)
            {
                const uint32_t gene = index ? g_second : g_first;
                position(gene)[0] = x + (index ? apart : -apart) * 0.5f;
                position(gene)[1] = start[1];
                // Off the line between them: the camera is behind a Gene, who would hide the other completely.
                position(gene)[2] = start[2] + (index ? kShowdownSideways : 0.0f);
                *reinterpret_cast<float *>(rdram + ((gene + kFacing) & 0x01FFFFFCu)) = index ? -1.5708f : 1.5708f;
                health(gene) = *reinterpret_cast<const int16_t *>(rdram + ((gene + kMaxHealth) & 0x01FFFFFEu));
            }
            const uint32_t save = word(kSave);
            rdram[(save + 0x156u) & 0x01FFFFFFu] = 6u;
            // The Tension gauge, which R2 spends on God Hand. Both Genes draw on the same one.
            *reinterpret_cast<float *>(rdram + kTensionNow) = *reinterpret_cast<const float *>(rdram + kTensionMax);
            for (uint32_t orb = 0u; orb < 6u; ++orb)
                rdram[(save + kGodItems + orb) & 0x01FFFFFFu] = 1u;
            const std::string note = "ROUND " + std::to_string(g_wins[0] + g_wins[1] + 1) + "   PLAYER 1: " + std::to_string(g_wins[0]) + "   PLAYER 2: " + std::to_string(g_wins[1]);
            setNote(note);
        }
    }

    void secondPlayerFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_enabled)
            return;
        netplayFrame();
        // Online, the two start together without anyone changing room (the owner, 2026-11-18: "you shouldnt have to change
        // room to start playing together"): once the second player is in the game and waiting, the host's PC reloads the
        // room it is in, which is where a session starts (the save, the seed and the frame count go across at a room start),
        // and the second player follows. Once per wait; GODHAND_NET_AUTO_START=0: only at the host's next room change.
        static int waitingFrames = 0;
        static const bool autoStart = [] { const char *v = std::getenv("GODHAND_NET_AUTO_START"); return !(v && *v == '0'); }();
        waitingFrames = netplayPartnerWaiting() ? waitingFrames + 1 : 0;
        if (autoStart && waitingFrames == 120 && g_first != 0u && !g_showdown && word(kCurrentRoom) >= kFirstGameplayRoom)
        {
            GH_INFO(Game, "net: the second player is waiting; starting this room again for both");
            jumpToRoom(rdram, ctx, runtime, word(kCurrentRoom));
        }
        // The second player goes where the host goes.
        uint32_t hostRoom = 0u;
        int hostFight = -1;
        if (g_first != 0u && word(kCurrentRoom) >= kFirstGameplayRoom && netplayHostMoved(hostRoom, hostFight))
        {
            if (hostFight >= kWinnerCode)
            {
                g_winner = hostFight - kWinnerCode;
                g_showdown = false;
                g_showdownDone = true;
                setDoubleGodHand(false);
                jumpToRoom(rdram, ctx, runtime, hostRoom);
            }
            else if (hostFight >= kRoundCode)
            {
                g_wins[0] = (hostFight - kRoundCode) / 10;
                g_wins[1] = (hostFight - kRoundCode) % 10;
                g_showdown = true;
                g_showdownDone = true;
                g_roundEnd = 0;
                setDoubleGodHand(true);
                bossRushArenaForTwo(rdram, ctx, runtime);
            }
            else if (hostFight > 0)
                bossRushFollowHost(rdram, ctx, runtime, hostFight);
            else
                jumpToRoom(rdram, ctx, runtime, hostRoom);
            return;
        }
        // GODHAND_SHOWDOWN_CLOSE=1 (test): the first Gene stays where the second can hit him, as a script does not walk after him.
        static const bool keepClose = std::getenv("GODHAND_SHOWDOWN_CLOSE") != nullptr;
        if (keepClose && g_showdown && g_second != 0u && g_roundEnd == 0)
        {
            position(g_first)[0] = position(g_second)[0] - 0.6f;
            position(g_first)[2] = position(g_second)[2];
        }
        if (g_showdown && g_roundEnd > 0 && --g_roundEnd == 0 && !netplayIsSecondPlayer())
        {
            const int top = std::max(g_wins[0], g_wins[1]);
            if (top >= kRoundsToWin)
            {
                g_winner = g_wins[0] > g_wins[1] ? 0 : 1;
                g_showdown = false;
                setDoubleGodHand(false);
                jumpToRoom(rdram, ctx, runtime, kEndingRoom);
            }
            else
                bossRushArenaForTwo(rdram, ctx, runtime);
            return;
        }
        if (g_wanted && g_second == 0u && --g_createIn <= 0)
        {
            g_wanted = false;
            const R5900Context saved = *ctx;
            SET_GPR_U32(ctx, 4, kPlayerType);
            runtime->lookupFunction(kCreateObject)(rdram, ctx, runtime);
            const uint32_t created = GPR_U32(ctx, 2);
            *ctx = saved;
            if (created == 0u)
            {
                GH_WARN(Game, "co-op: no room for the second Gene here");
                return;
            }
            g_second = created;
            SET_GPR_U32(ctx, 4, g_second);
            runtime->lookupFunction(kPlayerInit)(rdram, ctx, runtime);
            *ctx = saved;
            word(kPlayerPointer) = localGene();
            const float *from = position(g_first);
            float *to = position(g_second);
            to[0] = from[0] + 2.0f;
            to[1] = from[1];
            to[2] = from[2];
            health(g_second) = health(g_first);
            GH_INFO(Game, "co-op: second Gene created");
            if (g_showdown)
                startRound(rdram);
            return;
        }
        // Standing by a fallen Gene for two seconds brings him back, for one God Hand orb, or half of the other's health without one.
        if (g_second == 0u || g_fallen[0] == g_fallen[1] || g_showdown)
            return;
        const uint32_t fallen = g_fallen[0] ? g_first : g_second, other = g_fallen[0] ? g_second : g_first;
        g_reviving = distanceSquared(fallen, other) < kReviveDistance * kReviveDistance ? g_reviving + 1 : 0;
        if (g_reviving >= kReviveFrames)
        {
            int16_t gets = static_cast<int16_t>(std::max<int>(1, *reinterpret_cast<const int16_t *>(rdram + ((fallen + kMaxHealth) & 0x01FFFFFEu)) / 2));
            if (rdram[(word(kSave) + kGodItems) & 0x01FFFFFFu] != 0u)
            {
                const R5900Context saved = *ctx;
                SET_GPR_U32(ctx, 4, kSave);
                ctx->pc = kUseGodItem;
                runtime->lookupFunction(kUseGodItem)(rdram, ctx, runtime);
                *ctx = saved;
            }
            else
            {
                gets = static_cast<int16_t>(std::max<int>(1, health(other) / 2));
                health(other) = gets;
            }
            health(fallen) = gets;
            word(fallen + kPlayerState) = 0u;
            g_fallen[0] = g_fallen[1] = false;
            g_reviving = 0;
            GH_INFO(Game, "co-op: revived");
        }
    }

    bool gameRunUntil(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t ra)
    {
        return runUntil(rdram, ctx, runtime, ra);
    }

    bool gameCallFromHook(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, uint32_t ra)
    {
        return callFromHook(rdram, ctx, runtime, address, ra);
    }

    void installSecondPlayer(PS2Runtime &runtime)
    {
        const char *coop = std::getenv("GODHAND_COOP");
        // Frame rates above 60 are for one player only (user, 2026-11-05): no second Gene and no online play.
        if (const char *fps = std::getenv("GODHAND_FPS"); fps && std::atoi(fps) > 60)
        {
            const char *net = std::getenv("GODHAND_NET");
            if ((coop && *coop == '1') || (net && *net))
                GH_WARN(Game, "co-op: two players need 60 FPS or less; playing alone at " << fps << " FPS");
            return;
        }
        installNetplay();
        if (!netplayOn() && (!coop || *coop != '1'))
            return;
        g_enabled = true;
        g_rdram = runtime.memory().getRDRAM();
        FunctionHooks &hooks = FunctionHooks::instance();
        g_mergeInput = runtime.lookupFunction(kMergeInput);
        g_buildInput = runtime.lookupFunction(kBuildInput);
        g_playerInit = runtime.lookupFunction(kPlayerInit);
        g_playerUpdate = runtime.lookupFunction(kPlayerUpdate);
        g_moveObjects = runtime.lookupFunction(kMoveObjects);
        if (netplayOn())
        {
            g_loadSlot = runtime.lookupFunction(kLoadSlot);
            hooks.replace(kLoadSlot, "net_room", &roomLoadTogether, ReplacementStatus::Native, "co-op");
            g_gamePhase = runtime.lookupFunction(kGamePhase);
            hooks.replace(kGamePhase, "net_phase", &gamePhaseShared, ReplacementStatus::Native, "co-op");
        }
        g_playerDamage = runtime.lookupFunction(kPlayerDamage);
        g_giveHits = runtime.lookupFunction(0x1FCF20u);
        hooks.replace(kMergeInput, "coop_merge", &mergeInputBoth, ReplacementStatus::Native, "co-op");
        hooks.replace(kBuildInput, "coop_input", &buildInputBoth, ReplacementStatus::Native, "co-op");
        hooks.replace(kPlayerInit, "coop_init", &playerInitKept, ReplacementStatus::Native, "co-op");
        hooks.replace(kPlayerUpdate, "coop_update", &playerUpdateFallen, ReplacementStatus::Native, "co-op");
        hooks.replace(kPlayerDamage, "coop_damage", &playerDamaged, ReplacementStatus::Native, "co-op");
        hooks.replace(0x1FCF20u, "coop_hits", &giveHitsRecorded, ReplacementStatus::Native, "co-op");
        g_partsCamera = runtime.lookupFunction(kPartsCameraForPlayer);
        const char *ownCamera = std::getenv("GODHAND_COOP_P2_MOVE_CAMERA"); // =1: the second Gene's moves move the camera again
        if (g_partsCamera && !(ownCamera && *ownCamera == '1'))
            hooks.replace(kPartsCameraForPlayer, "coop_parts_camera", &partsCameraFirstGeneOnly, ReplacementStatus::Native, "co-op");
        g_drawEnemyCounter = runtime.lookupFunction(kDrawEnemyCounter);
        hooks.replace(kDrawEnemyCounter, "showdown_no_counter", &enemyCounterUnlessShowdown, ReplacementStatus::Native, "co-op");
        g_outOfView = runtime.lookupFunction(0x14B470u);
        hooks.replace(0x14B470u, "coop_in_view", &outOfViewNeverForFighters, ReplacementStatus::Native, "co-op");
        g_damageStep = runtime.lookupFunction(0x1FDFD8u);
        hooks.replace(0x1FDFD8u, "coop_our_hits", &damageStepThenOurHits, ReplacementStatus::Native, "co-op");
        hooks.replace(kMoveObjects, "coop_move", &updateObjectsOnePlayerEach, ReplacementStatus::Native, "co-op");
        if (std::getenv("GODHAND_SE_LOG"))
            for (const uint32_t call : {0x2CB968u, 0x2CB8A0u, 0x2CBA48u, 0x2B46F0u})
                hooks.observeEntry(call, "se_log", &logSoundCall);
        g_plBarDraw = runtime.lookupFunction(kPlBarDraw);
        hooks.replace(kPlBarDraw, "coop_partner_bar", &playerBarThenPartner, ReplacementStatus::Native, "co-op");
    }
}
