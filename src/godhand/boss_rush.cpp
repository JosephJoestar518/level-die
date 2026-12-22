#include "godhand/boss_rush.h"
#include "godhand/netplay.h"
#include "godhand/second_player.h"
#include "godhand/function_hooks.h"
#include "godhand/log.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/gs/gs_pcsx2_backend.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

// Boss rush: a title menu entry (once the game has been finished) that loads a save, opens the map screen where Gene is
// set up, and sends its Continue to the arena's battles on Normal, one after another, with no result screens between.
namespace godhand
{
    namespace
    {
        constexpr uint32_t kPlayerPointer = 0x747A94u;
        constexpr uint32_t kEnemyManager = 0x5864F0u;
        constexpr uint32_t kHealthOffset = 0x54Au;
        constexpr uint32_t kArenaBattles = 0x3BE8B0u; // 0x28 bytes each
        constexpr uint32_t kArenaWork = 0x568240u;
        constexpr uint32_t kCoreSave = 0x569B70u;
        constexpr uint32_t kDoor = 0x583EC0u;
        constexpr uint32_t kTitleRoom = 0x20u;
        constexpr uint32_t kEndingRoom = 0x23u;
        constexpr uint32_t kCurrentRoom = 0x747A50u;
        constexpr uint32_t kRoomJumpForce = 0x2C4578u; // also reloads the room it is called from
        constexpr uint32_t kDoorJump = 0x1FFF80u;
        constexpr uint32_t kArenaInit = 0x1EEA38u;
        constexpr uint32_t kArenaResult = 0x1EF180u;
        constexpr uint32_t kSetDifficulty = 0x1FA658u;
        constexpr uint32_t kIdTrans = 0x2AAC28u;
        constexpr uint32_t kGetIdWork = 0x2AA410u;
        constexpr uint32_t kTitleGameSel = 0x79A498u; // r020
        constexpr uint32_t kEnding = 0x799358u;       // r023
        constexpr uint32_t kPadPressed = 0x7474A0u + 0x1A0u;
        constexpr uint32_t kPadRepeat = 0x7474A0u + 0x1B0u;
        constexpr uint64_t kPadLeft = 0x08000000u, kPadRight = 0x04000000u, kPadSides = kPadLeft | kPadRight;
        constexpr uint64_t kPadConfirm = 0x8010000000ull;
        constexpr uint32_t kScratch = 0x880000u; // the unused RAM below heap A (see the DLL slots in function_hooks.cpp)
        constexpr uint32_t kPieces = kScratch + 0x1000u;
        constexpr uint32_t kPieceRoom = 0x10000u;

        // The fights, in order: "name: type,type,..." (enemy types as the room sets have them, hex), at most 5 enemies. All are
        // held in the arena room r04f through its battle 43, with a set of our own. boss_rush_list.txt beside the game replaces
        // this list.
        constexpr const char *kDefaultFights =
            "Mr. Gold and Mr. Silver: 244/44,244/4f\n"
            "Elvis: 203/50\n"
            "Three Evil Stooges: 206/1c,206/08,206/0b\n"
            "Elvis (rematch): 203/51\n"
            "Gorilla Mask: 279\n"
            "Mad Midget Five: 270/70,270/70,270/70,270/70,270/74\n"
            "Shannon: 252\n"
            "Three Evil Stooges (rematch): 206/1c,206/08,206/0b\n"
            "Azel: 256\n"
            "Dr. Ion: 278\n"
            "Ravel and Debussy: 25a/5a,25a/5b\n"
            "Aniki: 218\n"
            "Elvis (Demon Form): 260\n"
            "Mad Midget Five (rematch): 270/70,270/70,270/70,270/70,270/74\n"
            "Psychic Midget: 275\n"
            "Shannon (Demon Form): 264\n"
            "Dr. Ion (rematch): 278\n"
            "Great Sensei: 21f\n"
            "Belze (Demon Form): 265\n"
            "Gorilla Mask (rematch): 279\n"
            "Black Ninja: 213/17\n"
            "Afro Fist: 204/14\n"
            "Azel (rematch): 256\n"
            "Angra@801:\n"
            "Gene and Azel!2c: 256g,256\n";
        constexpr int kArenaBattle = 43;
        constexpr int kMaxEnemies = 5;
        struct Fight
        {
            std::string name;
            uint32_t types[kMaxEnemies] = {};
            int count = 0;
            int geneBodies = 0; // "256g": this enemy, with its own moves, wears the model of Gene
            uint32_t geneType = 0u;
            uint32_t music = 0u; // "name!music:" sets the battle music (hex, as in the arena table: 2c is the Azel fight)
            uint32_t room = 0u; // "name@room:" fights in that story room instead of the arena, with its own enemies if none are given
        };
        std::vector<Fight> g_fights;
        uint32_t g_arenaMusic = 0u;
        uint32_t g_storyRoom = 0u; // the story room of the fight under way, 0 in the arena

        uint8_t *g_rdram = nullptr;
        std::filesystem::path g_unlockFile;
        bool g_unlocked = false;
        GuestFunction g_arenaInit = nullptr, g_arenaResult = nullptr, g_doorJump = nullptr, g_idTrans = nullptr;
        GuestFunction g_titleGameSel = nullptr, g_ending = nullptr;

        int g_next = -1;          // index in g_fights of the next fight, -1 when no rush is running
        bool g_jumping = false;   // a jump is on its way, the old room is still running
        bool g_wanted = false;    // chosen on the title: the next jump into a stage goes to the first fight
        bool g_testStart = false; // GODHAND_BOSS_RUSH=1: start from gameplay once the game has been up 60 s
        int g_autoWin = 0;        // GODHAND_BOSS_RUSH_AUTOWIN=<seconds>: test, defeats each boss after that long
        int g_autoLose = 0;       // GODHAND_BOSS_RUSH_AUTOLOSE=<seconds>: test, knocks Gene out after that long
        uint32_t g_arena = 0u;
        bool g_fightChecked = false;
        bool g_modelDump = false, g_modelDumped = false;
        bool g_storyEnemies = false; // a story room's enemies have shown up
        std::chrono::steady_clock::time_point g_storyClear{};
        bool g_storyWoken = false;
        constexpr uint32_t kWakeEnemy = 0x295CE8u; // cEmWrap_StartAction: how the arena brings enemy n of the set in
        std::chrono::steady_clock::time_point g_fightStart{};

        bool g_titleSelected = false; // the cursor is on BOSS RUSH
        uint32_t g_titleBase = 0u;    // the title's cIDBase while its game select reads the pad, 0 otherwise

        uint32_t word(uint32_t address)
        {
            return *reinterpret_cast<const uint32_t *>(g_rdram + (address & 0x01FFFFFCu));
        }

        template <typename T>
        T &at(uint32_t address)
        {
            return *reinterpret_cast<T *>(g_rdram + (address & 0x01FFFFFFu));
        }

        // The arena's own way in: the battle's table entry, its number, and the save's arena mode bit, which makes r04e and
        // r04f load enemy set <battle id + 8> of the room (func_002A5EC0). Returns the room; the start point goes to `spot`.
        uint32_t prepareBattle(int battle, float *spot, float &angle)
        {
            const uint32_t entry = kArenaBattles + static_cast<uint32_t>(battle) * 0x28u;
            std::memcpy(&at<uint8_t>(kArenaWork + 0x18u), &at<uint8_t>(entry), 0x28u);
            at<int16_t>(kArenaWork + 0x10u) = static_cast<int16_t>(battle);
            const uint32_t save = word(kCoreSave);
            at<uint32_t>(save + 0xBA8u) = static_cast<uint32_t>(battle);
            at<uint32_t>(save + 0x14u) |= 0x04000000u;
            const uint32_t room = at<uint16_t>(entry + 2u);
            spot[1] = 0.0f;
            if (room == 0x4Eu)
            {
                spot[0] = -3.0f;
                spot[2] = 8.4f;
                angle = -3.14159274f;
            }
            else
            {
                spot[0] = 3.6f;
                spot[2] = 0.6f;
                angle = -1.58814f;
            }
            return room;
        }

        uint32_t g_customTypes[kMaxEnemies] = {};
        bool g_noEnemies = false;
        uint32_t g_skinType = 0u;
        int g_skinPending = 0;

        // A fight of the list: its enemies go to the set hook, and the battle wants that many wins.
        int prepareFight(int fight)
        {
            const Fight &entry = g_fights[static_cast<size_t>(fight)];
            for (int i = 0; i < kMaxEnemies; ++i)
                g_customTypes[i] = entry.types[i];
            at<uint16_t>(kArenaBattles + kArenaBattle * 0x28u + 0xAu) = static_cast<uint16_t>(entry.count);
            // The battle's own song, kept the first time (at install the game's data was not in memory yet), or the fight's.
            uint32_t &song = at<uint32_t>(kArenaBattles + kArenaBattle * 0x28u + 0x24u);
            if (g_arenaMusic == 0u)
                g_arenaMusic = song;
            song = entry.music != 0u ? entry.music : g_arenaMusic;
            g_skinPending = entry.geneBodies;
            g_skinType = entry.geneType;
            GH_INFO(Game, "boss rush: next is " << entry.name << ", song " << std::hex << song << std::dec);
            return kArenaBattle;
        }

        void loadFights(const std::filesystem::path &file)
        {
            std::stringstream text;
            if (std::ifstream custom(file); custom)
                text << custom.rdbuf();
            else
                text << kDefaultFights;
            for (std::string line; std::getline(text, line);)
            {
                const size_t colon = line.rfind(':');
                if (colon == std::string::npos || line[0] == '#')
                    continue;
                Fight fight;
                fight.name = line.substr(0, colon);
                if (const size_t at = fight.name.find('@'); at != std::string::npos)
                {
                    fight.room = static_cast<uint32_t>(std::strtoul(fight.name.c_str() + at + 1, nullptr, 16));
                    fight.name.resize(at);
                }
                if (const size_t mark = fight.name.find('!'); mark != std::string::npos)
                {
                    fight.music = static_cast<uint32_t>(std::strtoul(fight.name.c_str() + mark + 1, nullptr, 16));
                    fight.name.resize(mark);
                }
                std::stringstream types(line.substr(colon + 1));
                for (std::string type; fight.count < kMaxEnemies && std::getline(types, type, ',');)
                {
                    char *rest = nullptr;
                    uint32_t value = static_cast<uint32_t>(std::strtoul(type.c_str(), &rest, 16));
                    if (value < 0x200u || value >= 0x300u)
                        continue;
                    if (*rest == '/') // type/model, for the types that several enemies share
                        value |= (static_cast<uint32_t>(std::strtoul(rest + 1, nullptr, 16)) + 1u) << 16;
                    if (*rest == 'g')
                    {
                        ++fight.geneBodies;
                        fight.geneType = value;
                    }
                    fight.types[fight.count++] = value;
                }
                if (fight.count > 0 || fight.room != 0u)
                    g_fights.push_back(fight);
            }
            GH_INFO(Game, "boss rush: " << g_fights.size() << " fights");
        }

        void startFromHere(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, int battle)
        {
            const R5900Context saved = *ctx;
            const uint32_t position = GPR_U32(ctx, 29) - 0x100u;
            float angle = 0.0f;
            const uint32_t room = prepareBattle(battle, &at<float>(position), angle);
            ctx->f[12] = angle;
            SET_GPR_U32(ctx, 5, room);
            SET_GPR_U32(ctx, 6, position);
            SET_GPR_U32(ctx, 7, 0u);
            SET_GPR_U32(ctx, 8, 0x80000000u);
            SET_GPR_U32(ctx, 9, 1u); // +0x3A: go now instead of waiting for the player at the door
            runtime->lookupFunction(kRoomJumpForce)(rdram, ctx, runtime);
            *ctx = saved;
        }

        // Where r806 itself sends the player into r801; r806 has its floor at the same height.
        constexpr float kStoryStart[3] = {0.23f, 2.72f, 5.35f};
        constexpr float kStoryAngle = 3.1f;

        void startFight(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, int index)
        {
            const int battle = prepareFight(index);
            const uint32_t room = g_fights[static_cast<size_t>(index)].room;
            g_storyRoom = room;
            if (room == 0u)
            {
                startFromHere(rdram, ctx, runtime, battle);
                return;
            }
            at<uint32_t>(word(kCoreSave) + 0x14u) &= ~0x04000000u; // out of the arena's mode
            const R5900Context saved = *ctx;
            const uint32_t position = GPR_U32(ctx, 29) - 0x100u;
            std::memcpy(&at<float>(position), kStoryStart, sizeof(kStoryStart));
            ctx->f[12] = kStoryAngle;
            SET_GPR_U32(ctx, 5, room);
            SET_GPR_U32(ctx, 6, position);
            SET_GPR_U32(ctx, 7, 1u);
            SET_GPR_U32(ctx, 8, 0u);
            SET_GPR_U32(ctx, 9, 1u);
            runtime->lookupFunction(kRoomJumpForce)(rdram, ctx, runtime);
            *ctx = saved;
        }

        void setNormal(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const R5900Context saved = *ctx;
            SET_GPR_U32(ctx, 4, kCoreSave);
            SET_GPR_U32(ctx, 5, 1u);
            runtime->lookupFunction(kSetDifficulty)(rdram, ctx, runtime);
            *ctx = saved;
        }

        // A room's enemy set is "EMS\0", a count, 1, then 0x40 bytes per enemy: position, 1.0, angle at +0x14, the model at +0x29, type - 0x200
        // at +0x2A (most bosses: the same), its number at +0x2B. Arena fights can take a set of our own in place of the room's.
        constexpr uint32_t kSetEmData = 0x294C68u;
        constexpr uint32_t kCustomSet = kScratch + 0x400u;
        GuestFunction g_setEmData = nullptr;

        void loadSkinFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

        void setEmDataCustom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_customTypes[0] != 0u || g_noEnemies)
            {
                int count = 0;
                std::memset(&at<uint8_t>(kCustomSet), 0, 12u + kMaxEnemies * 0x40u);
                at<uint32_t>(kCustomSet) = 0x00534D45u;
                at<uint32_t>(kCustomSet + 8u) = 1u;
                for (; count < kMaxEnemies && g_customTypes[count] != 0u; ++count)
                {
                    const uint32_t record = kCustomSet + 12u + static_cast<uint32_t>(count) * 0x40u;
                    at<float>(record) = -3.0f;
                    at<float>(record + 8u) = 0.6f + static_cast<float>(count % 2 == 0 ? count : -count - 1) * 1.5f;
                    at<float>(record + 12u) = 1.0f;
                    at<float>(record + 0x14u) = 1.58814f;
                    at<uint8_t>(record + 0x29u) = static_cast<uint8_t>(g_customTypes[count] >> 16 ? (g_customTypes[count] >> 16) - 1u : g_customTypes[count] - 0x200u);
                    at<uint8_t>(record + 0x2Au) = static_cast<uint8_t>(g_customTypes[count] & 0xFFu);
                    at<uint8_t>(record + 0x2Bu) = static_cast<uint8_t>(count);
                }
                at<uint32_t>(kCustomSet + 4u) = static_cast<uint32_t>(count);
                SET_GPR_U32(ctx, 5, kCustomSet);
            }
            g_setEmData(rdram, ctx, runtime);
            loadSkinFile(rdram, ctx, runtime);
        }

        // A "g" enemy of the list is set up with the model and textures of Gene, keeping its own moves: there is no enemy Gene.
        constexpr uint32_t kSetupModel = 0x149738u, kPlayerClass = 0x41D220u;
        GuestFunction g_setupModel = nullptr;
        uint32_t g_geneModel[4] = {};

        // Skins (final steps, launcher: character selection): someone in an enemy's body, keeping their own skeleton use
        // and moves. GODHAND_SKIN_P1 (player 1), GODHAND_SKIN_P2 (the second Gene) and GODHAND_SKIN_ENEMIES (every enemy):
        // <type>[/<model>], hex, as in the fight list. A Gene's skin is borrowed from an enemy of that type and model when
        // the room sets one up before him; otherwise, and for the enemies always, the model and textures come from the
        // type's file, read into the skin buffer. GODHAND_MODEL_LOG=1: each model setup (object type, class, a1..a3, the
        // caller).
        struct Skin
        {
            const char *who;
            uint32_t type = 0u, modelNo = 0u; // e.g. 0x203 and 0x250 (0x200 | the model)
            enum class Read { Off, Idle, Header, Body, Done, Failed } stage = Read::Off;
            uint32_t base = 0u, wanted = 0u;          // its part of the skin buffer, and the bytes of the read in flight
            uint32_t offset = 0u;                     // the read's offset in the file
            std::chrono::steady_clock::time_point started{};
            int tries = 0;
            uint32_t bufModel = 0u, bufTextures = 0u; // once Done
            uint32_t model = 0u, look = 0u, a2 = 0u, a3 = 0u, a4 = 0u; // what a Gene wears in this room
        };
        enum SkinIndex { kSkinP1, kSkinP2, kSkinEnemies, kSkinCount };
        Skin g_skins[kSkinCount] = {{"player 1"}, {"the second Gene"}, {"the enemies"}};
        uint32_t g_skinUsed = 0u; // bytes of the skin buffer the skins read so far take

        // Skins in any room. An enemy file (em/emXX.dat, XX = its type) is a package: u32 count N, N offsets, then N 4-byte
        // tags ("TM3" textures, "MD" model, then motions and the rest), as SearchData 0x31CCF0 reads it. Loading the whole
        // file into the room heap (4.4 MB for Azel) left the room's cutscene no room and hung the game, so only the part
        // from the model's or the textures' start (whichever is first) to the end of the later one is read, by the game's
        // own cDvd_ReadToBuffer: t0 = bytes, t1 = the byte offset in the file (the job's +0x70, which its read seeks to,
        // func_00201840), into the free RAM between the DLL slots and Boss Rush's scratch. It is ours, so it stays across
        // rooms: read once. One read at a time (the path at kSkinPath is shared); the skins take turns, in index order.
        constexpr uint32_t kDvd = 0x583F20u, kReadToBuffer = 0x200B88u, kCharIndex = 0x2DDEA0u;
        constexpr uint32_t kSkinBuffer = 0x7E0000u, kSkinBufferEnd = kScratch, kSkinPath = kScratch + 0x380u;
        constexpr uint32_t kSkinHeader = 0x10000u; // the first read: the offsets and tags (N up to 8191)
        constexpr uint32_t kMark = 0xDEADBEEFu;

        uint32_t callGame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t address, uint32_t a0, uint32_t a1,
                          uint32_t a2 = 0u, uint32_t a3 = 0u, uint32_t t0 = 0u, uint32_t t1 = 0u)
        {
            const R5900Context saved = *ctx;
            SET_GPR_U32(ctx, 4, a0);
            SET_GPR_U32(ctx, 5, a1);
            SET_GPR_U32(ctx, 6, a2);
            SET_GPR_U32(ctx, 7, a3);
            SET_GPR_U32(ctx, 8, t0);
            SET_GPR_U32(ctx, 9, t1);
            SET_GPR_U32(ctx, 10, 0u);
            SET_GPR_U32(ctx, 11, 0u);
            runtime->lookupFunction(address)(rdram, ctx, runtime);
            const uint32_t result = GPR_U32(ctx, 2);
            *ctx = saved;
            return result;
        }

        // Queues a read of `bytes` from `offset` of the file at kSkinPath to the skin's part of the buffer; nothing waits
        // for it. The game's cDvd_Check says 0 as soon as the job is handed on, before the data lands, and its frame wait
        // does not wait when called from here (a spin hung the game), so arrival is seen in the data itself: marks in the
        // last two words of the range, which the read overwrites. A file that holds both marks there never counts as read.
        bool startSkinRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, Skin &skin, uint32_t offset, uint32_t bytes)
        {
            skin.wanted = (bytes + 3u) & ~3u;
            skin.offset = offset;
            skin.started = std::chrono::steady_clock::now();
            at<uint32_t>(skin.base + skin.wanted - 4u) = kMark;
            at<uint32_t>(skin.base + skin.wanted - 8u) = ~kMark;
            return callGame(rdram, ctx, runtime, kReadToBuffer, kDvd, kSkinPath, skin.base, 0u, bytes, offset / 0x800u) != 0u;
        }

        bool skinReadLanded(const Skin &skin)
        {
            return word(skin.base + skin.wanted - 4u) != kMark || word(skin.base + skin.wanted - 8u) != ~kMark;
        }

        // The `index`-th entry tagged `tag` of the package header at `base`, as an offset into the file (0: none).
        uint32_t packageEntry(uint32_t base, uint32_t count, const char *tag, uint32_t index)
        {
            for (uint32_t entry = 1u; entry <= count; ++entry)
                if (std::strncmp(&at<char>(base + 4u * count + 4u * entry), tag, 4) == 0 && index-- == 0u)
                    return word(base + 4u * entry);
            return 0u;
        }

        // Steps the reads along; called from the room's enemy set-up and from every model set-up, so they finish while
        // rooms load. One try each: Failed stays.
        void loadSkinFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            Skin *pending = nullptr;
            for (Skin &skin : g_skins)
                if (skin.stage == Skin::Read::Idle || skin.stage == Skin::Read::Header || skin.stage == Skin::Read::Body)
                {
                    pending = &skin;
                    break;
                }
            // Not before a gameplay room (0x747A50 >= 0x40): reads asked for on the title screen never arrived.
            constexpr uint32_t kCurrentRoom = 0x747A50u, kFirstGameplayRoom = 0x40u;
            if (!pending || word(kCurrentRoom) < kFirstGameplayRoom)
                return;
            Skin &skin = *pending;
            if (skin.stage == Skin::Read::Idle)
                for (const Skin &other : g_skins)
                    if (&other != &skin && other.stage == Skin::Read::Done && other.type == skin.type && other.modelNo == skin.modelNo)
                    {
                        skin.bufModel = other.bufModel; // the same skin twice (Elvis for you and the enemies): one copy
                        skin.bufTextures = other.bufTextures;
                        skin.stage = Skin::Read::Done;
                        GH_INFO(Game, "skin for " << skin.who << ": the same as for " << other.who);
                        return;
                    }
            if (skin.stage == Skin::Read::Idle)
            {
                skin.base = kSkinBuffer + g_skinUsed;
                std::snprintf(&at<char>(kSkinPath), 0x40u, "em/em%02x.dat", skin.type & 0xFFu);
                const bool room = skin.base + kSkinHeader <= kSkinBufferEnd;
                skin.stage = room && startSkinRead(rdram, ctx, runtime, skin, 0u, kSkinHeader) ? Skin::Read::Header : Skin::Read::Failed;
                if (skin.stage == Skin::Read::Failed)
                    GH_WARN(Game, "skin for " << skin.who << ": " << &at<char>(kSkinPath) << (room ? " could not be read" : ": the skin buffer is full"));
                else
                    GH_INFO(Game, "skin for " << skin.who << ": reading " << &at<char>(kSkinPath));
                return;
            }
            if (!skinReadLanded(skin))
            {
                // A room change can drop the game's queued reads: ask again after 10 s.
                if (std::chrono::steady_clock::now() - skin.started > std::chrono::seconds(10))
                {
                    if (++skin.tries > 3)
                    {
                        skin.stage = Skin::Read::Failed;
                        GH_WARN(Game, "skin for " << skin.who << ": " << &at<char>(kSkinPath) << " never arrived");
                    }
                    else
                    {
                        std::snprintf(&at<char>(kSkinPath), 0x40u, "em/em%02x.dat", skin.type & 0xFFu);
                        startSkinRead(rdram, ctx, runtime, skin, skin.offset, skin.wanted);
                        GH_INFO(Game, "skin for " << skin.who << ": read again (" << skin.tries << ")");
                    }
                }
                return;
            }
            if (skin.stage == Skin::Read::Body)
            {
                skin.stage = Skin::Read::Done;
                g_skinUsed += (skin.wanted + 0x3Fu) & ~0x3Fu;
                if (skin.tries > 0)
                    GH_INFO(Game, "skin for " << skin.who << ": the body arrived after " << skin.tries << " retries");
                GH_INFO(Game, "skin for " << skin.who << ": " << &at<char>(kSkinPath) << ", 0x" << std::hex << skin.wanted
                                          << " bytes read: model " << skin.bufModel << ", textures " << skin.bufTextures
                                          << "; buffer used 0x" << g_skinUsed << " of 0x" << (kSkinBufferEnd - kSkinBuffer));
                return;
            }
            skin.stage = Skin::Read::Failed; // until the header checks out
            const uint32_t count = word(skin.base);
            uint32_t index = callGame(rdram, ctx, runtime, kCharIndex, skin.type, skin.modelNo);
            const bool headerOk = count > 0u && 8u * count + 4u <= kSkinHeader;
            if (headerOk && packageEntry(skin.base, count, "MD", index) == 0u)
            {
                // the index is for enemies of class cEm00; other files keep theirs first
                GH_INFO(Game, "skin: " << &at<char>(kSkinPath) << " has no model at index " << std::hex << index << ", taking the first");
                index = 0u;
            }
            const uint32_t model = headerOk ? packageEntry(skin.base, count, "MD", index) : 0u;
            const uint32_t textures = model != 0u ? packageEntry(skin.base, count, "TM3", index) : 0u;
            uint32_t end = 0u; // where the later of the two ends: the next entry's start
            for (uint32_t entry = 1u; entry <= count; ++entry)
                if (const uint32_t start = word(skin.base + 4u * entry); start > std::max(model, textures) && (end == 0u || start < end))
                    end = start;
            if (end == 0u && textures != 0u)
            {
                // the model comes last: it ends with the file, whose size the disc's file table gives (as cDvd_ReadToBuffer
                // asks it: FindEntryValue(0x580D40, path, &size, &place))
                constexpr uint32_t kFileTable = 0x580D40u, kFindEntry = 0x1FF9C0u, kSize = kScratch + 0x3C0u;
                if (static_cast<int32_t>(callGame(rdram, ctx, runtime, kFindEntry, kFileTable, kSkinPath, kSize, kSize + 4u)) >= 0)
                    end = word(kSize);
            }
            const uint32_t from = std::min(model, textures) & ~0x7FFu; // from a sector's start
            if (textures == 0u || end <= from || skin.base + (end - from) > kSkinBufferEnd)
            {
                // shortcut: skins that do not fit what is left of the 640 KB buffer are not loaded; a Gene's still works in
                // a room that has that enemy (borrowed). Upgrade: a bigger buffer.
                GH_WARN(Game, "skin for " << skin.who << ": " << &at<char>(kSkinPath) << " model " << std::hex << model << " textures "
                                          << textures << " end " << end << ": does not fit what is left of the skin buffer");
                return;
            }
            if (!startSkinRead(rdram, ctx, runtime, skin, from, end - from))
            {
                GH_WARN(Game, "skin for " << skin.who << ": " << &at<char>(kSkinPath) << " could not be read");
                return;
            }
            skin.stage = Skin::Read::Body;
            skin.tries = 0;
            GH_INFO(Game, "skin for " << skin.who << ": header read, now 0x" << std::hex << (end - from) << " bytes from 0x" << from);
            skin.bufModel = skin.base + (model - from); // used only once Done
            skin.bufTextures = skin.base + (textures - from);
        }

        void setupModelSkin(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t object = GPR_U32(ctx, 4);
            const uint32_t type = at<uint16_t>(object + 0x2FEu), objectClass = word(object + 0x214u);
            static const bool modelLog = std::getenv("GODHAND_MODEL_LOG") != nullptr;
            if (modelLog)
                std::fprintf(stderr, "[model] setup type %03x class %08x a1 %08x a2 %08x a3 %08x a4 %08x from %08x%s\n", type,
                             objectClass, GPR_U32(ctx, 5), GPR_U32(ctx, 6), GPR_U32(ctx, 7), GPR_U32(ctx, 8), GPR_U32(ctx, 31),
                             object == secondPlayerObject() ? " (second Gene)" : "");
            // Gene's coat is an object of its own (type 101, pl01.dat), set up right after its Gene; on a skin it would hang
            // Gene's coat from the other body. A skinned Gene's coat gets no model (cModel_setupModel's own "no model"
            // case) and so is not drawn. It names no owner at set-up, hence the order.
            static bool hideNextCoat = false;
            if (hideNextCoat && type == 0x101u)
            {
                hideNextCoat = false;
                SET_GPR_U32(ctx, 5, 0u);
                g_setupModel(rdram, ctx, runtime);
                GH_INFO(Game, "skin: a skinned Gene's coat is left off");
                return;
            }
            if (g_skinPending > 0 && type == g_skinType && g_geneModel[0] != 0u)
            {
                --g_skinPending;
                SET_GPR_U32(ctx, 5, g_geneModel[0]);
                GH_INFO(Game, "boss rush: enemy takes the gene model");
                g_setupModel(rdram, ctx, runtime);
                at<uint32_t>(object + 0x284u) = word(word(kPlayerPointer) + 0x284u);
                return;
            }
            loadSkinFile(rdram, ctx, runtime);
            if (type >= 0x200u && type < 0x2A0u)
            {
                // An enemy. Its own model is kept for a Gene whose skin it is (type and model number, +0x564 = 0x200 |
                // the model), unless the enemies' skin replaces it: then the Genes use the buffer's copy.
                static const bool loadOnly = std::getenv("GODHAND_SKIN_P2_LOAD") != nullptr; // study: never borrow
                Skin &enemies = g_skins[kSkinEnemies];
                const bool reskin = enemies.stage == Skin::Read::Done;
                Skin *borrower[2] = {};
                for (int i = kSkinP1; i <= kSkinP2; ++i)
                    if (!loadOnly && !reskin && g_skins[i].type == type && word(object + 0x564u) == g_skins[i].modelNo)
                    {
                        borrower[i] = &g_skins[i];
                        borrower[i]->model = GPR_U32(ctx, 5);
                        borrower[i]->a2 = GPR_U32(ctx, 6), borrower[i]->a3 = GPR_U32(ctx, 7), borrower[i]->a4 = GPR_U32(ctx, 8);
                    }
                if (reskin)
                {
                    SET_GPR_U32(ctx, 5, enemies.bufModel);
                    SET_GPR_U32(ctx, 6, enemies.bufTextures);
                    SET_GPR_U32(ctx, 7, 0u);
                    SET_GPR_U32(ctx, 8, 0u);
                }
                g_setupModel(rdram, ctx, runtime);
                for (Skin *skin : borrower)
                    if (skin)
                    {
                        skin->look = at<uint32_t>(object + 0x284u);
                        GH_INFO(Game, "skin: the model of type " << std::hex << type << " kept for " << skin->who);
                    }
                return;
            }
            const bool second = object != 0u && object == secondPlayerObject();
            const bool gene = objectClass == kPlayerClass && !second;
            if (gene)
            {
                g_skins[kSkinP1].model = g_skins[kSkinP2].model = 0u; // a new room: kept models belonged to the last one
                g_geneModel[0] = GPR_U32(ctx, 5);
                g_geneModel[1] = GPR_U32(ctx, 6);
                g_geneModel[2] = GPR_U32(ctx, 7);
                g_geneModel[3] = GPR_U32(ctx, 8);
            }
            Skin *skin = second ? &g_skins[kSkinP2] : gene ? &g_skins[kSkinP1] : nullptr;
            if (skin && skin->type != 0u && skin->model == 0u && skin->stage == Skin::Read::Done)
            {
                skin->model = skin->bufModel; // no enemy of the skin in this room: the copy in the skin buffer
                skin->a2 = skin->bufTextures;
                skin->a3 = skin->a4 = skin->look = 0u;
            }
            if (skin && skin->type != 0u && skin->model != 0u)
            {
                SET_GPR_U32(ctx, 5, skin->model);
                // GODHAND_SKIN_P2_ALL=0 (study): only the model, as Boss Rush gives Gene's to an enemy (textures came wrong).
                static const bool all = [] { const char *v = std::getenv("GODHAND_SKIN_P2_ALL"); return !(v && *v == '0'); }();
                if (all)
                {
                    SET_GPR_U32(ctx, 6, skin->a2);
                    SET_GPR_U32(ctx, 7, skin->a3);
                    SET_GPR_U32(ctx, 8, skin->a4);
                }
                g_setupModel(rdram, ctx, runtime);
                if (skin->look != 0u) // borrowed from an enemy of the room; a loaded skin keeps what the setup gave
                    at<uint32_t>(object + 0x284u) = skin->look;
                GH_INFO(Game, "skin: " << skin->who << " wears the model of type " << std::hex << skin->type);
                hideNextCoat = true;
                return;
            }
            g_setupModel(rdram, ctx, runtime);
        }

        // GODHAND_SKIN_* = <type>[/<model>], hex. Enemies only (0x200..0x29F): they share Gene's rig. The town's people
        // (ema*, 0x2A0 on) are simpler models on rigs of their own, and Gene's moves bend them wrong (Olivia lost her
        // skirt; the owner, 2026-11-18: keep only skins that share Gene's rig).
        void readSkinSetting(const char *variable, Skin &skin)
        {
            const char *text = std::getenv(variable);
            if (!text || !*text)
                return;
            char *rest = nullptr;
            const uint32_t type = static_cast<uint32_t>(std::strtoul(text, &rest, 16));
            const uint32_t model = *rest == '/' ? static_cast<uint32_t>(std::strtoul(rest + 1, nullptr, 16)) : type;
            if (type < 0x200u || type >= 0x2A0u)
            {
                GH_WARN(Game, "skin: " << variable << "=" << text << " is not an enemy that shares Gene's rig; left out");
                return;
            }
            skin.type = type;
            skin.modelNo = 0x200u | (model & 0xFFu);
            skin.stage = Skin::Read::Idle;
            GH_INFO(Game, "skin for " << skin.who << ": type " << std::hex << type << ", model " << skin.modelNo);
        }

        // Every fight of a rush starts with full health, a retry too: it used to keep what the save had (11 of a full bar in
        // the owner's), so the same rush was easy or hopeless by the save it was started from.
        void fullHealth()
        {
            constexpr uint32_t kMaxHealth = 0x548u;
            for (const uint32_t player : {word(kPlayerPointer), secondPlayerObject()})
                if (player != 0u && at<int16_t>(player + kMaxHealth) > 0)
                    at<int16_t>(player + kHealthOffset) = at<int16_t>(player + kMaxHealth);
        }

        void arenaInitRush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_next >= 0)
            {
                g_arena = GPR_U32(ctx, 4);
                g_jumping = false;
                g_fightChecked = false;
                g_fightStart = std::chrono::steady_clock::now();
                fullHealth();
                const uint32_t player = word(kPlayerPointer);
                GH_INFO(Game, "boss rush: fight " << g_next << " of " << g_fights.size() << ", player health "
                                                  << (player ? at<int16_t>(player + kHealthOffset) : -1));
            }
            g_arenaInit(rdram, ctx, runtime);
        }

        void arenaResultRush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_next < 0)
            {
                g_arenaResult(rdram, ctx, runtime);
                return;
            }
            if (netplayIsSecondPlayer())
            {
                ctx->pc = GPR_U32(ctx, 31); // the host moves on, and this PC with it
                return;
            }
            if (g_next >= static_cast<int>(g_fights.size()))
            {
                if (!g_jumping)
                {
                    g_jumping = true;
                    g_customTypes[0] = 0u;
                    GH_INFO(Game, "boss rush: complete, to the ending");
                    jumpToRoom(rdram, ctx, runtime, kEndingRoom);
                    g_next = -1;
                }
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            if (!g_jumping)
            {
                g_jumping = true;
                startFight(rdram, ctx, runtime, g_next++);
            }
            ctx->pc = GPR_U32(ctx, 31);
        }

        // The showdown: one kill wanted and none to make, so the fight only ends when second_player.cpp ends it. Its song is Devil May Sly.
        constexpr uint32_t kShowdownMusic = 0x2Cu;

        void prepareArenaForTwo()
        {
            std::fill(std::begin(g_customTypes), std::end(g_customTypes), 0u);
            g_noEnemies = true;
            g_next = -1;
            g_storyRoom = 0u;
            g_skinPending = 0;
            at<uint16_t>(kArenaBattles + kArenaBattle * 0x28u + 0xAu) = 1u;
            at<uint32_t>(kArenaBattles + kArenaBattle * 0x28u + 0x24u) = kShowdownMusic;
        }

        // During a rush, the story rooms' scenes do not play: one fight straight after another.
        constexpr uint32_t kEventPlayStartWait = 0x296370u;
        GuestFunction g_eventPlay = nullptr;
        void eventPlayRush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (g_next >= 0 && g_storyRoom != 0u)
            {
                ctx->pc = GPR_U32(ctx, 31);
                return;
            }
            g_eventPlay(rdram, ctx, runtime);
        }

        // The map screen's Continue is a jump into a stage room: it goes to the first fight instead. Rooms below 0x100 (the
        // casino) keep working.
        void doorJumpRush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t door = GPR_U32(ctx, 4);
            // Every way into a fight comes through here, the knockout Retry too.
            if (g_next > 0 && g_next <= static_cast<int>(g_fights.size()))
                g_skinPending = g_fights[static_cast<size_t>(g_next - 1)].geneBodies;
            const uint16_t target = at<uint16_t>(door + 0x14u);
            if (g_wanted && door == kDoor && target >= 0x100u && target != 0xFFFFu)
            {
                g_wanted = false;
                g_next = 0;
                g_jumping = true;
                setNormal(rdram, ctx, runtime);
                float angle = 0.0f;
                at<uint16_t>(door + 0x14u) = static_cast<uint16_t>(prepareBattle(prepareFight(g_next++), &at<float>(door + 4u), angle));
                at<float>(door + 0x10u) = angle;
                GH_INFO(Game, "boss rush: start, in place of room 0x" << std::hex << target << std::dec);
            }
            // The story's own exits: r801's win goes to the ending and r806's to r801. The list decides instead, and the last
            // win of all goes to the ending and its song.
            else if (g_next >= 0 && door == kDoor && g_storyRoom != 0u && !g_jumping && (target == kEndingRoom || target == 0x801u))
            {
                g_jumping = true;
                if (g_next < static_cast<int>(g_fights.size()))
                {
                    startFight(rdram, ctx, runtime, g_next++);
                    ctx->pc = GPR_U32(ctx, 31);
                    return;
                }
                GH_INFO(Game, "boss rush: complete, to the ending");
                at<uint16_t>(door + 0x14u) = kEndingRoom;
                g_customTypes[0] = 0u;
                g_next = -1;
                g_storyRoom = 0u;
            }
            // Giving up at the knockout screen goes back to where the save was: for a rush, the title.
            else if (g_next >= 0 && door == kDoor && !g_jumping && target >= 0x100u && target != 0xFFFFu && target != g_storyRoom)
            {
                GH_INFO(Game, "boss rush: given up");
                at<uint16_t>(door + 0x14u) = kTitleRoom;
                g_customTypes[0] = 0u;
                g_next = -1;
                g_storyRoom = 0u;
            }
            // With two players, the way to the ending goes through their last fight.
            if (door == kDoor && at<uint16_t>(door + 0x14u) == kEndingRoom && showdownBegin())
            {
                prepareArenaForTwo();
                float angle = 0.0f;
                at<uint16_t>(door + 0x14u) = static_cast<uint16_t>(prepareBattle(kArenaBattle, &at<float>(door + 4u), angle));
                at<float>(door + 0x10u) = angle;
            }
            else if (door == kDoor && at<uint16_t>(door + 0x14u) == kTitleRoom)
                showdownForget();
            g_doorJump(rdram, ctx, runtime);
        }

        // ---- title menu ------------------------------------------------------------------------------------------
        // The title font has no such words, so BOSS RUSH is cut letter by letter from the PRESS START BUTTON art on the title
        // page, the same lettering as its row. Like the items of the row that art is three pieces over each other (ids 5, 4,
        // 3): the letters, their outline and their glow, each a band of the texture. Everything is drawn from copies of them.
        struct ArtLayer
        {
            uint32_t id;
            float v0, v1, height;
        };
        constexpr ArtLayer kArtLayers[3] = {{3u, 0.86f, 1.0f, 72.0f}, {4u, 0.76f, 0.86f, 47.0f}, {5u, 0.67f, 0.76f, 44.0f}};
        constexpr float kArtUnitsPerU = 375.0f / 0.76f;
        struct ArtLetter
        {
            float u0, u1;
        };
        constexpr ArtLetter kLetterB{0.460f, 0.507f}, kLetterO{0.615f, 0.647f}, kLetterS{0.273f, 0.304f};
        constexpr ArtLetter kLetterR{0.377f, 0.413f}, kLetterU{0.507f, 0.541f}, kLetterT{0.413f, 0.449f};

        constexpr float kRowLeft = 64.0f, kRowRight = 444.0f;
        float g_rushAt = 0.0f;
        float g_rushX = 0.0f, g_rushScale = 0.0f, g_rushLight = 0.0f; // eased, as the items of the row slide and light up
        uint32_t g_rushEnteredFrom = 0u; // the game's choice when BOSS RUSH was reached: 0 (NEW GAME) or 2 (OPTIONS)
        uint32_t g_titleArt[3] = {};
        uint32_t g_extraPieces = 0u;

        // One more piece on the title list: a copy of a piece with another place and crop.
        void addPiece(uint32_t from, float x, float y, float u0, float v0, float u1, float v1, float width, float height, uint32_t colour)
        {
            const uint32_t piece = g_extraPieces;
            g_extraPieces += 0xACu;
            std::memcpy(&at<uint8_t>(piece), &at<uint8_t>(from), 0xACu);
            at<uint32_t>(piece + 0x20u) = 0u;       // no parent
            at<uint8_t>(piece + 0x29u) = 0xFFu;
            at<uint8_t>(piece + 0x2Au) = 0xFFu;     // no id
            at<uint32_t>(piece + 0x2Cu) &= 0x5FFFFFFFu; // shown
            at<float>(piece + 0x38u) = x;
            at<float>(piece + 0x3Cu) = y;
            at<float>(piece + 0x40u) = 1.0f;
            at<float>(piece + 0x44u) = 1.0f;
            at<uint32_t>(piece + 0x4Cu) = colour;
            at<float>(piece + 0x50u) = x;
            at<float>(piece + 0x54u) = y;
            at<float>(piece + 0x58u) = 1.0f;
            at<float>(piece + 0x5Cu) = 1.0f;
            at<uint32_t>(piece + 0x64u) = colour;
            at<float>(piece + 0x68u) = width;
            at<float>(piece + 0x6Cu) = height;
            at<float>(piece + 0x70u) = u0;
            at<float>(piece + 0x74u) = v0;
            at<float>(piece + 0x78u) = u1;
            at<float>(piece + 0x7Cu) = v1;
        }

        void addArt(int layer, float x, float y, float u0, float v0, float u1, float v1, float width, float height, uint32_t colour)
        {
            addPiece(g_titleArt[layer], x, y, u0, v0, u1, v1, width, height, colour);
        }

        // The row word BOSS RUSH stands in for, read each frame: its size (+0x40), its glow's alpha and its letters' alpha
        // (the +0x4C colours of ids 0x31 + 3 * place and 0x33 + 3 * place), so BOSS RUSH grows, lights and pulses with the row.
        struct RowLook
        {
            float scale = 0.6f, glow = 0.0f, letters = 128.0f;
        };

        void addBossRush(const RowLook &look)
        {
            if (g_rushScale == 0.0f)
            {
                g_rushX = g_rushAt;
                g_rushScale = look.scale;
                g_rushLight = look.glow;
            }
            g_rushX += (g_rushAt - g_rushX) * 0.2f;
            g_rushScale += (look.scale - g_rushScale) * 0.2f;
            g_rushLight += (look.glow - g_rushLight) * 0.2f;

            const float scale = g_rushScale;
            // The row's lettering is narrower than the PRESS START BUTTON art: measured on screen, the art drawn this way came
            // out 1.7 times as wide as NEW GAME and a little taller.
            constexpr float kNarrow = 0.62f, kLower = 0.92f;
            const ArtLetter *word1[] = {&kLetterB, &kLetterO, &kLetterS, &kLetterS};
            const ArtLetter *word2[] = {&kLetterR, &kLetterU, &kLetterS};
            const auto width = [&](const ArtLetter &letter) { return (letter.u1 - letter.u0) * kArtUnitsPerU * scale * kNarrow; };
            float total = width(kLetterU) + 12.0f * scale * kNarrow; // H and the space
            for (const ArtLetter *letter : word1)
                total += width(*letter);
            for (const ArtLetter *letter : word2)
                total += width(*letter);
            const auto drawWord = [&](int layer, float dx, float dy, uint32_t colour) {
                const ArtLayer &art = kArtLayers[layer];
                const float height = art.height * scale * kLower, y = 394.0f + dy;
                float x = g_rushX - total * 0.5f + dx;
                const auto put = [&](const ArtLetter &letter) {
                    const float w = width(letter);
                    addArt(layer, x + w * 0.5f, y, letter.u0, art.v0, letter.u1, art.v1, w, height, colour);
                    x += w;
                };
                for (const ArtLetter *letter : word1)
                    put(*letter);
                x += 12.0f * scale * kNarrow;
                for (const ArtLetter *letter : word2)
                    put(*letter);
                // That art has no H. The one of the GOD HAND logo, on the same texture, is small enough at this size.
                const float w = width(kLetterU);
                addArt(layer, x + w * 0.5f, y, 0.024f, 0.324f, 0.229f, 0.599f, w, height * 0.62f, colour);
            };
            // No glow yet: the art's glow band is one blur over the whole PRESS START BUTTON line, so a crop per letter
            // showed as boxes, and the row's glow pieces are whole lit words. The owner is drawing a BOSS RUSH image.
            const uint32_t letters = static_cast<uint32_t>(std::clamp(look.letters, 0.0f, 128.0f));
            drawWord(2, 0.0f, 0.0f, (letters << 24) | 0x808080u);
        }

        // The owner's BOSS RUSH art (tools/menu_font/make_menu_texture.py puts it in the title words' texture, in the
        // unused GALLERY place, and the PCSX2 renderer reads it from menu_textures/): drawn by a copy of the row word's own
        // piece, so it lights, pulses, grows and fades as the row's words do. Without it, the word cut from the title art.
        bool g_rushArt = false;
        constexpr float kGalleryU0 = 0.569f, kGalleryV0 = 0.771f, kGalleryU1 = 1.0f, kGalleryV1 = 0.932f;

        // The template word's place and size fields (y, scales, width and height, current and target), eased into so
        // BOSS RUSH grows and shrinks as the row's words do when the choice changes.
        constexpr uint32_t kEasedFields[] = {0x3Cu, 0x40u, 0x44u, 0x54u, 0x58u, 0x5Cu, 0x68u, 0x6Cu};
        float g_rushFields[std::size(kEasedFields)] = {};
        bool g_rushFieldsSet = false;

        void addBossRushArt(uint32_t from, const RowLook &look)
        {
            if (!g_rushFieldsSet)
            {
                g_rushX = g_rushAt;
                g_rushLight = look.glow;
                for (size_t i = 0; i < std::size(kEasedFields); ++i)
                    g_rushFields[i] = at<float>(from + kEasedFields[i]);
                g_rushFieldsSet = true;
            }
            g_rushX += (g_rushAt - g_rushX) * 0.2f;
            g_rushLight += (look.glow - g_rushLight) * 0.2f;
            const uint32_t piece = g_extraPieces;
            g_extraPieces += 0xACu;
            std::memcpy(&at<uint8_t>(piece), &at<uint8_t>(from), 0xACu);
            at<uint8_t>(piece + 0x29u) = 0xFFu;
            at<uint8_t>(piece + 0x2Au) = 0xFFu; // no id
            at<float>(piece + 0x38u) = g_rushX;
            at<float>(piece + 0x50u) = g_rushX;
            for (size_t i = 0; i < std::size(kEasedFields); ++i)
            {
                g_rushFields[i] += (at<float>(from + kEasedFields[i]) - g_rushFields[i]) * 0.2f;
                at<float>(piece + kEasedFields[i]) = g_rushFields[i];
            }
            const uint8_t alpha = static_cast<uint8_t>(std::clamp(g_rushLight, 0.0f, 128.0f));
            at<uint8_t>(piece + 0x4Fu) = alpha;
            at<uint8_t>(piece + 0x67u) = alpha;
            at<float>(piece + 0x70u) = kGalleryU0;
            at<float>(piece + 0x74u) = kGalleryV0;
            at<float>(piece + 0x78u) = kGalleryU1;
            at<float>(piece + 0x7Cu) = kGalleryV1;
        }

        void idTransRush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            loadSkinFile(rdram, ctx, runtime); // the skins' reads step along every frame, not only at model set-ups
            const uint32_t base = GPR_U32(ctx, 4);
            if (g_titleBase == 0u || base != g_titleBase)
            {
                g_idTrans(rdram, ctx, runtime);
                return;
            }
            // The list is swapped for a longer copy for this one call, so cIDBase_trans draws the letters like its own.
            const R5900Context saved = *ctx;
            for (int layer = 0; layer < 3; ++layer)
            {
                SET_GPR_U32(ctx, 4, base);
                SET_GPR_U32(ctx, 5, kArtLayers[layer].id);
                runtime->lookupFunction(kGetIdWork)(rdram, ctx, runtime);
                g_titleArt[layer] = GPR_U32(ctx, 2);
            }
            *ctx = saved;
            const uint32_t list = word(base + 4u), count = word(base + 0xCu);
            if (g_titleArt[0] == 0u || g_titleArt[1] == 0u || g_titleArt[2] == 0u || count == 0u || count * 0xACu > kPieceRoom)
            {
                g_idTrans(rdram, ctx, runtime);
                return;
            }
            std::memcpy(&at<uint8_t>(kPieces), &at<uint8_t>(list), count * 0xACu);
            g_extraPieces = kPieces + count * 0xACu;
            for (uint32_t &art : g_titleArt)
                art += kPieces - list;
            // The row is a carousel of three: the choice in the middle, its neighbours at the sides. BOSS RUSH makes it four,
            // so one place stays out of sight, on the copy only: NEW GAME, LOAD GAME, OPTIONS, BOSS RUSH, and round again.
            const uint32_t choice = word(base - 0x80u + 0x14u);
            // How BOSS RUSH looks: chosen, as the row's middle word (the game still has one there); else as a side word.
            RowLook look;
            uint32_t lookWord = 0u; // that word's own drawn piece (id 0x31 + 3 * place), BOSS RUSH art's template
            const uint32_t lookPlace = g_titleSelected ? choice % 3u : (choice + 1u) % 3u;
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t piece = list + i * 0xACu;
                const uint8_t id = at<uint8_t>(piece + 0x2Au);
                if (id == 0x31u + 3u * lookPlace)
                {
                    look.glow = static_cast<float>(at<uint8_t>(piece + 0x4Fu));
                    lookWord = piece;
                }
                else if (id == 0x33u + 3u * lookPlace)
                {
                    look.letters = static_cast<float>(at<uint8_t>(piece + 0x4Fu));
                    look.scale = at<float>(piece + 0x40u);
                }
            }
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t piece = kPieces + i * 0xACu;
                const uint8_t id = at<uint8_t>(piece + 0x2Au);
                if (id < 0x31u || id > 0x39u)
                    continue;
                const uint32_t place = (id - 0x31u) / 3u;
                if (g_titleSelected)
                {
                    const float x = place == 0u ? kRowRight : kRowLeft;
                    at<float>(piece + 0x38u) = x;
                    at<float>(piece + 0x50u) = x;
                    at<float>(piece + 0x58u) = 0.6f;
                    at<uint8_t>(piece + 0x67u) = place == 1u ? 0u : std::min<uint8_t>(at<uint8_t>(piece + 0x67u), 0x18u);
                }
                else if ((choice == 2u && place == 0u) || (choice == 0u && place == 2u))
                    at<uint8_t>(piece + 0x67u) = 0u;
            }
            if (g_titleSelected || choice != 1u)
                g_rushAt = g_titleSelected ? 254.0f : choice == 2u ? kRowRight : kRowLeft;
            else
                g_rushAt = 0.0f;
            if (g_rushAt != 0.0f && g_rushArt && lookWord != 0u)
                addBossRushArt(lookWord, look);
            else if (g_rushAt != 0.0f)
                addBossRush(look);
            at<uint32_t>(base + 4u) = kPieces;
            at<uint32_t>(base + 0xCu) = (g_extraPieces - kPieces) / 0xACu;
            g_idTrans(rdram, ctx, runtime);
            at<uint32_t>(base + 4u) = list;
            at<uint32_t>(base + 0xCu) = count;
        }

        // r020's game select: step 1 of it reads the pad. While BOSS RUSH is chosen the row does not see left and right, and
        // confirm goes through Load Game, which is how Gene's save arrives.
        void titleGameSelRush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!g_unlocked)
            {
                g_titleGameSel(rdram, ctx, runtime);
                return;
            }
            const uint32_t title = GPR_U32(ctx, 4);
            const uint8_t step = at<uint8_t>(title + 2u);
            uint64_t &pressed = at<uint64_t>(kPadPressed);
            uint64_t &repeat = at<uint64_t>(kPadRepeat);
            const uint64_t pressedBefore = pressed, repeatBefore = repeat;
            if (step == 1u)
            {
                g_wanted = false;
                g_next = -1;
                g_storyRoom = 0u;
                g_customTypes[0] = 0u;
                // BOSS RUSH is the fourth place of the row: after OPTIONS, and before NEW GAME going the other way.
                uint32_t &choice = at<uint32_t>(title + 0x14u);
                const uint64_t moved = repeat & kPadSides;
                const bool stepRight = (moved & kPadRight) != 0u, stepLeft = (moved & kPadLeft) != 0u;
                bool swallow = false;
                // The game slides its row only for a press it sees. Leaving BOSS RUSH back the way it came, the row is still
                // where it was (the press is kept from the game); going on round, the game gets the press and slides its row
                // (NEW GAME -> OPTIONS or back), which a plain change of the choice did not (the middle stayed empty).
                if (g_titleSelected)
                {
                    if (stepRight || stepLeft)
                    {
                        g_titleSelected = false;
                        swallow = g_rushEnteredFrom == 0u ? stepRight : stepLeft;
                    }
                }
                else if ((stepRight && choice == 2u) || (stepLeft && choice == 0u))
                {
                    g_titleSelected = true;
                    g_rushEnteredFrom = choice;
                    swallow = true;
                }
                if (swallow || g_titleSelected)
                {
                    pressed &= ~kPadSides;
                    repeat &= ~kPadSides;
                }
                if (g_titleSelected)
                {
                    if ((pressed & kPadConfirm) != 0u && at<uint32_t>(title + 8u) >= 3u)
                    {
                        at<uint32_t>(title + 0x14u) = 1u;
                        g_wanted = true;
                        GH_INFO(Game, "boss rush: chosen on the title");
                    }
                }
            }
            g_titleGameSel(rdram, ctx, runtime);
            if (step == 1u)
            {
                pressed = pressedBefore;
                repeat = repeatBefore;
            }
            const uint8_t stepNow = at<uint8_t>(title + 2u);
            g_titleBase = (stepNow == 1u || stepNow == 2u) && at<uint8_t>(title + 1u) == 2u ? title + 0x80u : 0u;
        }

        void endingUnlock(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (!std::filesystem::exists(g_unlockFile))
            {
                std::ofstream(g_unlockFile) << "Boss Rush unlocked: the game was finished.\n";
                GH_INFO(Game, "boss rush: unlocked");
            }
            g_unlocked = true;
            g_ending(rdram, ctx, runtime);
        }
    }

    void bossRushArenaForTwo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        prepareArenaForTwo();
        startFromHere(rdram, ctx, runtime, kArenaBattle);
    }

    void jumpToRoom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t room)
    {
        if (room == kEndingRoom)
        {
            if (showdownBegin())
            {
                bossRushArenaForTwo(rdram, ctx, runtime);
                return;
            }
            g_noEnemies = false;
        }
        // 0x2TTTT: enemy type TTTT alone in the arena (survey of what can spawn there).
        if (room >= 0x20000u)
        {
            // 0x3TTMM: type 0x2TT, model MM.
            g_customTypes[0] = room >= 0x30000u ? (0x200u + ((room >> 8) & 0xFFu)) | (((room & 0xFFu) + 1u) << 16) : room & 0xFFFFu;
            g_customTypes[1] = 0u;
            startFromHere(rdram, ctx, runtime, 43);
            return;
        }
        if (room > 0xFFFFu)
        {
            startFromHere(rdram, ctx, runtime, static_cast<int>(room & 0xFFFFu));
            return;
        }
        const R5900Context saved = *ctx;
        const uint32_t position = GPR_U32(ctx, 29) - 0x100u;
        auto *spot = &at<float>(position);
        spot[0] = spot[1] = spot[2] = 0.0f;
        ctx->f[12] = 0.0f;
        SET_GPR_U32(ctx, 5, room);
        SET_GPR_U32(ctx, 6, position);
        SET_GPR_U32(ctx, 7, 0u);
        SET_GPR_U32(ctx, 8, 0u);
        SET_GPR_U32(ctx, 9, 1u);
        runtime->lookupFunction(kRoomJumpForce)(rdram, ctx, runtime);
        *ctx = saved;
    }

    int bossRushNextFight()
    {
        const int showdown = showdownRoomCode();
        return showdown >= 0 ? showdown : g_next;
    }

    void bossRushFollowHost(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, int nextFight)
    {
        g_next = nextFight - 1;
        g_jumping = true;
        setNormal(rdram, ctx, runtime);
        GH_INFO(Game, "boss rush: following the host to fight " << g_next);
        startFight(rdram, ctx, runtime, g_next++);
    }

    namespace
    {
        // Sound test (for the character sounds; GODHAND_SOUND_TEST=<group>:<first>-<last>[:<enemy type>], hex): the
        // enemies stand still and each sound of the group plays once, 2 s apart, its number on screen, so that the owner
        // can say which are voices (shouts, pain) and which are hits and steps. Group 1 is an enemy's own bank (that type's,
        // if given: cSnd_SeCall_2CBA48 finds it through him, his +0x564), group 0 the shared one, played at Gene. Driven from
        // the sound system's frame step (installed only with the setting).
        void soundTestFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t ra)
        {
            static const char *setting = std::getenv("GODHAND_SOUND_TEST");
            if (!setting || !*setting || word(kPlayerPointer) == 0u || word(kCurrentRoom) < 0x40u)
                return;
            // <group>:<first>-<last>[:<type>], or <group>:<a>,<b>,<c>... (a list, e.g. the sounds Gene's moves call)
            static unsigned group = 0u, only = 0u; // only: that enemy type
            static std::vector<unsigned> sounds;
            static size_t played = 0u;
            static bool parsed = false;
            if (!parsed)
            {
                parsed = true;
                unsigned first = 0u, last = 0x40u;
                if (std::strchr(setting, ','))
                {
                    std::sscanf(setting, "%x", &group);
                    for (const char *at = std::strchr(setting, ':'); at && *at; at = std::strchr(at + 1, ','))
                        sounds.push_back(static_cast<unsigned>(std::strtoul(at + 1, nullptr, 16)));
                }
                else
                {
                    std::sscanf(setting, "%x:%x-%x:%x", &group, &first, &last, &only);
                    for (unsigned n = first; n <= last; ++n)
                        sounds.push_back(n);
                }
            }
            constexpr uint32_t kSoundManager = 0x5FEE00u, kObjectSound = 0x2CBA48u, kSkipUpdate = 0x8000u;
            {
                // The enemies stand still (MoveObj skips an object with this bit). Not Gene: this runs from his camera.
                const uint32_t list = word(0x754C30u);
                for (uint32_t entry = word(list + 4u); entry != word(list + 8u); entry += 4u)
                    if (const uint16_t type = at<uint16_t>(word(entry) + 0x2FEu); type >= 0x200u && type < 0x300u)
                        at<uint32_t>(word(entry) + 0x250u) |= kSkipUpdate;
            }
            static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            const auto now = std::chrono::steady_clock::now();
            if (played >= sounds.size() || now < next)
                return;
            const unsigned number = sounds[played];
            uint32_t source = word(kPlayerPointer);
            if (group != 0u)
            {
                source = 0u;
                const uint32_t list = word(0x754C30u);
                for (uint32_t entry = word(list + 4u); entry != word(list + 8u) && source == 0u; entry += 4u)
                    if (const uint16_t type = at<uint16_t>(word(entry) + 0x2FEu); type >= 0x200u && type < 0x2A0u && (only == 0u || type == only))
                        source = word(entry);
                if (source == 0u)
                    return; // no such enemy here (yet): wait for one
            }
            next = now + std::chrono::seconds(2);
            char note[96];
            std::snprintf(note, sizeof(note), "SOUND TEST: GROUP %X  NUMBER %02X  (%zu OF %zu)", group, number, played + 1u, sounds.size());
            ps2_host_display::setOverlayNote(note);
            GH_INFO(Game, "sound test: group " << std::hex << group << " number " << number << (source ? "" : " (no one to play it)"));
            if (++played >= sounds.size())
                ps2_host_display::setOverlayNote("SOUND TEST: DONE");
            const R5900Context saved = *ctx;
            SET_GPR_U32(ctx, 4, kSoundManager);
            SET_GPR_U32(ctx, 5, group);
            SET_GPR_U32(ctx, 6, number);
            SET_GPR_U32(ctx, 7, source);
            for (int reg = 8; reg <= 11; ++reg)
                SET_GPR_U32(ctx, reg, 0u);
            if (gameCallFromHook(rdram, ctx, runtime, kObjectSound, ra))
                *ctx = saved; // else cut short: the thread resumes in the call, which returns to `ra`
        }
    }

    namespace
    {
        // The sound test runs after the sound system's own frame step, which comes every frame whatever the camera does
        // (Boss Rush's frame hook runs from the player's camera, which a knocked-down Gene changes).
        constexpr uint32_t kSoundUpdate = 0x2CA470u;
        GuestFunction g_soundUpdate = nullptr;
        void soundUpdateThenTest(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t ra = GPR_U32(ctx, 31);
            g_soundUpdate(rdram, ctx, runtime);
            if (!gameRunUntil(rdram, ctx, runtime, ra))
                return; // cut short: the thread resumes in it
            soundTestFrame(rdram, ctx, runtime, ra);
        }
    }

    void bossRushFrame(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const auto now = std::chrono::steady_clock::now();
        if (g_testStart && netplayIsSecondPlayer())
            g_testStart = false;
        if (g_testStart && now >= g_fightStart)
        {
            g_testStart = false;
            if (std::getenv("GODHAND_SHOWDOWN") && showdownBegin())
            {
                bossRushArenaForTwo(rdram, ctx, runtime);
                return;
            }
            g_next = 0;
            g_jumping = true;
            setNormal(rdram, ctx, runtime);
            GH_INFO(Game, "boss rush: test start");
            startFight(rdram, ctx, runtime, g_next++);
        }
        // Landed in a story room (the arena says so through its battle's start).
        if (g_jumping && g_next >= 0 && g_storyRoom != 0u && (word(kCurrentRoom) & 0xFFFFu) == g_storyRoom)
        {
            g_jumping = false;
            g_fightChecked = true;
            g_storyWoken = false;
            g_storyEnemies = false;
            g_fightStart = now;
            fullHealth();
            GH_INFO(Game, "boss rush: in room 0x" << std::hex << g_storyRoom << std::dec);
        }
        // Story rooms: with their scenes skipped, their scripts neither bring the enemies nor see them fall, so this does.
        if (g_next >= 0 && !g_jumping && g_storyRoom != 0u)
        {
            uint32_t present = 0u, alive = 0u;
            uint32_t node = word(kEnemyManager + 0x500u);
            for (uint32_t count = 0u; node != 0u && count < 64u; ++count, node = word(node + 4u))
                if (const uint32_t fighter = word(node + 8u))
                {
                    ++present;
                    if (at<int16_t>(fighter + kHealthOffset) > 0)
                        ++alive;
                }
            if (!g_storyWoken && now - g_fightStart >= std::chrono::seconds(1))
            {
                g_storyWoken = true;
                GH_INFO(Game, "boss rush: waking the enemies of the room");
                const R5900Context saved = *ctx;
                const uint32_t request = GPR_U32(ctx, 29) - 0x100u;
                for (uint32_t number = 0u; number < static_cast<uint32_t>(kMaxEnemies); ++number)
                {
                    std::memset(&at<uint8_t>(request), 0, 0x10u);
                    at<uint8_t>(request) = static_cast<uint8_t>(number);
                    SET_GPR_U32(ctx, 4, request);
                    SET_GPR_U32(ctx, 29, request - 0x40u);
                    runtime->lookupFunction(kWakeEnemy)(rdram, ctx, runtime);
                    *ctx = saved;
                }
            }
            if (alive > 0u)
            {
                g_storyEnemies = true;
                g_storyClear = now;
            }
            else if (g_storyEnemies && now - g_storyClear >= std::chrono::seconds(3))
            {
                g_storyEnemies = false;
                g_jumping = true;
                if (g_next < static_cast<int>(g_fights.size()))
                    startFight(rdram, ctx, runtime, g_next++);
                else
                {
                    GH_INFO(Game, "boss rush: complete, to the ending");
                    g_customTypes[0] = 0u;
                    g_next = -1;
                    g_storyRoom = 0u;
                    jumpToRoom(rdram, ctx, runtime, kEndingRoom);
                }
                return;
            }
        }
        // GODHAND_MODEL_DUMP=1 (diagnostic): once per fight, the fields of Gene and of the first enemy that point into RAM.
        if (g_modelDump && g_next >= 0 && !g_jumping && !g_modelDumped && now - g_fightStart >= std::chrono::seconds(6))
        {
            g_modelDumped = true;
            const uint32_t player = word(kPlayerPointer), node = word(kEnemyManager + 0x500u);
            const uint32_t enemy = node ? word(node + 8u) : 0u;
            for (uint32_t offset = 0u; player != 0u && enemy != 0u && offset < 0x1000u; offset += 4u)
            {
                const uint32_t a = word(player + offset), b = word(enemy + offset);
                const auto good = [](uint32_t v) { return v >= 0x100000u && v < 0x2000000u && (v & 3u) == 0u; };
                if (good(a) && good(b))
                {
                    char line[120];
                    std::snprintf(line, sizeof(line), "model dump +%03x gene %08x -> %08x %08x | enemy %08x -> %08x %08x", offset, a, word(a), word(a + 4u), b, word(b), word(b + 4u));
                    GH_INFO(Game, line);
                }
            }
        }
        // A fight whose enemies never came must not hold the rush up: on to the next one.
        if (g_next >= 0 && !g_jumping && !g_fightChecked && g_arena != 0u && now - g_fightStart >= std::chrono::seconds(8))
        {
            g_fightChecked = true;
            if (word(kEnemyManager + 0x500u) == 0u)
            {
                GH_WARN(Game, "boss rush: no enemies came, skipping this fight");
                g_jumping = true;
                if (g_next < static_cast<int>(g_fights.size()))
                    startFight(rdram, ctx, runtime, g_next++);
                else
                {
                    g_customTypes[0] = 0u;
                    jumpToRoom(rdram, ctx, runtime, kTitleRoom);
                    g_next = -1;
                }
                return;
            }
        }
        if (g_autoLose > 0 && g_next >= 0 && !g_jumping && g_arena != 0u && now - g_fightStart >= std::chrono::seconds(g_autoLose))
        {
            g_fightStart = now;
            GH_INFO(Game, "boss rush: test knocks Gene out");
            if (const uint32_t player = word(kPlayerPointer))
                at<int16_t>(player + kHealthOffset) = 0;
        }
        if (g_autoWin > 0 && g_next >= 0 && !g_jumping && g_arena != 0u && now - g_fightStart >= std::chrono::seconds(g_autoWin))
        {
            g_fightStart = now;
            GH_INFO(Game, "boss rush: test defeats the enemies");
            uint32_t node = word(kEnemyManager + 0x500u);
            for (uint32_t count = 0u; node != 0u && count < 64u; ++count, node = word(node + 4u))
                if (const uint32_t fighter = word(node + 8u))
                    at<int16_t>(fighter + kHealthOffset) = 0;
        }
    }

    bool bossRushActive()
    {
        return g_testStart || g_next >= 0;
    }

    void setBossRushUnlocked(bool unlocked)
    {
        g_unlocked = unlocked || std::filesystem::exists(g_unlockFile);
    }

    void installBossRush(PS2Runtime &runtime, const std::filesystem::path &exeDir)
    {
        FunctionHooks &hooks = FunctionHooks::instance();
        g_rdram = runtime.memory().getRDRAM();
        g_unlockFile = exeDir / "boss_rush_unlocked.txt";
        g_rushArt = GSPcsx2Backend::Requested() &&
                    std::filesystem::exists(exeDir / "menu_textures" / "3c3d95301f19583f-5939f2f53e701fbd-00006253.png");
        const char *listFile = std::getenv("GODHAND_BOSS_RUSH_LIST");
        loadFights(listFile ? std::filesystem::path(listFile) : exeDir / "boss_rush_list.txt");
        const char *unlock = std::getenv("GODHAND_BOSS_RUSH_UNLOCK");
        setBossRushUnlocked(unlock && *unlock == '1');

        // Runs after installCheats, so the chain to its HUD hook on cIDBase_trans stays.
        g_arenaMusic = word(kArenaBattles + kArenaBattle * 0x28u + 0x24u);
        g_modelDump = std::getenv("GODHAND_MODEL_DUMP") != nullptr;
        readSkinSetting("GODHAND_SKIN_P1", g_skins[kSkinP1]);
        readSkinSetting("GODHAND_SKIN_P2", g_skins[kSkinP2]);
        readSkinSetting("GODHAND_SKIN_ENEMIES", g_skins[kSkinEnemies]);
        if (const char *test = std::getenv("GODHAND_SOUND_TEST"); test && *test)
        {
            g_soundUpdate = runtime.lookupFunction(kSoundUpdate);
            hooks.replace(kSoundUpdate, "sound_test", &soundUpdateThenTest, ReplacementStatus::Native, "study");
        }
        g_setupModel = runtime.lookupFunction(kSetupModel);
        hooks.replace(kSetupModel, "boss_rush_model", &setupModelSkin, ReplacementStatus::Native, "boss rush");
        g_arenaInit = runtime.lookupFunction(kArenaInit);
        g_arenaResult = runtime.lookupFunction(kArenaResult);
        g_doorJump = runtime.lookupFunction(kDoorJump);
        g_idTrans = runtime.lookupFunction(kIdTrans);
        hooks.replace(kArenaInit, "boss_rush_init", &arenaInitRush, ReplacementStatus::Native, "boss rush");
        hooks.replace(kArenaResult, "boss_rush_result", &arenaResultRush, ReplacementStatus::Native, "boss rush");
        hooks.replace(kDoorJump, "boss_rush_start", &doorJumpRush, ReplacementStatus::Native, "boss rush");
        g_setEmData = runtime.lookupFunction(kSetEmData);
        hooks.replace(kSetEmData, "boss_rush_set", &setEmDataCustom, ReplacementStatus::Native, "boss rush");
        g_eventPlay = runtime.lookupFunction(kEventPlayStartWait);
        hooks.replace(kEventPlayStartWait, "boss_rush_no_scenes", &eventPlayRush, ReplacementStatus::Native, "boss rush");
        hooks.replace(kIdTrans, "boss_rush_title", &idTransRush, ReplacementStatus::Native, "boss rush");
        hooks.replaceInModule("r020.elf", kTitleGameSel, &titleGameSelRush, &g_titleGameSel);
        hooks.replaceInModule("r023.elf", kEnding, &endingUnlock, &g_ending);
        if (const char *lose = std::getenv("GODHAND_BOSS_RUSH_AUTOLOSE"))
            g_autoLose = std::atoi(lose);
        if (const char *win = std::getenv("GODHAND_BOSS_RUSH_AUTOWIN"))
            g_autoWin = std::atoi(win);
        if (const char *rush = std::getenv("GODHAND_BOSS_RUSH"); rush && *rush == '1')
        {
            g_testStart = true;
            g_fightStart = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        }
    }
}
