#include "godhand/netplay.h"
#include "godhand/log.h"
#include "godhand/second_player.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_display_options.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketHandle = SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
constexpr int INVALID_SOCKET = -1;
#endif

// Lockstep over UDP. Both PCs run the same game from the same room start, with the same random numbers and, frame by frame, the same
// input from both players. A player's input is used a few frames after it is pressed, so that it has time to arrive. The two games
// still drift by tiny amounts, so the host also sends where everyone is, and the second player's PC moves each by what it differed
// on that frame. GODHAND_NET=host or join, GODHAND_NET_PORT, GODHAND_NET_ADDRESS (the host, to join), GODHAND_NET_DELAY (frames).
namespace godhand
{
    namespace
    {
        constexpr uint32_t kMagic = 0x504E4847u; // "GHNP"
        constexpr uint16_t kDefaultPort = 27512u;
        // What scePadRead left for each port, which the game makes its input from. (+0 and +0x380 are libpad's own areas, a frame earlier,
        // and the runtime fills them from this PC's controller.)
        constexpr uint32_t kPadWork = 0x5E8140u, kFirstPortRead = 0x100u, kSecondPortRead = 0x480u;
        constexpr uint32_t kSeedRandom = 0x30F2B0u;
        constexpr size_t kRing = 512u, kInputsInPacket = 16u;
        constexpr auto kPartnerLost = std::chrono::seconds(15);
        constexpr auto kRoomWait = std::chrono::seconds(30);
        constexpr auto kPartnerSilent = std::chrono::seconds(5); // this long without a word, and another PC may take the place
        constexpr auto kNoteAfter = std::chrono::seconds(1);     // a wait shorter than this is not worth a word on screen
        constexpr auto kLeftNoteTime = std::chrono::seconds(6);
        constexpr auto kFollowWait = std::chrono::seconds(5);
        constexpr uint32_t kInGame = 1u;
        constexpr uint32_t kFrameCounter = 0x7476B0u, kFrameCounterMask = 7u;
        constexpr uint32_t kFramesBeforeReady = 300u; // syncing while first arriving from the title can crash (see docs/CO_OP.md)
        constexpr uint32_t kQuietFrames = 180u;
        constexpr float kSmallestCorrection = 0.001f;

        enum class Kind : uint32_t
        {
            RoomReady,
            RoomSeen,
            Inputs,
            SavePart
        };

#pragma pack(push, 1)
        struct PadInput
        {
            // As the game has them after reading the pad, which turns them over.
            uint16_t buttons = 0u;
            std::array<uint8_t, 4> sticks{0x7Fu, 0x7Fu, 0x7Fu, 0x7Fu};
            std::array<uint8_t, 12> pressure{}; // how hard each button is pressed
        };

        struct Packet
        {
            uint32_t magic = kMagic;
            Kind kind = Kind::Inputs;
            uint32_t session = 0u;
            uint32_t room = 0u;
            uint32_t seed = 0u;
            int32_t fight = -1;
            uint32_t lastFrame = 0u; // the newest input; the others are the frames before it
            std::array<PadInput, kInputsInPacket> inputs{};
            uint32_t snapshotFrame = 0u; // frame + 1
            NetSnapshot snapshot{};
        };
#pragma pack(pop)

        // Both PCs play from the host's save: techniques, orbs and level all change what happens. It goes in parts, in the room of the inputs.
        constexpr uint32_t kSaveWork = 0x5686D0u, kSaveSize = 0x14A0u;
        constexpr uint32_t kSavePartSize = sizeof(Packet::inputs);
        constexpr uint32_t kSaveParts = (kSaveSize + kSavePartSize - 1u) / kSavePartSize;
        constexpr uint32_t kSavePartsPerTick = 4u;
        std::array<uint8_t, kSaveSize> g_hostSave{};
        std::array<bool, kSaveParts> g_havePart{};
        uint32_t g_saveSession = 0u;

        bool g_on = false, g_host = false, g_active = false;
        PadInput g_secondPort;
        SocketHandle g_socket = INVALID_SOCKET;
        sockaddr_in g_peer{};
        bool g_havePeer = false;
        int g_delay = 4;
        uint32_t g_session = 0u, g_frame = 0u;
        std::array<PadInput, kRing> g_local{}, g_remote{};
        std::array<uint32_t, kRing> g_remoteFrame{}; // frame + 1 held in each place of the rings
        // What this PC had on each recent frame, and the newest it has sent or corrected by.
        std::array<NetSnapshot, kRing> g_history{};
        std::array<uint32_t, kRing> g_historyFrame{};
        NetSnapshot g_newestSnapshot{};
        uint32_t g_newestSnapshotFrame = 0u, g_correctedFrame = 0u, g_newestLocal = 0u;
        // The host is usually some frames ahead, so what it sends waits here until this PC has reached that frame.
        std::array<NetSnapshot, kRing> g_hostSnapshots{};
        std::array<uint32_t, kRing> g_hostSnapshotFrame{};
        uint64_t g_corrections = 0u;
        float g_biggestCorrection = 0.0f;
        // What the last packet from the host said about its room, and whether the other PC has seen ours.
        uint32_t g_hostSession = 0u, g_hostRoom = 0u, g_hostSeed = 0u, g_seenSession = 0u, g_followedSession = 0u;
        int g_hostFight = -1;
        uint32_t g_hostFrameCounter = 0u, g_frameCounterOffset = 0u;
        uint64_t g_counterDifferences = 0u;
        bool g_peerInGame = false; // the second player has got as far as playing: the title screens cannot follow the host
        bool g_heardPeer = false;
        std::chrono::steady_clock::time_point g_lastHeard{}, g_leftNoteUntil{};

        // What the player is told about the connection. When it goes, the showdown's own note, if any, comes back.
        const char *g_note = "";
        uint32_t g_hello = 0u; // frames the second player has been in a room, not yet with the host
        PS2Runtime *g_runtime = nullptr;

        void showNote(const char *note)
        {
            if (std::strcmp(g_note, note) == 0)
                return;
            g_note = note;
            if (*note)
                ps2_host_display::setOverlayNote(note);
            else
                secondPlayerRedrawNote();
        }

        // While the game waits it draws nothing, and the PCSX2 renderer would never show the note. This shows the last picture again, with the note on it.
        void showWaiting(const char *note)
        {
            showNote(note);
            static auto last = std::chrono::steady_clock::time_point{};
            const auto now = std::chrono::steady_clock::now();
            if (g_runtime && now - last > std::chrono::milliseconds(33))
            {
                last = now;
                g_runtime->gs().vblank();
            }
        }

        // The window has been closed: nothing may wait for the other player then.
        [[nodiscard]] bool stopping()
        {
            return g_runtime && g_runtime->isStopRequested();
        }

        void partnerGone()
        {
            g_active = false;
            g_peerInGame = false;
            g_heardPeer = false;
            g_lastHeard = {};
            if (g_host)
                g_havePeer = false; // the place is free for whoever connects next
            g_leftNoteUntil = std::chrono::steady_clock::now() + kLeftNoteTime;
            showNote(g_host ? "PLAYER 2 HAS LEFT. PLAYING ON ALONE." : "THE HOST HAS LEFT. PLAYING ON ALONE.");
        }

        uint32_t &frameCounter(uint8_t *rdram)
        {
            return *reinterpret_cast<uint32_t *>(rdram + kFrameCounter);
        }

        void sendPacket(const Packet &packet)
        {
            if (g_havePeer)
                sendto(g_socket, reinterpret_cast<const char *>(&packet), sizeof(packet), 0, reinterpret_cast<const sockaddr *>(&g_peer), sizeof(g_peer));
        }

        void correctFrom(uint32_t frame, const NetSnapshot &hosts)
        {
            const size_t place = frame % kRing;
            if (g_historyFrame[place] != frame + 1u || frame + 1u <= g_correctedFrame)
                return;
            g_correctedFrame = frame + 1u;
            secondPlayerHostFallen(hosts.fallen);
            if (((g_history[place].frameCounter ^ hosts.frameCounter) & kFrameCounterMask) != 0u)
                ++g_counterDifferences;
            for (uint32_t i = 0u; i < std::min<uint32_t>(hosts.count, static_cast<uint32_t>(hosts.entries.size())); ++i)
            {
                const NetObjectState &theirs = hosts.entries[i];
                const NetSnapshot &mine = g_history[place];
                const auto own = std::find_if(mine.entries.begin(), mine.entries.begin() + mine.count, [&theirs](const NetObjectState &one) { return one.object == theirs.object; });
                if (own == mine.entries.begin() + mine.count)
                    continue;
                const std::array<float, 3> by{theirs.position[0] - own->position[0], theirs.position[1] - own->position[1], theirs.position[2] - own->position[2]};
                const int healthBy = theirs.health - own->health;
                const float size = std::max({std::abs(by[0]), std::abs(by[1]), std::abs(by[2])});
                if (size < kSmallestCorrection && healthBy == 0)
                    continue;
                // Only what exists now (this is called right after the updates, so an object in the newest snapshot is alive), and later
                // frames of the history have the same difference, which is now dealt with.
                const NetSnapshot &now = g_history[(g_frame - 1u) % kRing];
                if (std::none_of(now.entries.begin(), now.entries.begin() + now.count, [&theirs](const NetObjectState &one) { return one.object == theirs.object; }))
                    continue;
                secondPlayerCorrect(theirs.object, by.data(), healthBy);
                ++g_corrections;
                g_biggestCorrection = std::max(g_biggestCorrection, size);
                for (uint32_t later = frame; later < g_frame; ++later)
                    if (g_historyFrame[later % kRing] == later + 1u)
                    {
                        NetSnapshot &old = g_history[later % kRing];
                        for (uint32_t k = 0u; k < old.count; ++k)
                            if (old.entries[k].object == theirs.object)
                            {
                                for (int axis = 0; axis < 3; ++axis)
                                    old.entries[k].position[axis] += by[axis];
                                old.entries[k].health = static_cast<int16_t>(old.entries[k].health + healthBy);
                            }
                    }
            }
        }

        void receive()
        {
            Packet packet;
            sockaddr_in from{};
#ifdef _WIN32
            int fromSize = sizeof(from);
#else
            socklen_t fromSize = sizeof(from);
#endif
            for (;;)
            {
                const auto got = recvfrom(g_socket, reinterpret_cast<char *>(&packet), sizeof(packet), 0, reinterpret_cast<sockaddr *>(&from), &fromSize);
                if (got != static_cast<decltype(got)>(sizeof(packet)))
                {
                    if (got < 0)
                        return;
                    continue; // not ours
                }
                if (packet.magic != kMagic)
                    continue;
                const auto now = std::chrono::steady_clock::now();
                if (g_host)
                {
                    const bool samePeer = g_havePeer && from.sin_addr.s_addr == g_peer.sin_addr.s_addr && from.sin_port == g_peer.sin_port;
                    if (!samePeer && g_havePeer && (g_active || now - g_lastHeard < kPartnerSilent))
                        continue; // someone else, while this game has its second player
                    if (!samePeer)
                    {
                        g_peer = from;
                        g_havePeer = true;
                        g_peerInGame = false;
                        GH_INFO(Game, "net: the second player has connected");
                    }
                }
                g_heardPeer = true;
                g_lastHeard = now;
                switch (packet.kind)
                {
                case Kind::RoomReady:
                    g_hostSession = packet.session;
                    g_hostRoom = packet.room;
                    g_hostSeed = packet.seed;
                    g_hostFight = packet.fight;
                    g_hostFrameCounter = packet.lastFrame;
                    break;
                case Kind::SavePart:
                    if (!g_host && packet.lastFrame < kSaveParts)
                    {
                        if (packet.session != g_saveSession)
                        {
                            g_saveSession = packet.session;
                            g_havePart.fill(false);
                        }
                        const uint32_t size = std::min(kSavePartSize, kSaveSize - packet.lastFrame * kSavePartSize);
                        std::memcpy(g_hostSave.data() + packet.lastFrame * kSavePartSize, packet.inputs.data(), size);
                        g_havePart[packet.lastFrame] = true;
                    }
                    break;
                case Kind::RoomSeen:
                    g_seenSession = packet.session;
                    g_peerInGame = g_peerInGame || packet.seed == kInGame;
                    if (g_host && packet.seed == kInGame)
                    {
                        Packet answer; // so that the second player can be told they got through
                        answer.kind = Kind::RoomSeen;
                        sendPacket(answer);
                    }
                    break;
                case Kind::Inputs:
                    if (packet.session != g_session)
                        break;
                    g_seenSession = packet.session;
                    for (size_t i = 0; i < kInputsInPacket; ++i)
                    {
                        if (packet.lastFrame < i)
                            break;
                        const uint32_t frame = packet.lastFrame - static_cast<uint32_t>(i);
                        g_remote[frame % kRing] = packet.inputs[i];
                        g_remoteFrame[frame % kRing] = frame + 1u;
                    }
                    if (packet.snapshotFrame != 0u && !g_host)
                    {
                        g_hostSnapshots[(packet.snapshotFrame - 1u) % kRing] = packet.snapshot;
                        g_hostSnapshotFrame[(packet.snapshotFrame - 1u) % kRing] = packet.snapshotFrame;
                    }
                    break;
                }
            }
        }

        void sendInputs()
        {
            Packet packet;
            packet.kind = Kind::Inputs;
            packet.session = g_session;
            packet.lastFrame = g_newestLocal;
            for (size_t i = 0; i < kInputsInPacket && i <= g_newestLocal; ++i)
                packet.inputs[i] = g_local[(g_newestLocal - i) % kRing];
            packet.snapshotFrame = g_newestSnapshotFrame;
            packet.snapshot = g_newestSnapshot;
            sendPacket(packet);
        }

        PadInput &portInput(uint8_t *rdram, uint32_t port)
        {
            return *reinterpret_cast<PadInput *>(rdram + kPadWork + (port == 0u ? kFirstPortRead : kSecondPortRead) + 2u);
        }
    }

    uint32_t netplayFrameCounterOffset()
    {
        return g_active ? g_frameCounterOffset : 0u;
    }

    bool netplayOn()
    {
        return g_on;
    }

    bool netplayIsSecondPlayer()
    {
        return g_on && !g_host;
    }

    void installNetplay()
    {
        const char *mode = std::getenv("GODHAND_NET");
        if (!mode || (std::strcmp(mode, "host") != 0 && std::strcmp(mode, "join") != 0))
            return;
#ifdef _WIN32
        WSADATA winsock;
        if (WSAStartup(MAKEWORD(2, 2), &winsock) != 0)
        {
            GH_WARN(Game, "net: no network");
            return;
        }
#endif
        g_host = std::strcmp(mode, "host") == 0;
        // Port 2 is the other player, so the game must always find it connected.
#ifdef _WIN32
        _putenv_s("PS2X_FAKE_PADS", "2");
#else
        setenv("PS2X_FAKE_PADS", "2", 1);
#endif
        const char *portText = std::getenv("GODHAND_NET_PORT");
        const uint16_t port = portText && *portText ? static_cast<uint16_t>(std::atoi(portText)) : kDefaultPort;
        if (const char *delay = std::getenv("GODHAND_NET_DELAY"); delay && *delay)
            g_delay = std::clamp(std::atoi(delay), 0, 15);
        g_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (g_socket == INVALID_SOCKET)
        {
            GH_WARN(Game, "net: no socket");
            return;
        }
#ifdef _WIN32
        u_long nonBlocking = 1;
        ioctlsocket(g_socket, FIONBIO, &nonBlocking);
#else
        fcntl(g_socket, F_SETFL, fcntl(g_socket, F_GETFL, 0) | O_NONBLOCK);
#endif
        if (g_host)
        {
            sockaddr_in here{};
            here.sin_family = AF_INET;
            here.sin_addr.s_addr = INADDR_ANY;
            here.sin_port = htons(port);
            if (bind(g_socket, reinterpret_cast<const sockaddr *>(&here), sizeof(here)) != 0)
            {
                GH_WARN(Game, "net: port " << port << " is in use");
                return;
            }
            GH_INFO(Game, "net: hosting on port " << port);
        }
        else
        {
            // The host's address, or a whole invite "address:port" (what the host's launcher shows to send): its port wins.
            const char *given = std::getenv("GODHAND_NET_ADDRESS");
            std::string invite = given ? given : "";
            uint16_t joinPort = port;
            if (const size_t colon = invite.rfind(':'); colon != std::string::npos && invite.find(':') == colon && colon + 1 < invite.size())
            {
                const int asked = std::atoi(invite.c_str() + colon + 1);
                if (asked >= 1 && asked <= 65535)
                {
                    joinPort = static_cast<uint16_t>(asked);
                    invite.resize(colon);
                }
            }
            const char *address = given ? invite.c_str() : nullptr;
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            addrinfo *found = nullptr;
            if (!address || getaddrinfo(address, nullptr, &hints, &found) != 0 || !found)
            {
                GH_WARN(Game, "net: cannot find the host '" << (address ? address : "") << "'");
                return;
            }
            g_peer = *reinterpret_cast<const sockaddr_in *>(found->ai_addr);
            g_peer.sin_port = htons(joinPort);
            freeaddrinfo(found);
            g_havePeer = true;
            GH_INFO(Game, "net: joining " << address << " on port " << joinPort);
        }
        g_on = true;
    }

    void netplayFrame()
    {
        if (!g_on || g_active)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (g_host)
            receive();
        if (now < g_leftNoteUntil)
            return;
        if (g_host)
            showNote(g_peerInGame ? "PLAYER 2 IS READY. STARTING TOGETHER..." : g_havePeer ? "PLAYER 2 IS CONNECTING..." : "");
        else if (g_hello > kFramesBeforeReady)
        {
            if (g_heardPeer && now - g_lastHeard > kPartnerSilent)
                g_heardPeer = false;
            showNote(g_heardPeer ? "CONNECTED. JOINING THE HOST..." : "LOOKING FOR THE HOST...");
        }
    }

    bool netplayPartnerWaiting()
    {
        return g_on && g_host && !g_active && g_peerInGame;
    }

    bool netplayTogether()
    {
        return g_on && g_active;
    }

    bool netplayHostMoved(uint32_t &room, int &bossRushFight)
    {
        if (!g_on || g_host)
            return false;
        if (!g_active && ++g_hello > kFramesBeforeReady && g_hello % 30u == 0u)
        {
            Packet here;
            here.kind = Kind::RoomSeen;
            here.seed = kInGame;
            sendPacket(here);
        }
        receive();
        if (g_hostSession == 0u || g_hostSession == g_session || g_hostSession == g_followedSession)
            return false;
        g_followedSession = g_hostSession;
        room = g_hostRoom;
        bossRushFight = g_hostFight;
        GH_INFO(Game, "net: following the host to room " << std::hex << room << std::dec);
        return true;
    }

    bool netplayRoomStart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t room, int bossRushFight)
    {
        if (!g_on)
            return false;
        g_runtime = runtime;
        const bool wasTogether = g_active;
        g_active = false;
        uint32_t seed = 0u;
        if (g_host)
        {
            // Alone, the game simply goes on; a second player who connects joins at the next room.
            receive();
            if (!g_peerInGame)
                return false;
            GH_INFO(Game, "net: waiting for the other player in room " << std::hex << room << std::dec);
            const auto waitStart = std::chrono::steady_clock::now();
            const auto giveUpAt = waitStart + kRoomWait;
            seed = std::random_device{}();
            ++g_session;
            Packet ready;
            ready.kind = Kind::RoomReady;
            ready.session = g_session;
            ready.room = room;
            ready.seed = seed;
            ready.fight = bossRushFight;
            ready.lastFrame = frameCounter(rdram);
            Packet savePart;
            savePart.kind = Kind::SavePart;
            savePart.session = g_session;
            uint32_t nextPart = 0u;
            while (g_seenSession != g_session)
            {
                receive();
                if (stopping())
                    return false;
                sendPacket(ready);
                for (uint32_t i = 0u; i < kSavePartsPerTick; ++i, nextPart = (nextPart + 1u) % kSaveParts)
                {
                    savePart.lastFrame = nextPart;
                    savePart.inputs = {};
                    std::memcpy(savePart.inputs.data(), rdram + kSaveWork + nextPart * kSavePartSize, std::min(kSavePartSize, kSaveSize - nextPart * kSavePartSize));
                    sendPacket(savePart);
                }
                if (std::chrono::steady_clock::now() > giveUpAt)
                {
                    GH_WARN(Game, "net: the other player did not arrive");
                    partnerGone();
                    return false;
                }
                if (std::chrono::steady_clock::now() - waitStart > kNoteAfter)
                    showWaiting("WAITING FOR PLAYER 2...");
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
        }
        else
        {
            // Together in the last room, the host should be here any moment. Otherwise this PC plays on until the host starts a room.
            const bool hostIsHere = g_hostSession != 0u && g_hostSession != g_session && g_hostRoom == room;
            const auto giveUpAt = std::chrono::steady_clock::now() + (wasTogether || hostIsHere ? kFollowWait : std::chrono::seconds(0));
            Packet hello;
            hello.kind = Kind::RoomSeen;
            for (;;)
            {
                receive();
                if (g_hostSession != 0u && g_hostSession != g_session && g_hostRoom == room && g_saveSession == g_hostSession && std::all_of(g_havePart.begin(), g_havePart.end(), [](bool have) { return have; }))
                    break;
                sendPacket(hello);
                if (std::chrono::steady_clock::now() >= giveUpAt || stopping())
                    return false;
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
            g_session = g_hostSession;
            g_followedSession = g_hostSession;
            seed = g_hostSeed;
            std::memcpy(rdram + kSaveWork, g_hostSave.data(), kSaveSize);
            g_frameCounterOffset = (g_hostFrameCounter - frameCounter(rdram)) & kFrameCounterMask;
            Packet seen;
            seen.kind = Kind::RoomSeen;
            seen.session = g_session;
            for (int i = 0; i < 4; ++i)
                sendPacket(seen);
        }
        g_frame = 0u;
        g_newestLocal = 0u;
        g_newestSnapshotFrame = 0u;
        g_correctedFrame = 0u;
        g_hostSnapshotFrame.fill(0u);
        g_remoteFrame.fill(0u);
        g_historyFrame.fill(0u);
        const R5900Context saved = *ctx;
        SET_GPR_U32(ctx, 4, seed);
        ctx->pc = kSeedRandom;
        runtime->lookupFunction(kSeedRandom)(rdram, ctx, runtime);
        *ctx = saved;
        g_active = true;
        showNote("");
        GH_INFO(Game, "net: together in room " << std::hex << room << std::dec << ", seed " << seed);
        return true;
    }

    void netplayInputFrame(uint8_t *rdram)
    {
        if (!g_active)
            return;
        const uint32_t myPort = g_host ? 0u : 1u;
        const uint32_t frame = g_frame++;
        const uint32_t sendFrame = frame + static_cast<uint32_t>(g_delay);
        g_local[sendFrame % kRing] = portInput(rdram, 0u); // the controller on this PC always reads as port 1
        g_newestLocal = sendFrame;
        receive();
        sendInputs();
        PadInput mine, theirs;
        if (frame >= static_cast<uint32_t>(g_delay))
        {
            mine = g_local[frame % kRing];
            auto lastSend = std::chrono::steady_clock::now();
            const auto waitStart = lastSend;
            const auto giveUpAt = lastSend + kPartnerLost;
            while (g_remoteFrame[frame % kRing] != frame + 1u)
            {
                receive();
                if (stopping())
                {
                    g_active = false;
                    return;
                }
                if (!g_host && g_hostSession != g_session)
                {
                    g_active = false; // the host has left this room
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                if (now > giveUpAt)
                {
                    GH_WARN(Game, "net: lost the other player at frame " << frame << ". They stand still from here on.");
                    partnerGone();
                    return;
                }
                if (now - waitStart > kNoteAfter)
                    showWaiting(g_host ? "WAITING FOR PLAYER 2..." : "WAITING FOR THE HOST...");
                if (now - lastSend > std::chrono::milliseconds(8))
                {
                    sendInputs();
                    lastSend = now;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            theirs = g_remote[frame % kRing];
            showNote(""); // the connection is back, if it was gone
        }
        // A room may load at a different speed on each PC, and a button could end a scene before this PC has the room's enemies.
        if (frame < kQuietFrames)
            mine = theirs = PadInput{};
        portInput(rdram, myPort) = mine;
        portInput(rdram, 1u - myPort) = theirs;
        g_secondPort = g_host ? theirs : mine;
    }

    void netplaySecondPort(uint8_t *rdram)
    {
        if (g_active)
            portInput(rdram, 1u) = g_secondPort;
    }

    void netplaySnapshot(const NetSnapshot &snapshot)
    {
        if (!g_active || g_frame == 0u)
            return;
        const uint32_t frame = g_frame - 1u;
        g_history[frame % kRing] = snapshot;
        g_historyFrame[frame % kRing] = frame + 1u;
        if (g_host)
        {
            g_newestSnapshot = snapshot;
            g_newestSnapshotFrame = frame + 1u;
        }
        else
        {
            // The newest frame both PCs have, among those not yet looked at.
            for (uint32_t back = 0u; back < kInputsInPacket * 4u && back <= frame; ++back)
            {
                const uint32_t candidate = frame - back;
                if (candidate + 1u <= g_correctedFrame)
                    break;
                if (g_hostSnapshotFrame[candidate % kRing] == candidate + 1u)
                {
                    correctFrom(candidate, g_hostSnapshots[candidate % kRing]);
                    break;
                }
            }
        }
        if (!g_host && frame % 600u == 599u)
        {
            GH_INFO(Game, "net: frame " << frame << ", corrections " << g_corrections << ", biggest " << g_biggestCorrection << ", frame count differed " << g_counterDifferences);
            g_biggestCorrection = 0.0f;
        }
    }
}
