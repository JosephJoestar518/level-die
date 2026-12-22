// Skins' voices. A Gene's own sounds (cSnd_SeCall_2CBA48 with group 0 and a number from 0xC8: his bank se/pl00.ses,
// numbered after the shared core bank) are his voice. For a Gene in a skin (GODHAND_SKIN_P1 / _P2), each is skipped and
// a line of the same kind from that character's bank (se/emXX.ses, XX = the type's low byte) plays instead, mixed into
// the SPU2's output (ps2x::iop::playHostSound), so it works in any room. The lines are the owner's picks in the sound
// test (2026-11-19); the kind comes from the length, as the owner described them ("3 grunts ... a few hurt and launch
// hurt"): grunt under 0.6 s, hurt to 1.2 s, launch hurt above. Gene's own sound decides the kind the same way.
// GODHAND_SKIN_VOICES=0 keeps Gene's voice.
#include "godhand/skin_voices.h"
#include "godhand/function_hooks.h"
#include "godhand/log.h"
#include "godhand/second_player.h"
#include "ps2_runtime_macros.h"
#include "ps2x/iop/iop_audio_options.h"
#include "runtime/ps2_cd_image.h"

#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace godhand
{
    namespace
    {
        // The owner's voice picks per bank (the sound test's "Copy my picks", 2026-11-19).
        constexpr std::pair<uint32_t, const char *> kPicks[] = {
            {0x03, "01 02 04 05 06 0c"}, {0x04, "04 05 06 07 09 0c"}, {0x05, "00 01 02 04 06 09 0c"},
            {0x06, "04 05 06 09 0c"}, {0x13, "04 05 06 07 09 0c"}, {0x18, "04 05 06 08 09 0c"},
            {0x1f, "04 05 06 07 0c"}, {0x44, "00 01 02 04 05 06 09 0c"}, {0x56, "03 04 05 06 07 08 09 0c"},
            {0x5a, "02 04 05 06 08 0c 0d"}, {0x60, "01 02 03 04 05 06 08 0c"}, {0x64, "11 23 24 27 2d"},
            {0x65, "03 04 05 06 08 0c"}, {0x70, "02 03 04 05 06 07 0a"}, {0x75, "01 04 05 06 23 2e"},
            {0x78, "01 02 04 05 08 09"}, {0x00, "04 05 06 07 09 0c"}, {0x01, "02 04 05 06 09 0c"},
        };
        constexpr uint32_t kSeCall = 0x2CBA48u, kPlayerClass = 0x41D220u, kOwnBank = 0xC8u, kOwnSounds = 0x60u;
        constexpr float kVolume = 0.8f;

        struct Line
        {
            std::vector<int16_t> pcm;
            uint32_t rate = 0u;
            float seconds = 0.0f;
        };
        enum Kind { kGrunt, kHurt, kLaunch, kKinds };
        struct Voice
        {
            std::vector<Line> kinds[kKinds];
            bool any = false;
        };
        Voice g_voice[2]; // player 1, the second Gene
        float g_geneSeconds[kOwnSounds] = {}; // Gene's own sounds' lengths, by number - 0xC8
        GuestFunction g_seCall = nullptr;
        uint8_t *g_rdram = nullptr;
        std::mt19937 g_random{20261119u};

        Kind kindOf(float seconds) { return seconds < 0.6f ? kGrunt : seconds <= 1.2f ? kHurt : kLaunch; }

        // A file of GODHAND.FST (path -> _DATA.AFS entry), read from the mounted disc.
        bool readDiscFile(const std::string &path, std::vector<uint8_t> &out)
        {
            PS2CdImage &cd = PS2CdImage::instance();
            PS2CdImage::Entry fstEntry, afsEntry;
            if (!cd.find("GODHAND.FST", fstEntry) || !cd.find("_DATA.AFS", afsEntry))
                return false;
            std::vector<uint8_t> fst(static_cast<size_t>(fstEntry.size));
            if (!cd.read(uint64_t(fstEntry.lba) * PS2CdImage::kSectorSize, fst.data(), fst.size()) || fst.size() < 16u ||
                std::memcmp(fst.data(), "FST", 4) != 0)
                return false;
            uint32_t stringsAt = 0u, entriesAt = 0u;
            std::memcpy(&stringsAt, fst.data() + 8, 4);
            std::memcpy(&entriesAt, fst.data() + 12, 4);
            if (stringsAt >= fst.size() || entriesAt >= fst.size())
                return false;
            const auto name = [&](uint32_t at) { return std::string(reinterpret_cast<const char *>(fst.data() + stringsAt + at)); };
            int index = -1;
            // The tree: entries of 12 bytes {type, flags, hint u16, name u32, value u32}; type 1 a folder (value: its
            // first entry), 2 a file (value: AFS index), 3 the folder's end.
            std::vector<std::pair<uint32_t, std::string>> stack{{0u, ""}};
            for (int guard = 0; !stack.empty() && index < 0 && guard < 100000; ++guard)
            {
                auto &[at, prefix] = stack.back();
                if (entriesAt + at + 12u > fst.size())
                    return false;
                const uint8_t *e = fst.data() + entriesAt + at;
                uint32_t nameAt = 0u, value = 0u;
                std::memcpy(&nameAt, e + 4, 4);
                std::memcpy(&value, e + 8, 4);
                at += 12u;
                if (e[0] == 3)
                    stack.pop_back();
                else if (e[0] == 1)
                {
                    const std::string folder = prefix + name(nameAt) + "/";
                    stack.emplace_back(value, folder);
                }
                else if (e[0] == 2 && prefix + name(nameAt) == path)
                    index = static_cast<int>(value);
                else if (e[0] != 2)
                    return false;
            }
            if (index < 0)
                return false;
            const uint64_t afsBase = uint64_t(afsEntry.lba) * PS2CdImage::kSectorSize;
            uint32_t place[2] = {};
            if (!cd.read(afsBase + 8u + 8u * static_cast<uint64_t>(index), place, sizeof(place)) || place[1] > (16u << 20))
                return false;
            out.resize(place[1]);
            return cd.read(afsBase + place[0], out.data(), out.size());
        }

        // PS2 SPU ADPCM from `start` until a frame with the end flag (or `limit`).
        std::vector<int16_t> decodeVag(const std::vector<uint8_t> &data, size_t start, size_t limit)
        {
            static constexpr int kF[5][2] = {{0, 0}, {60, 0}, {115, -52}, {98, -55}, {122, -60}};
            std::vector<int16_t> out;
            int s1 = 0, s2 = 0;
            for (size_t pos = start; pos + 16u <= std::min(limit, data.size()); pos += 16u)
            {
                const int shift = data[pos] & 0x0F, filter = std::min(data[pos] >> 4, 4);
                for (size_t i = 2u; i < 16u; ++i)
                    for (const int nibble : {data[pos + i] & 0x0F, data[pos + i] >> 4})
                    {
                        int s = static_cast<int16_t>(static_cast<uint16_t>(nibble << 12));
                        s = (s >> shift) + ((s1 * kF[filter][0] + s2 * kF[filter][1] + 32) >> 6);
                        s = std::clamp(s, -32768, 32767);
                        out.push_back(static_cast<int16_t>(s));
                        s2 = s1;
                        s1 = s;
                    }
                if (data[pos + 1] & 1u)
                    break;
            }
            return out;
        }

        uint32_t u32(const std::vector<uint8_t> &d, size_t at)
        {
            uint32_t v = 0u;
            if (at + 4u <= d.size())
                std::memcpy(&v, d.data() + at, 4);
            return v;
        }

        // Sound `number` of a .ses bank (section 1: count, then 0x30-byte entries, +4 the sample; section 3: samples
        // {offset, rate}; section 4: the ADPCM data), as the sound test exports it.
        bool decodeSound(const std::vector<uint8_t> &ses, uint32_t number, Line &line)
        {
            if (ses.size() < 0x40u || std::memcmp(ses.data(), "SES", 4) != 0)
                return false;
            const uint32_t s1 = u32(ses, 0x10), s3 = u32(ses, 0x20), n3 = u32(ses, 0x24) / 16u, s4 = u32(ses, 0x28), n4 = u32(ses, 0x2C);
            if (number > u32(ses, s1))
                return false;
            const size_t entry = s1 + 0x20u + 0x30u * number;
            if (entry + 0x30u > ses.size())
                return false;
            uint16_t sample = 0u, flags = 0u;
            std::memcpy(&sample, ses.data() + entry + 4, 2);
            std::memcpy(&flags, ses.data() + entry + 14, 2);
            if (flags == 0x8000u || sample >= n3)
                return false;
            const uint32_t offset = u32(ses, s3 + 16u * sample), rate = u32(ses, s3 + 16u * sample + 4u);
            if (rate == 0u)
                return false;
            uint32_t next = n4; // the next sample's start ends this one
            for (uint32_t j = 0u; j < n3; ++j)
                if (const uint32_t o = u32(ses, s3 + 16u * j); u32(ses, s3 + 16u * j + 4u) != 0u && o > offset && o < next)
                    next = o;
            line.pcm = decodeVag(ses, s4 + offset, s4 + next);
            line.rate = rate;
            line.seconds = static_cast<float>(line.pcm.size()) / static_cast<float>(rate);
            return !line.pcm.empty();
        }

        bool loadVoice(uint32_t type, Voice &voice)
        {
            const char *picks = nullptr;
            for (const auto &[file, list] : kPicks)
                if (file == (type & 0xFFu))
                    picks = list;
            if (!picks)
                return false;
            char path[32];
            std::snprintf(path, sizeof(path), "se/em%02x.ses", type & 0xFFu);
            std::vector<uint8_t> ses;
            if (!readDiscFile(path, ses))
            {
                GH_WARN(Game, "skin voices: " << path << " could not be read");
                return false;
            }
            for (const char *at = picks; *at;)
            {
                char *end = nullptr;
                const unsigned long number = std::strtoul(at, &end, 16);
                if (end == at)
                    break;
                at = end;
                Line line;
                if (decodeSound(ses, static_cast<uint32_t>(number), line))
                    voice.kinds[kindOf(line.seconds)].push_back(std::move(line));
            }
            voice.any = !voice.kinds[kGrunt].empty() || !voice.kinds[kHurt].empty() || !voice.kinds[kLaunch].empty();
            GH_INFO(Game, "skin voices: " << path << ": " << voice.kinds[kGrunt].size() << " grunts, " << voice.kinds[kHurt].size()
                                          << " hurt, " << voice.kinds[kLaunch].size() << " launch hurt");
            return voice.any;
        }

        uint32_t skinType(const char *variable)
        {
            const char *text = std::getenv(variable);
            const uint32_t type = text && *text ? static_cast<uint32_t>(std::strtoul(text, nullptr, 16)) : 0u;
            return type >= 0x200u && type < 0x2A0u ? type : 0u;
        }

        void seCallVoiced(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t group = GPR_U32(ctx, 5), number = GPR_U32(ctx, 6) & 0xFFFFu, object = GPR_U32(ctx, 7);
            if (group == 0u && number >= kOwnBank && number < kOwnBank + kOwnSounds && object != 0u &&
                g_geneSeconds[number - kOwnBank] > 0.0f)
            {
                const bool second = object == secondPlayerObject();
                const uint32_t objectClass = *reinterpret_cast<const uint32_t *>(rdram + ((object + 0x214u) & 0x01FFFFFCu));
                const int who = second ? 1 : objectClass == kPlayerClass ? 0 : -1;
                if (who >= 0 && g_voice[who].any)
                {
                    // The same kind, or the nearest one there is.
                    const Kind wanted = kindOf(g_geneSeconds[number - kOwnBank]);
                    const std::vector<Line> *lines = &g_voice[who].kinds[wanted];
                    for (int step = 1; lines->empty() && step < kKinds; ++step)
                        lines = &g_voice[who].kinds[(wanted + step) % kKinds];
                    const Line &line = (*lines)[std::uniform_int_distribution<size_t>(0u, lines->size() - 1u)(g_random)];
                    ps2x::iop::playHostSound(line.pcm.data(), line.pcm.size(), line.rate, kVolume);
                    SET_GPR_U32(ctx, 2, 0u);
                    ctx->pc = GPR_U32(ctx, 31); // Gene's own line is not played
                    return;
                }
            }
            g_seCall(rdram, ctx, runtime);
        }
    }

    void installSkinVoices(PS2Runtime &runtime)
    {
        if (const char *off = std::getenv("GODHAND_SKIN_VOICES"); off && *off == '0')
            return;
        const uint32_t types[2] = {skinType("GODHAND_SKIN_P1"), skinType("GODHAND_SKIN_P2")};
        bool any = false;
        for (int who = 0; who < 2; ++who)
            any = (types[who] != 0u && loadVoice(types[who], g_voice[who])) || any;
        if (!any)
            return;
        // Gene's own sounds' lengths decide which kind each one is.
        std::vector<uint8_t> pl00;
        if (!readDiscFile("se/pl00.ses", pl00))
        {
            GH_WARN(Game, "skin voices: se/pl00.ses could not be read; Gene keeps his voice");
            return;
        }
        for (uint32_t n = 0u; n < kOwnSounds; ++n)
            if (Line line; decodeSound(pl00, n, line))
                g_geneSeconds[n] = line.seconds;
        g_rdram = runtime.memory().getRDRAM();
        g_seCall = runtime.lookupFunction(kSeCall);
        if (g_seCall && FunctionHooks::instance().replace(kSeCall, "skin_voices", &seCallVoiced, ReplacementStatus::Native, "skins"))
            GH_INFO(Game, "skin voices on");
    }
}
