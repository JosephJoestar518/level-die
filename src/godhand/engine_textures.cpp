#include "godhand/engine_textures.h"

#define XXH_INLINE_ALL
#include "../../thirdparty/pcsx2/3rdparty/include/xxhash.h" // the hash PCSX2 names textures with

#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>

// A copy of GS local memory (4 MB) in the GS's own layout, filled from the host-to-local transfers in the GIF stream
// (BITBLTBUF/TRXPOS/TRXREG/TRXDIR, then IMAGE data). The layout matters: games upload paletted textures through 32-bit
// transfers and sample them as 8-bit or 4-bit ones, which only works block for block as on the hardware.
// Not followed: local-to-local moves, the CLUT buffer (the palette is read from memory when a draw is issued), TEXA, and
// textures drawn by the GS itself (render targets).
namespace godhand::engine
{
    namespace
    {
#include "godhand/engine_gs_tables.inl"

        constexpr uint32_t kVramBytes = 4u * 1024u * 1024u;
        constexpr uint32_t kBlockBytes = 256u, kBlocks = kVramBytes / kBlockBytes;

        struct Transfer
        {
            bool active = false;
            uint32_t bp = 0u, bw = 0u, psm = 0u, x0 = 0u, y0 = 0u, width = 0u, height = 0u;
            uint32_t x = 0u, y = 0u;
            uint32_t carryBits = 0u, carryCount = 0u; // for 24-bit pixels across packets
        };

        struct PathState
        {
            uint32_t loopsLeft = 0u, regIndex = 0u, nreg = 0u, flg = 0u;
            uint64_t regs = 0u;
            uint32_t dwordsLeft = 0u; // REGLIST
            bool plain = false;       // PACKED with no register this file follows: its data is skipped
        };

        // What a TEX0 covers: the memory blocks of its texels and of its palette. Depends on the TEX0 value only.
        struct Footprint
        {
            bool known = false;
            std::vector<uint16_t> blocks;
            uint32_t transfers = ~0u; // g_transfers when `last` was taken: nothing was uploaded since if it is the same
            std::shared_ptr<const TextureRef> last;
        };

        std::mutex g_mutex;
        std::vector<uint8_t> g_vram(kVramBytes, 0u);
        // A hash of each block's contents, recomputed when a snapshot needs a block that was written since. A texture is
        // identified by the hashes of its blocks: the game streams textures (several take turns in the same blocks within a
        // frame, about 380,000 pixels uploaded per frame in stage 2), so "was it written" says nothing, but the contents
        // repeat, and hashing a few hundred blocks is far cheaper than reading the texels back.
        uint64_t g_blockHash[kBlocks] = {};
        bool g_blockDirty[kBlocks] = {};
        uint32_t g_transfers = 0u;
        PathState g_paths[4];
        Transfer g_transfer;
        uint64_t g_tex0[2] = {};
        uint64_t g_bitbltbuf = 0u, g_trxpos = 0u, g_trxreg = 0u;
        // Drawing state, for the primitives sent ready-made (ScreenBatch).
        uint64_t g_alpha[2] = {}, g_test[2] = {}, g_zbuf[2] = {};
        uint64_t g_scissor[2] = {}, g_xyoffset[2] = {};
        uint64_t g_fogcol = 0u; // FOGCOL
        int g_observedPath = 0; // the GIF path of the packet being walked (under g_mutex)
        std::atomic<uint64_t> g_path1Settings{0}; // settings taken from VU1's own packets (see observeGif)
        std::atomic<bool> g_packNames{false};
        uint64_t g_clamp[2] = {}; // CLAMP_1, CLAMP_2
        uint32_t g_fog = 255u;  // the F of the vertex being kicked (XYZF2); 255 without one
        uint32_t g_prim = 0u, g_rgba = 0u, g_uv = 0u;
        float g_q = 1.0f, g_s = 0.0f, g_t = 0.0f;
        void (*g_sink)(ScreenBatch &&) = nullptr;
        bool g_path1Wanted = false;
        ScreenBatch g_batch;
        uint32_t g_batchPrim = ~0u;
        ScreenVertex g_queue[3];
        uint32_t g_queued = 0u; // vertices of the primitive being assembled
        bool g_frameBase[512] = {}; // FRAME's buffer addresses seen: textures there are the GS's own pictures, which are not kept here
        bool g_batchSkipped = false;
        uint64_t g_frame[2] = {};
        // GODHAND_ENGINE_GS_LOG=3 (study): every batch in the order the GS gets it, with its whole state, for a short while
        // from second 62: what the game's passes over the finished picture do. g_regs is every register as last written.
        uint64_t g_regs[0x64] = {};
        std::atomic<uint32_t> g_vuJobsSinceBatch{0};
        bool passLogOn()
        {
            static const bool wanted = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG"); return v && *v == '3'; }();
            static const auto start = std::chrono::steady_clock::now();
            static uint32_t lines = 0u;
            static const int from = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG_AT"); return v && *v ? std::atoi(v) : 62; }(); // another second
            static const uint32_t most = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG_LINES"); return v && *v ? static_cast<uint32_t>(std::atoi(v)) : 900u; }();
            return wanted && std::chrono::steady_clock::now() - start > std::chrono::seconds(from) && lines++ < most;
        }
        // Where the 3D scene is drawn (FRAME when the engine's own VU1 jobs are issued): primitives for other buffers (shadow
        // and filter passes) are left out. Blocks written by local-to-local moves hold copies of the picture, not textures.
        bool g_sceneFrame[512] = {};
        // A frame's address holds a picture the GS drew (true) or something uploaded there since (false): the game also
        // keeps HUD textures where a glow buffer is.
        bool g_pictureAt[512] = {};
        bool g_anySceneFrame = false;
        std::vector<bool> g_copyTarget(0x4000, false);
        std::map<uint64_t, Footprint> g_footprints;                   // by TEX0
        std::map<uint64_t, std::shared_ptr<const TextureRef>> g_byId; // textures read so far, by TextureRef::id
        uint64_t g_statPixels = 0u, g_statSnapshots = 0u, g_statReads = 0u, g_statTexels = 0u; // GODHAND_ENGINE_TEX_STATS
        uint64_t g_statUploadNs = 0u, g_statUploadBytes = 0u, g_statReadNs = 0u, g_statReadCount = 0u, g_statReadTexels = 0u; // its two-second line

        uint32_t bitsPerPixel(uint32_t psm)
        {
            switch (psm)
            {
            case 0x00u: return 32u;
            case 0x01u: return 24u;
            case 0x02u: case 0x0Au: return 16u;
            case 0x13u: case 0x1Bu: return 8u;
            case 0x14u: case 0x24u: case 0x2Cu: return 4u;
            default: return 0u;
            }
        }

        // Where pixel (x, y) of a buffer at block bp, bw * 64 pixels wide, is stored: an index in units of the pixel size.
        uint32_t address32(uint32_t x, uint32_t y, uint32_t bp, uint32_t bw)
        {
            const uint32_t block = bp + ((y >> 5) * bw + (x >> 6)) * 32u + blockTable32[(y >> 3) & 3u][(x >> 3) & 7u];
            return (block * 64u + columnTable32[y & 7u][x & 7u]) & (kVramBytes / 4u - 1u);
        }
        uint32_t address16(uint32_t x, uint32_t y, uint32_t bp, uint32_t bw)
        {
            const uint32_t block = bp + ((y >> 6) * bw + (x >> 6)) * 32u + blockTable16[(y >> 3) & 7u][(x >> 4) & 3u];
            return (block * 128u + columnTable16[y & 7u][x & 15u]) & (kVramBytes / 2u - 1u);
        }
        uint32_t address8(uint32_t x, uint32_t y, uint32_t bp, uint32_t bw)
        {
            const uint32_t block = bp + ((y >> 6) * (bw >> 1) + (x >> 7)) * 32u + blockTable8[(y >> 4) & 3u][(x >> 4) & 7u];
            return (block * 256u + columnTable8[y & 15u][x & 15u]) & (kVramBytes - 1u);
        }
        uint32_t address4(uint32_t x, uint32_t y, uint32_t bp, uint32_t bw)
        {
            const uint32_t block = bp + ((y >> 7) * (bw >> 1) + (x >> 7)) * 32u + blockTable4[(y >> 4) & 7u][(x >> 5) & 3u];
            return (block * 512u + columnTable4[y & 15u][x & 31u]) & (kVramBytes * 2u - 1u);
        }

        // The byte a pixel starts at (for the page it belongs to), then the pixel itself.
        uint32_t byteOf(uint32_t psm, uint32_t x, uint32_t y, uint32_t bp, uint32_t bw)
        {
            switch (bitsPerPixel(psm) == 8u && psm != 0x13u ? 32u : bitsPerPixel(psm) == 4u && psm != 0x14u ? 32u : bitsPerPixel(psm))
            {
            case 16u: return address16(x, y, bp, bw) * 2u;
            case 8u: return address8(x, y, bp, bw);
            case 4u: return address4(x, y, bp, bw) / 2u;
            default: return address32(x, y, bp, bw) * 4u; // 32, 24, and the formats in a 32-bit pixel's top byte
            }
        }

        uint32_t readPixel(uint32_t psm, uint32_t x, uint32_t y, uint32_t bp, uint32_t bw)
        {
            const uint8_t *v = g_vram.data();
            switch (psm)
            {
            case 0x00u: case 0x01u: { uint32_t value; std::memcpy(&value, v + address32(x, y, bp, bw) * 4u, 4u); return psm == 0x01u ? value & 0xFFFFFFu : value; }
            case 0x02u: case 0x0Au: { uint16_t value; std::memcpy(&value, v + address16(x, y, bp, bw) * 2u, 2u); return value; }
            case 0x13u: return v[address8(x, y, bp, bw)];
            case 0x14u: { const uint32_t a = address4(x, y, bp, bw); return (v[a >> 1] >> ((a & 1u) * 4u)) & 0xFu; }
            case 0x1Bu: return v[address32(x, y, bp, bw) * 4u + 3u];
            case 0x24u: return v[address32(x, y, bp, bw) * 4u + 3u] & 0xFu;
            case 0x2Cu: return v[address32(x, y, bp, bw) * 4u + 3u] >> 4;
            default: return 0u;
            }
        }

        void writePixel(uint32_t psm, uint32_t x, uint32_t y, uint32_t bp, uint32_t bw, uint32_t value)
        {
            uint8_t *v = g_vram.data();
            switch (psm)
            {
            case 0x00u: std::memcpy(v + address32(x, y, bp, bw) * 4u, &value, 4u); break;
            case 0x01u: std::memcpy(v + address32(x, y, bp, bw) * 4u, &value, 3u); break;
            case 0x02u: case 0x0Au: std::memcpy(v + address16(x, y, bp, bw) * 2u, &value, 2u); break;
            case 0x13u: v[address8(x, y, bp, bw)] = static_cast<uint8_t>(value); break;
            case 0x14u:
            {
                const uint32_t a = address4(x, y, bp, bw), shift = (a & 1u) * 4u;
                v[a >> 1] = static_cast<uint8_t>((v[a >> 1] & ~(0xFu << shift)) | ((value & 0xFu) << shift));
                break;
            }
            case 0x1Bu: v[address32(x, y, bp, bw) * 4u + 3u] = static_cast<uint8_t>(value); break;
            case 0x24u: { uint8_t &b = v[address32(x, y, bp, bw) * 4u + 3u]; b = static_cast<uint8_t>((b & 0xF0u) | (value & 0xFu)); break; }
            case 0x2Cu: { uint8_t &b = v[address32(x, y, bp, bw) * 4u + 3u]; b = static_cast<uint8_t>((b & 0x0Fu) | ((value & 0xFu) << 4)); break; }
            default: break;
            }
        }

        void putPixel(Transfer &t, uint32_t value)
        {
            const uint32_t x = t.x0 + t.x, y = t.y0 + t.y;
            ++g_statPixels;
            writePixel(t.psm, x, y, t.bp, t.bw, value);
            g_blockDirty[byteOf(t.psm, x, y, t.bp, t.bw) / kBlockBytes] = true;
            if (++t.x == t.width)
            {
                t.x = 0u;
                if (++t.y == t.height)
                    t.active = false;
            }
        }

        // The same for a run of 8-bit or 32-bit pixels that stays in one block and one row: one block lookup for the run.
        // Returns the bytes used.
        uint32_t putRun(Transfer &t, const uint8_t *data, uint32_t bytes)
        {
            const uint32_t x = t.x0 + t.x, y = t.y0 + t.y;
            const bool wide = t.psm == 0x00u;
            const uint32_t blockWidth = wide ? 8u : 16u, size = wide ? 4u : 1u;
            const uint32_t run = std::min({blockWidth - (x % blockWidth), t.width - t.x, bytes / size});
            if (wide)
            {
                const uint8_t *row = columnTable32[y & 7u];
                const uint32_t base = address32(x, y, t.bp, t.bw) - row[x & 7u]; // the block's first pixel
                for (uint32_t k = 0; k < run; ++k)
                    std::memcpy(g_vram.data() + ((base + row[(x + k) & 7u]) & (kVramBytes / 4u - 1u)) * 4u, data + k * 4u, 4u);
                g_blockDirty[(base * 4u & (kVramBytes - 1u)) / kBlockBytes] = true;
            }
            else
            {
                const uint8_t *row = columnTable8[y & 15u];
                const uint32_t base = address8(x, y, t.bp, t.bw) - row[x & 15u];
                for (uint32_t k = 0; k < run; ++k)
                    g_vram[(base + row[(x + k) & 15u]) & (kVramBytes - 1u)] = data[k];
                g_blockDirty[(base & (kVramBytes - 1u)) / kBlockBytes] = true;
            }
            g_statPixels += run;
            t.x += run;
            if (t.x == t.width)
            {
                t.x = 0u;
                if (++t.y == t.height)
                    t.active = false;
            }
            return run * size;
        }

        // A run of 4-bit pixels, two per byte (low half first), that stays in one block and one row. Returns the bytes used.
        uint32_t putRun4(Transfer &t, const uint8_t *data, uint32_t bytes)
        {
            const uint32_t x = t.x0 + t.x, y = t.y0 + t.y;
            const uint32_t pairs = std::min({(32u - (x & 31u)) / 2u, (t.width - t.x) / 2u, bytes});
            const uint16_t *row = columnTable4[y & 15u];
            const uint32_t base = address4(x, y, t.bp, t.bw) - row[x & 31u]; // the block's first pixel, in half bytes
            uint8_t *v = g_vram.data();
            for (uint32_t k = 0; k < pairs * 2u; ++k)
            {
                const uint32_t at = (base + row[(x + k) & 31u]) & (kVramBytes * 2u - 1u), shift = (at & 1u) * 4u;
                const uint32_t value = (data[k >> 1] >> ((k & 1u) * 4u)) & 0xFu;
                v[at >> 1] = static_cast<uint8_t>((v[at >> 1] & ~(0xFu << shift)) | (value << shift));
            }
            g_blockDirty[((base >> 1) & (kVramBytes - 1u)) / kBlockBytes] = true;
            g_statPixels += pairs * 2u;
            t.x += pairs * 2u;
            if (t.x == t.width)
            {
                t.x = 0u;
                if (++t.y == t.height)
                    t.active = false;
            }
            return pairs;
        }

        void imageData(const uint8_t *data, uint32_t bytes)
        {
            Transfer &t = g_transfer;
            const uint32_t bits = bitsPerPixel(t.psm);
            for (uint32_t i = 0; i < bytes && t.active;)
            {
                if ((t.psm == 0x00u && i + 4u <= bytes) || t.psm == 0x13u)
                    i += putRun(t, data + i, bytes - i);
                else if (t.psm == 0x14u && t.width - t.x >= 2u && ((t.x0 + t.x) & 31u) != 31u)
                    i += putRun4(t, data + i, bytes - i);
                else if (bits == 32u && i + 4u <= bytes)
                {
                    uint32_t value;
                    std::memcpy(&value, data + i, 4u);
                    putPixel(t, value);
                    i += 4u;
                }
                else if (bits == 16u && i + 2u <= bytes)
                {
                    uint16_t value;
                    std::memcpy(&value, data + i, 2u);
                    putPixel(t, value);
                    i += 2u;
                }
                else if (bits == 8u)
                    putPixel(t, data[i++]);
                else if (bits == 4u)
                {
                    putPixel(t, data[i] & 0xFu);
                    if (t.active)
                        putPixel(t, data[i] >> 4);
                    ++i;
                }
                else if (bits == 24u)
                {
                    t.carryBits |= static_cast<uint32_t>(data[i++]) << (8u * t.carryCount);
                    if (++t.carryCount == 3u)
                    {
                        putPixel(t, t.carryBits);
                        t.carryBits = 0u;
                        t.carryCount = 0u;
                    }
                }
                else
                    break;
            }
        }

        std::shared_ptr<const TextureRef> snapshotLocked(uint32_t context);
        DrawState drawStateLocked(uint32_t context, uint32_t prim);

        void flushBatch()
        {
            // GODHAND_ENGINE_GS_LOG=1 (study): the wide flat batches, once per distinct setting.
            static const bool log = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG"); return v && *v == '1'; }();
            if (log && g_batch.vertices.size() >= 6u && g_batch.vertices[0].w == 0.0f && std::abs(g_batch.vertices[1].x - g_batch.vertices[0].x) > 300.0f)
            {
                static std::map<uint64_t, int> seen;
                const uint32_t context = (g_batchPrim >> 9) & 1u;
                const uint64_t key = g_batchPrim ^ (g_alpha[context] * 31u) ^ (g_frame[context] * 131u) ^ (g_test[context] * 7u) ^ (g_tex0[context] << 20);
                if (seen[key]++ == 0)
                    std::fprintf(stderr, "[engine-gs] wide flat batch: prim %03x tex0 %016llx alpha %010llx test %05llx frame %016llx rgba %02x%02x%02x%02x verts %zu\n",
                                 g_batchPrim, static_cast<unsigned long long>(g_tex0[context]), static_cast<unsigned long long>(g_alpha[context]),
                                 static_cast<unsigned long long>(g_test[context]), static_cast<unsigned long long>(g_frame[context]), g_batch.vertices[0].rgba[0],
                                 g_batch.vertices[0].rgba[1], g_batch.vertices[0].rgba[2], g_batch.vertices[0].rgba[3], g_batch.vertices.size());
            }
            // GODHAND_ENGINE_GS_LOG=2: each distinct kind of flat, textured batch that is drawn, with its first vertex and whether
            // its texture could be read: what the HUD looks like to this reader.
            static const bool flatLog = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG"); return v && *v == '2'; }();
            if (flatLog && !g_batch.vertices.empty() && g_batch.vertices[0].w == 0.0f && g_batchPrim != ~0u)
            {
                static std::map<uint64_t, int> seen;
                const uint32_t context = (g_batchPrim >> 9) & 1u;
                const uint64_t key = g_batchPrim ^ (g_tex0[context] * 131u) ^ (g_alpha[context] * 31u) ^ (g_test[context] * 7u);
                if (seen.size() < 80u && seen[key]++ == 0)
                {
                    const ScreenVertex &a = g_batch.vertices[0];
                    std::fprintf(stderr,
                                 "[engine-gs] flat batch: prim %03x tex0 %016llx alpha %010llx test %05llx frame %016llx; %zu vertices, first at "
                                 "(%.1f, %.1f) uv (%.3f, %.3f) rgba %02x%02x%02x%02x; texture %s %ux%u\n",
                                 g_batchPrim, static_cast<unsigned long long>(g_tex0[context]), static_cast<unsigned long long>(g_alpha[context]),
                                 static_cast<unsigned long long>(g_test[context]), static_cast<unsigned long long>(g_frame[context]), g_batch.vertices.size(),
                                 a.x, a.y, a.u, a.v, a.rgba[0], a.rgba[1], a.rgba[2], a.rgba[3],
                                 (g_batchPrim & 0x10u) == 0u ? "none" : g_batch.texture ? "read" : "NOT READ", g_batch.texture ? g_batch.texture->width : 0u,
                                 g_batch.texture ? g_batch.texture->height : 0u);
                }
            }
            if ((g_batch.clear || g_batch.fade) && !(g_batch.vertices.size() >= 6u && g_batch.vertices[0].w == 0.0f &&
                                   std::abs(g_batch.vertices[1].x - g_batch.vertices[0].x) + std::abs(g_batch.vertices[2].x - g_batch.vertices[0].x) > 400.0f))
                g_batch.clear = g_batch.fade = false; // not full-screen
            if (!g_batch.vertices.empty() && g_sink)
                g_sink(std::move(g_batch));
            g_batch = ScreenBatch{};
            g_batchPrim = ~0u;
        }

        // A vertex kick (XYZ2/XYZF2; `draws` false for XYZ3/XYZF3 and ADC): assembles triangles, strips, fans and sprites.
        void vertex(uint32_t x, uint32_t y, uint32_t z, bool draws)
        {
            if (!g_sink)
                return;
            const uint32_t type = g_prim & 7u, context = (g_prim >> 9) & 1u;
            const bool textured = (g_prim & 0x10u) != 0u, uvMode = (g_prim & 0x100u) != 0u;
            ScreenVertex v{};
            v.x = x / 16.0f;
            v.y = y / 16.0f;
            std::memcpy(v.rgba, &g_rgba, 4u);
            v.fog = static_cast<uint8_t>(g_fog);
            v.z = z;
            if (textured && uvMode)
            {
                const uint64_t tex0 = g_tex0[context];
                v.u = (g_uv & 0x3FFFu) / 16.0f / static_cast<float>(1u << ((tex0 >> 26) & 0xFu));
                v.v = ((g_uv >> 16) & 0x3FFFu) / 16.0f / static_cast<float>(1u << ((tex0 >> 30) & 0xFu));
            }
            else if (textured && g_q != 0.0f)
            {
                v.u = g_s / g_q;
                v.v = g_t / g_q;
                v.w = g_q > 0.0f && g_q < 1.0e6f && g_q != 1.0f ? 1.0f / g_q : 0.0f;
            }
            if (type < 3u || type > 6u) // points and lines are not drawn yet
                return;
            const uint32_t need = type == 6u ? 2u : 3u;
            if (g_queued == need) // strips and fans keep going; lists and sprites start over
            {
                if (type == 4u)
                    g_queue[0] = g_queue[1], g_queue[1] = g_queue[2], g_queued = 2u;
                else if (type == 5u)
                    g_queue[1] = g_queue[2], g_queued = 2u;
                else
                    g_queued = 0u;
            }
            g_queue[g_queued++] = v;
            if (g_queued < need || !draws)
                return;
            if (g_batchPrim != g_prim)
            {
                flushBatch();
                g_batchPrim = g_prim;
                g_batch.state = drawStateLocked(context, g_prim);
                // A texture at a frame buffer's address is a pass over the finished picture (screen copies, filters): left out.
                const uint32_t tbp = static_cast<uint32_t>(g_tex0[context]) & 0x3FFFu;
                const uint64_t frame = g_frame[context], test = g_test[context];
                g_batchSkipped = (textured && (((tbp & 31u) == 0u && g_frameBase[tbp / 32u]) || g_copyTarget[tbp])) ||
                                 (g_anySceneFrame && !g_sceneFrame[frame & 0x1FFu]) ||           // drawn to another buffer
                                 ((frame >> 32) & 0x00FFFFFFu) == 0x00FFFFFFu;                   // FBMSK: color not written
                // The game's passes over the finished picture (docs/ENGINE.md) are handed on: batches into other frames, and
                // batches whose texture is a frame's picture read as 32-bit color. Still left out: a picture read in another
                // format or drawn in another format (the depth-to-alpha steps of the distance blur), a frame sampling
                // itself, and ordinary textures drawn into a frame the scene is not in. GODHAND_ENGINE_PASSES=0: the rule above.
                static const bool passes = [] { const char *v2 = std::getenv("GODHAND_ENGINE_PASSES"); return !(v2 && *v2 == '0'); }();
                const uint32_t fbp = static_cast<uint32_t>(frame) & 0x1FFu;
                const bool fromPicture = textured && (tbp & 31u) == 0u && g_pictureAt[tbp / 32u];
                // A picture read as 24-bit color (the full-picture tint: Azel's fire, the afterimage) is the 32-bit picture with
                // TEXA's TA0 as every texel's alpha. With TA0 0x80 and the modulate function that is the vertex alpha alone,
                // which is what TCC 0 gives. GODHAND_ENGINE_TINT=0: left out as before.
                // shortcut: only TA0 0x80 with modulate, the one form seen; another form needs the alpha as a uniform.
                static const bool tint = [] { const char *v2 = std::getenv("GODHAND_ENGINE_TINT"); return !(v2 && *v2 == '0'); }();
                const uint32_t sourcePsm = static_cast<uint32_t>(g_tex0[context] >> 20) & 0x3Fu;
                const bool as24 = tint && sourcePsm == 1u && (g_regs[0x3Bu] & 0xFFu) == 0x80u && ((g_tex0[context] >> 35) & 3u) == 0u;
                if (passes)
                    g_batchSkipped = (textured && !fromPicture && g_copyTarget[tbp]) ||
                                     (fromPicture && ((sourcePsm != 0u && !as24) || tbp / 32u == fbp)) ||
                                     ((frame >> 24) & 0x3Fu) != 0u ||
                                     (textured && !fromPicture && g_anySceneFrame && !g_sceneFrame[fbp]);
                g_pictureAt[fbp] = true;
                if (passes && fromPicture && !g_batchSkipped)
                    g_batch.sourceFrame = static_cast<int>(tbp / 32u),
                    g_batch.sourceTex0 = as24 ? g_tex0[context] & ~(1ull << 34) & ~(0x3Full << 20) : g_tex0[context];
                // GODHAND_ENGINE_GS_LOG=2 (study): every kind of batch by where it draws, what it samples and which rule drops
                // it, to find what the HUD is lost to.
                static const bool tallyOn = [] { const char *v2 = std::getenv("GODHAND_ENGINE_GS_LOG"); return v2 && *v2 == '2'; }();
                if (tallyOn)
                {
                    static std::map<uint64_t, uint32_t> tally;
                    static uint32_t started = 0u;
                    const uint32_t reasons = (textured && (tbp & 31u) == 0u && g_frameBase[tbp / 32u] ? 1u : 0u) | (textured && g_copyTarget[tbp] ? 2u : 0u) |
                                             (g_anySceneFrame && !g_sceneFrame[frame & 0x1FFu] ? 4u : 0u) |
                                             (((frame >> 32) & 0x00FFFFFFu) == 0x00FFFFFFu ? 8u : 0u);
                    ++tally[(frame & 0x1FFu) | (static_cast<uint64_t>(textured ? tbp : 0x3FFFFu) << 12) | (static_cast<uint64_t>(reasons) << 32) |
                            (static_cast<uint64_t>(v.w == 0.0f ? 1u : 0u) << 36) | (static_cast<uint64_t>(type) << 40)];
                    if (++started % 60000u == 0u)
                    {
                        for (const auto &[key, n] : tally)
                            if (n >= 30u)
                                std::fprintf(stderr, "[engine-gs] %6u batches: frame %03llx, %s %05llx, %s, type %llu, dropped by:%s%s%s%s%s\n", n,
                                             static_cast<unsigned long long>(key & 0x1FFu), ((key >> 12) & 0xFFFFFu) == 0x3FFFFu ? "untextured" : "texture at",
                                             static_cast<unsigned long long>((key >> 12) & 0xFFFFFu), (key >> 36) & 1u ? "flat" : "3D",
                                             static_cast<unsigned long long>(key >> 40), (key >> 32) & 1u ? " texture-is-a-frame-buffer" : "",
                                             (key >> 32) & 2u ? " texture-was-copied" : "", (key >> 32) & 4u ? " other-frame" : "",
                                             (key >> 32) & 8u ? " color-masked" : "", ((key >> 32) & 0xFu) == 0u ? " nothing (drawn)" : "");
                        tally.clear();
                    }
                }
                // A clear is not blended. The blended full-picture quad the game draws between the scene and the HUD is its
                // fade (alpha 0 most of the time): taken for a clear, fades to black never showed.
                g_batch.clear = !textured && (g_prim & 0x40u) == 0u && ((test >> 16) & 1u) != 0u && ((test >> 17) & 3u) == 1u; // decided for good at the flush
                g_batch.fade = !textured && (g_prim & 0x40u) != 0u && ((test >> 16) & 1u) != 0u && ((test >> 17) & 3u) == 1u;
                if (passLogOn())
                {
                    const uint64_t tex0 = g_tex0[context], zbuf = g_zbuf[context];
                    const ScreenVertex &a = g_queue[0], &b = g_queue[g_queued - 1u];
                    std::fprintf(stderr, "[engine-pass] +%u vu | fb %03llx psm %02llx msk %08llx | z %03llx psm %llx zmsk %llu | prim %03x | tex %05llx psm %02llx %ux%u tcc %llu tfx %llu "
                                         "tex1 %llx texa %llx | alpha %010llx fba %llu pabe %llu colclamp %llu | test %05llx | scissor %016llx | (%.1f %.1f z %u uv %.3f %.3f %02x%02x%02x%02x) "
                                         "(%.1f %.1f z %u uv %.3f %.3f %02x%02x%02x%02x) %s%s%c",
                                 g_vuJobsSinceBatch.exchange(0u), static_cast<unsigned long long>(frame & 0x1FFu), static_cast<unsigned long long>((frame >> 24) & 0x3Fu),
                                 static_cast<unsigned long long>(frame >> 32), static_cast<unsigned long long>(zbuf & 0x1FFu), static_cast<unsigned long long>((zbuf >> 24) & 0xFu),
                                 static_cast<unsigned long long>((zbuf >> 32) & 1u), g_prim, static_cast<unsigned long long>(textured ? tex0 & 0x3FFFu : 0xFFFFFu),
                                 static_cast<unsigned long long>((tex0 >> 20) & 0x3Fu), 1u << ((tex0 >> 26) & 0xFu), 1u << ((tex0 >> 30) & 0xFu),
                                 static_cast<unsigned long long>((tex0 >> 34) & 1u), static_cast<unsigned long long>((tex0 >> 35) & 3u),
                                 static_cast<unsigned long long>(g_regs[0x14u + context]), static_cast<unsigned long long>(g_regs[0x3Bu]),
                                 static_cast<unsigned long long>(g_alpha[context]), static_cast<unsigned long long>(g_regs[0x4Au + context] & 1u),
                                 static_cast<unsigned long long>(g_regs[0x49u] & 1u), static_cast<unsigned long long>(g_regs[0x46u] & 1u),
                                 static_cast<unsigned long long>(test), static_cast<unsigned long long>(g_scissor[context]), a.x, a.y, a.z, a.u, a.v, a.rgba[0], a.rgba[1],
                                 a.rgba[2], a.rgba[3], b.x, b.y, b.z, b.u, b.v, b.rgba[0], b.rgba[1], b.rgba[2], b.rgba[3], v.w == 0.0f ? "flat" : "3D",
                                 g_batchSkipped ? " LEFT OUT" : "", 10);
                }
                if (textured && !g_batchSkipped && g_batch.sourceFrame < 0)
                    g_batch.texture = snapshotLocked(context);
            }
            if (g_batchSkipped)
                return;
            if (type == 6u) // a sprite: the rectangle between two corners, flat
            {
                ScreenVertex a = g_queue[0], d = g_queue[1], b = a, c = d;
                std::memcpy(a.rgba, d.rgba, 4u);
                b = a, c = d;
                b.x = d.x, b.u = d.u;
                c.x = a.x, c.u = a.u;
                a.w = b.w = c.w = d.w = 0.0f;
                for (const ScreenVertex &corner : {a, b, d, a, d, c})
                    g_batch.vertices.push_back(corner);
            }
            else
                for (const ScreenVertex &corner : g_queue)
                    g_batch.vertices.push_back(corner);
        }

        void writeRegister(uint32_t reg, uint64_t value)
        {
            if (reg < 0x64u)
                g_regs[reg] = value;
            switch (reg)
            {
            case 0x00u: g_prim = static_cast<uint32_t>(value) & 0x7FFu; g_queued = 0u; break;
            case 0x01u: g_rgba = static_cast<uint32_t>(value); { const uint32_t q = static_cast<uint32_t>(value >> 32); std::memcpy(&g_q, &q, 4u); } break;
            case 0x02u: { const uint32_t a = static_cast<uint32_t>(value), b = static_cast<uint32_t>(value >> 32); std::memcpy(&g_s, &a, 4u); std::memcpy(&g_t, &b, 4u); } break;
            case 0x03u: g_uv = static_cast<uint32_t>(value); break;
            // Z: bits 32-55 with a fog amount above them (XYZF), or all of bits 32-63 (XYZ).
            case 0x04u: case 0x05u: case 0x0Cu: case 0x0Du:
                vertex(static_cast<uint32_t>(value) & 0xFFFFu, static_cast<uint32_t>(value >> 16) & 0xFFFFu,
                       static_cast<uint32_t>(value >> 32) & ((reg & 1u) ? 0xFFFFFFFFu : 0x00FFFFFFu), reg < 0x0Cu);
                break;
            case 0x18u: case 0x19u: g_xyoffset[reg - 0x18u] = value; break;
            case 0x40u: case 0x41u: g_scissor[reg - 0x40u] = value; break;
            case 0x3Du:
            {
                flushBatch();
                g_fogcol = value;
                // GODHAND_ENGINE_GS_LOG=2 (study): which fog colors are set, through which GIF path, how often.
                static const bool fogLog = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG"); return v && *v == '2'; }();
                if (fogLog)
                {
                    static std::map<uint64_t, uint32_t> writes;
                    static uint32_t total = 0u;
                    ++writes[(static_cast<uint64_t>(g_observedPath) << 32) | (value & 0xFFFFFFu)];
                    if (++total % 20000u == 0u)
                    {
                        for (const auto &[key, n] : writes)
                            std::fprintf(stderr, "[engine-gs] FOGCOL %06llx set %u times through path %llu%c", static_cast<unsigned long long>(key & 0xFFFFFFu), n,
                                         static_cast<unsigned long long>(key >> 32), 10);
                        writes.clear();
                    }
                }
                break;
            }
            case 0x08u: case 0x09u: flushBatch(); g_clamp[reg - 0x08u] = value; break;
            case 0x42u: case 0x43u: flushBatch(); g_alpha[reg - 0x42u] = value; break;
            case 0x4Cu: case 0x4Du: flushBatch(); g_frameBase[value & 0x1FFu] = true; g_frame[reg - 0x4Cu] = value; break;
            case 0x47u: case 0x48u: flushBatch(); g_test[reg - 0x47u] = value; break;
            case 0x4Eu: case 0x4Fu: flushBatch(); g_zbuf[reg - 0x4Eu] = value; break;
            case 0x06u: case 0x07u: flushBatch(); g_tex0[reg - 0x06u] = value; break;
            case 0x50u: g_bitbltbuf = value; break;
            case 0x51u: g_trxpos = value; break;
            case 0x52u: g_trxreg = value; break;
            case 0x53u:
                flushBatch();
                g_transfer = Transfer{};
                if ((value & 3u) == 2u && passLogOn())
                    std::fprintf(stderr, "[engine-pass] move inside GS memory: bitbltbuf %016llx trxpos %016llx trxreg %016llx%c", static_cast<unsigned long long>(g_bitbltbuf),
                                 static_cast<unsigned long long>(g_trxpos), static_cast<unsigned long long>(g_trxreg), 10);
                if ((value & 3u) == 2u) // local to local
                    g_copyTarget[static_cast<uint32_t>(g_bitbltbuf >> 32) & 0x3FFFu] = true;
                if ((value & 3u) == 0u) // host to local
                {
                    Transfer &t = g_transfer;
                    t.bp = static_cast<uint32_t>(g_bitbltbuf >> 32) & 0x3FFFu;
                    if ((t.bp & 31u) == 0u)
                        g_pictureAt[t.bp / 32u] = false; // an upload replaces the picture there
                    t.bw = std::max(static_cast<uint32_t>(g_bitbltbuf >> 48) & 0x3Fu, 1u);
                    t.psm = static_cast<uint32_t>(g_bitbltbuf >> 56) & 0x3Fu;
                    t.x0 = static_cast<uint32_t>(g_trxpos >> 32) & 0x7FFu;
                    t.y0 = static_cast<uint32_t>(g_trxpos >> 48) & 0x7FFu;
                    t.width = static_cast<uint32_t>(g_trxreg) & 0xFFFu;
                    t.height = static_cast<uint32_t>(g_trxreg >> 32) & 0xFFFu;
                    t.active = bitsPerPixel(t.psm) != 0u && t.width != 0u && t.height != 0u;
                    ++g_transfers;
                }
                break;
            default: break;
            }
        }

        // Where the GS keeps palette entry i of a 16x16 palette (CSM1: rows of 8 swapped in pairs).
        uint32_t paletteSlot(uint32_t index)
        {
            return (index & 0xE7u) | ((index & 0x08u) << 1) | ((index & 0x10u) >> 1);
        }

        void toRgba(uint32_t raw, bool sixteenBit, bool noAlpha, bool twentyFourBit, uint64_t texa, uint8_t *out)
        {
            const uint8_t ta0 = static_cast<uint8_t>(texa), ta1 = static_cast<uint8_t>(texa >> 32);
            const bool blackIsClear = ((texa >> 15) & 1u) != 0u; // AEM
            if (sixteenBit)
            {
                out[0] = static_cast<uint8_t>((raw & 0x1Fu) << 3);
                out[1] = static_cast<uint8_t>(((raw >> 5) & 0x1Fu) << 3);
                out[2] = static_cast<uint8_t>(((raw >> 10) & 0x1Fu) << 3);
                // The alpha bit picks TA1 or TA0. Taking every color but black for solid drew the rectangles of flame
                // textures (found in the Stage 2 opening cutscene).
                out[3] = noAlpha ? 0x80u : (raw & 0x8000u) != 0u ? ta1 : blackIsClear && (raw & 0x7FFFu) == 0u ? 0u : ta0;
                return;
            }
            out[0] = static_cast<uint8_t>(raw);
            out[1] = static_cast<uint8_t>(raw >> 8);
            out[2] = static_cast<uint8_t>(raw >> 16);
            out[3] = noAlpha ? 0x80u : twentyFourBit ? (blackIsClear && (raw & 0xFFFFFFu) == 0u ? 0u : ta0) : static_cast<uint8_t>(raw >> 24);
        }

        struct Tex0
        {
            uint32_t tbp, tbw, psm, tw, th, tcc, cbp, cpsm, csa;
            explicit Tex0(uint64_t v)
                : tbp(v & 0x3FFFu), tbw(std::max<uint32_t>((v >> 14) & 0x3Fu, 1u)), psm((v >> 20) & 0x3Fu), tw((v >> 26) & 0xFu),
                  th((v >> 30) & 0xFu), tcc((v >> 34) & 1u), cbp((v >> 37) & 0x3FFFu), cpsm((v >> 51) & 0xFu), csa((v >> 56) & 0x1Fu)
            {
            }
            bool indexed() const { return bitsPerPixel(psm) <= 8u; }
        };

        // Reads the texels and the palette out of GS memory (the slow part: once per distinct contents).
        std::shared_ptr<const TextureRef> snapshotRead(uint64_t tex0, uint64_t id, uint32_t width, uint32_t height, uint32_t entries, uint32_t palettePsm,
                                                       std::shared_ptr<const TextureRef> &slot)
        {
            const Tex0 t(tex0);
            const auto from = std::chrono::steady_clock::now();
            auto ref = std::make_shared<TextureRef>();
            ref->tex0 = tex0;
            ref->texa = g_regs[0x3Bu];
            ref->id = id;
            ref->width = width;
            ref->height = height;
            ref->texels.resize(static_cast<size_t>(width) * height);
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                    ref->texels[static_cast<size_t>(y) * width + x] = readPixel(t.psm, x, y, t.tbp, t.tbw);
            ref->palette.resize(entries);
            for (uint32_t i = 0; i < entries; ++i)
            {
                const uint32_t place = paletteSlot(entries == 256u ? i : t.csa * 16u + i);
                ref->palette[i] = readPixel(palettePsm, place % 16u, place / 16u, t.cbp, 1u);
            }
            // The texture's name in a PCSX2 pack, as GSTextureCache::HashCacheKey::Create and GSTextureReplacements make it.
            // 8-bit, 4-bit and 32-bit textures of at least one memory block are hashed as their blocks lie in GS memory, row
            // by row of blocks; other indexed ones (smaller, or in the high bits of a 32-bit buffer) as one byte a texel.
            // shortcut: 16-bit and 24-bit textures and PCSX2's region names get no name; none is in the owner's pack.
            if (g_packNames && t.tw <= 10u && t.th <= 10u)
            {
                const uint32_t blockWidth = t.psm == 0x13u ? 16u : t.psm == 0x14u ? 32u : 8u, blockHeight = t.psm == 0x00u ? 8u : 16u;
                XXH3_state_t state;
                XXH3_64bits_reset(&state);
                ref->packNamed = true;
                if ((t.psm == 0x13u || t.psm == 0x14u || t.psm == 0x00u) && width >= blockWidth && height >= blockHeight)
                    for (uint32_t y = 0; y < height; y += blockHeight)
                        for (uint32_t x = 0; x < width; x += blockWidth)
                            XXH3_64bits_update(&state, g_vram.data() + byteOf(t.psm, x, y, t.tbp, t.tbw) / kBlockBytes * kBlockBytes, kBlockBytes);
                else if (t.indexed())
                {
                    std::vector<uint8_t> indexes(ref->texels.begin(), ref->texels.end());
                    XXH3_64bits_update(&state, indexes.data(), indexes.size());
                }
                else
                    ref->packNamed = false;
                ref->packHash = XXH3_64bits_digest(&state);
                ref->packBits = t.psm | (t.tw << 6) | (t.th << 10);
                if (entries != 0u)
                {
                    // The palette as PCSX2 holds it: 32-bit colors, 16-bit ones widened with TEXA's alpha.
                    uint32_t colors[256];
                    for (uint32_t i = 0; i < entries; ++i)
                    {
                        uint8_t c[4];
                        toRgba(ref->palette[i], palettePsm != 0x00u, false, false, ref->texa, c);
                        std::memcpy(&colors[i], c, 4u);
                    }
                    ref->packPalette = XXH3_64bits(colors, entries * 4u);
                }
            }
            {
                DecodedTexture decoded;
                decode(*ref, decoded);
                ref->rgba = std::move(decoded.rgba);
                for (size_t i = 3; i < ref->rgba.size(); i += 4u)
                    ref->lowestAlpha = std::min<int>(ref->lowestAlpha, ref->rgba[i]);
                ref->texels = {}, ref->palette = {};
            }
            ++g_statReads;
            g_statTexels += static_cast<size_t>(width) * height;
            g_statReadNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
            ++g_statReadCount, g_statReadTexels += static_cast<size_t>(width) * height;
            slot = ref;
            return ref;
        }
    }

    void observeGif(int path, const uint8_t *data, uint32_t sizeBytes)
    {
        // Path 1 is VU1's own output: vertices under tags whose registers are ST, RGBAQ and XYZ, never texture settings or
        // uploads (about 200,000 qwords a frame in stage 2, which cost more to walk than everything else here).
        if (path == 1 && !(g_path1Wanted && g_sink))
        {
            // The vertices are not wanted (the engine reads the job itself), but a program may send settings in its own packets
            // (TEX0, CLAMP, ALPHA, TEST, fog color: address + data), and the GS draws the job's vertices with those. Only the
            // tags are walked here; vertex data is stepped over a tag at a time.
            std::unique_lock<std::mutex> lock(g_mutex);
            for (uint32_t offset = 0u; offset + 16u <= sizeBytes;)
            {
                uint64_t lo, hi;
                std::memcpy(&lo, data + offset, 8u);
                std::memcpy(&hi, data + offset + 8u, 8u);
                offset += 16u;
                const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>(lo >> 58) & 3u;
                uint32_t nreg = static_cast<uint32_t>(lo >> 60) & 0xFu;
                if (nreg == 0u)
                    nreg = 16u;
                if (flg != 0u)
                {
                    offset += flg == 1u ? ((nloop * nreg + 1u) & ~1u) * 8u : nloop * 16u;
                    continue;
                }
                bool settings = false;
                for (uint32_t r = 0; r < nreg; ++r)
                    settings = settings || ((hi >> (4u * r)) & 0xFu) == 0xEu;
                if (!settings)
                {
                    offset += nloop * nreg * 16u;
                    continue;
                }
                for (uint32_t loop = 0; loop < nloop; ++loop)
                    for (uint32_t r = 0; r < nreg && offset + 16u <= sizeBytes; ++r, offset += 16u)
                    {
                        if (((hi >> (4u * r)) & 0xFu) != 0xEu)
                            continue;
                        uint64_t value, address;
                        std::memcpy(&value, data + offset, 8u);
                        std::memcpy(&address, data + offset + 8u, 8u);
                        const uint32_t reg = static_cast<uint32_t>(address & 0xFFu);
                        // Settings only: vertex and primitive registers (0x00-0x05, 0x0A-0x0D) would start drawing.
                        if ((reg >= 0x06u && reg <= 0x09u) || reg >= 0x14u)
                        {
                            ++g_path1Settings;
                            writeRegister(reg, value);
                        }
                    }
            }
            return;
        }
        if (path != 1 && path != 2 && path != 3)
            return;
        std::unique_lock<std::mutex> lock(g_mutex);
        g_observedPath = path;
        PathState &state = g_paths[path];
        for (uint32_t offset = 0u; offset + 16u <= sizeBytes;)
        {
            uint64_t lo, hi;
            std::memcpy(&lo, data + offset, 8u);
            std::memcpy(&hi, data + offset + 8u, 8u);
            if (state.loopsLeft == 0u && state.dwordsLeft == 0u)
            {
                offset += 16u;
                state.loopsLeft = static_cast<uint32_t>(lo & 0x7FFFu);
                state.flg = static_cast<uint32_t>(lo >> 58) & 3u;
                state.nreg = static_cast<uint32_t>(lo >> 60) & 0xFu;
                if (state.nreg == 0u)
                    state.nreg = 16u;
                state.regs = hi;
                state.regIndex = 0u;
                if ((lo >> 46) & 1u) // PRE: the tag sets PRIM
                    writeRegister(0x00u, (lo >> 47) & 0x7FFu);
                state.plain = state.flg == 0u && !g_sink; // with a sink every register may draw
                for (uint32_t r = 0; r < state.nreg && state.plain; ++r)
                {
                    const uint32_t reg = static_cast<uint32_t>(hi >> (4u * r)) & 0xFu;
                    state.plain = reg != 0xEu && reg != 0x6u && reg != 0x7u;
                }
                if (state.flg == 1u)
                {
                    state.dwordsLeft = state.loopsLeft * state.nreg;
                    state.loopsLeft = 0u;
                }
                continue;
            }
            if (state.dwordsLeft != 0u) // REGLIST: two registers per qword
            {
                for (const uint64_t value : {lo, hi})
                    if (state.dwordsLeft != 0u)
                    {
                        writeRegister(static_cast<uint32_t>(state.regs >> (4u * state.regIndex)) & 0xFu, value);
                        state.regIndex = (state.regIndex + 1u) % state.nreg;
                        --state.dwordsLeft;
                    }
                offset += 16u;
            }
            else if (state.flg == 0u && state.plain)
            {
                const uint32_t qwords = std::min(state.loopsLeft * state.nreg - state.regIndex, (sizeBytes - offset) / 16u);
                const uint32_t done = state.regIndex + qwords;
                state.loopsLeft -= done / state.nreg;
                state.regIndex = done % state.nreg;
                offset += qwords * 16u;
            }
            else if (state.flg == 0u) // PACKED: one register per qword; 0xE = address + data
            {
                const uint32_t reg = static_cast<uint32_t>(state.regs >> (4u * state.regIndex)) & 0xFu;
                // PACKED spreads some registers over the qword; they are put back in the register's own layout.
                switch (reg)
                {
                case 0xEu: writeRegister(static_cast<uint32_t>(hi & 0xFFu), lo); break;
                case 0x0u: case 0x6u: case 0x7u: writeRegister(reg, lo); break;
                case 0x1u:
                {
                    uint32_t q;
                    std::memcpy(&q, &g_q, 4u);
                    writeRegister(0x01u, (lo & 0xFFu) | ((lo >> 32) & 0xFFu) << 8 | (hi & 0xFFu) << 16 | ((hi >> 32) & 0xFFu) << 24 | static_cast<uint64_t>(q) << 32);
                    break;
                }
                case 0x2u:
                {
                    const uint32_t q = static_cast<uint32_t>(hi);
                    std::memcpy(&g_q, &q, 4u);
                    writeRegister(0x02u, lo);
                    break;
                }
                case 0x3u: writeRegister(0x03u, (lo & 0x3FFFu) | ((lo >> 32) & 0x3FFFu) << 16); break;
                case 0x4u: case 0x5u: // XYZF2, XYZ2; bit 111 (ADC) makes it a no-draw kick
                    g_fog = reg == 0x4u ? static_cast<uint32_t>((hi >> 36) & 0xFFu) : 255u; // F: bits 100-107
                    // PACKED keeps Z in bits 68-91 (XYZF2) or 64-95 (XYZ2): handed on as XYZ2's 32 bits.
                    writeRegister(((hi >> 47) & 1u) ? 0x0Du : 0x05u, (lo & 0xFFFFu) | ((lo >> 32) & 0xFFFFu) << 16 |
                                                                         (reg == 0x4u ? (hi >> 4) & 0xFFFFFFu : hi & 0xFFFFFFFFu) << 32);
                    break;
                default: break;
                }
                if (++state.regIndex == state.nreg)
                {
                    state.regIndex = 0u;
                    --state.loopsLeft;
                }
                offset += 16u;
            }
            else // IMAGE (and the disabled format, which carries data the same way)
            {
                const uint32_t qwords = std::min(state.loopsLeft, (sizeBytes - offset) / 16u);
                if (state.flg == 2u)
                {
                    const auto from = std::chrono::steady_clock::now();
                    imageData(data + offset, qwords * 16u);
                    g_statUploadNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
                    g_statUploadBytes += qwords * 16u;
                }
                state.loopsLeft -= qwords;
                offset += qwords * 16u;
            }
        }
        flushBatch();
        // GODHAND_ENGINE_TEX_STATS=1: every two seconds, where this tracker's time went: uploads into the copy of GS
        // memory, and textures read back out of it.
        static const bool stats = [] { const char *v = std::getenv("GODHAND_ENGINE_TEX_STATS"); return v && *v == '1'; }();
        static auto since = std::chrono::steady_clock::now();
        if (const auto now = std::chrono::steady_clock::now(); stats && now - since >= std::chrono::seconds(2))
        {
            std::fprintf(stderr, "[engine-tex] in 2 s: uploads %.1f ms for %.2f MB, textures read back %.1f ms for %llu (%.2f M texels)%c", g_statUploadNs / 1e6,
                         g_statUploadBytes / 1048576.0, g_statReadNs / 1e6, static_cast<unsigned long long>(g_statReadCount), g_statReadTexels / 1e6, 10);
            g_statUploadNs = g_statUploadBytes = g_statReadNs = g_statReadCount = g_statReadTexels = 0u;
            since = now;
        }
    }

    void setScreenSink(void (*sink)(ScreenBatch &&batch))
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_sink = sink;
    }

    uint64_t path1Settings()
    {
        return g_path1Settings.load(std::memory_order_relaxed);
    }

    void wantPackNames(bool wanted)
    {
        g_packNames = wanted;
    }

    void wantPath1(bool wanted)
    {
        g_path1Wanted = wanted; // only read on the thread that feeds path 1
        if (!wanted)            // one of the engine's own jobs was issued: this is the scene's buffer
        {
            g_sceneFrame[g_frame[0] & 0x1FFu] = true;
            g_pictureAt[g_frame[0] & 0x1FFu] = true;
            g_anySceneFrame = true;
        }
    }

    DrawState drawState(uint32_t context, uint32_t prim)
    {
        ++g_vuJobsSinceBatch; // read before and after each VU1 job's run (for the pass log)
        std::lock_guard<std::mutex> lock(g_mutex);
        return drawStateLocked(context, prim);
    }

    std::shared_ptr<const TextureRef> snapshot(uint32_t context)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return snapshotLocked(context);
    }

    namespace
    {
    DrawState drawStateLocked(uint32_t context, uint32_t prim)
    {
        DrawState state;
        const uint64_t test = g_test[context & 1u];
        state.alpha = g_alpha[context & 1u];
        state.blended = (prim & 0x40u) != 0u;
        state.depthTest = ((test >> 16) & 1u) != 0u && ((test >> 17) & 3u) >= 2u; // ZTE with GEQUAL or GREATER
        state.depthWrite = (g_zbuf[context & 1u] >> 32 & 1u) == 0u;              // ZMSK clear
        state.zMax = ((g_zbuf[context & 1u] >> 24) & 3u) == 2u ? 0xFFFFu : 0xFFFFFFu;  // PSMZ16 and 16S; 24 bits otherwise
        // SCISSOR is in buffer pixels (inclusive); XYOFFSET (12.4 fixed point) is where the buffer's corner sits in drawing
        // coordinates.
        const uint64_t scissor = g_scissor[context & 1u], offset = g_xyoffset[context & 1u];
        const float originX = static_cast<float>(offset & 0xFFFFu) / 16.0f, originY = static_cast<float>((offset >> 32) & 0xFFFFu) / 16.0f;
        state.left = originX + static_cast<float>(scissor & 0x7FFu);
        state.right = originX + static_cast<float>((scissor >> 16) & 0x7FFu) + 1.0f;
        state.top = originY + static_cast<float>((scissor >> 32) & 0x7FFu);
        state.bottom = originY + static_cast<float>((scissor >> 48) & 0x7FFu) + 1.0f;
        if (scissor == 0u)
            state.left = state.right = state.top = state.bottom = 0.0f; // never set: not known
        state.fog = (prim & 0x20u) != 0u;
        state.test = static_cast<uint32_t>(test) & 0x7FFFFu;
        state.clamp = (prim & 0x10u) != 0u ? g_clamp[context & 1u] : 0u;
        state.fogColor = state.fog ? static_cast<uint32_t>(g_fogcol) & 0xFFFFFFu : 0u;
        state.frame = static_cast<uint32_t>(g_frame[context & 1u]) & 0x1FFu;
        state.frameMask = static_cast<uint32_t>(g_frame[context & 1u] >> 32);
        return state;
    }

    std::shared_ptr<const TextureRef> snapshotLocked(uint32_t context)
    {
        const uint64_t tex0 = g_tex0[context & 1u];
        const Tex0 t(tex0);
        if (bitsPerPixel(t.psm) == 0u)
            return nullptr;
        Footprint &footprint = g_footprints[tex0];
        if (footprint.last && footprint.transfers == g_transfers)
            return footprint.last;
        static const bool stats = [] { const char *v = std::getenv("GODHAND_ENGINE_TEX_STATS"); return v && *v == '1'; }();
        if (stats && ++g_statSnapshots % 20000u == 0u)
        {
            std::fprintf(stderr, "[engine-tex] per 20000 draws: %u transfers so far, %llu pixels uploaded, %llu textures read (%llu texels), %zu kept\n",
                         g_transfers, static_cast<unsigned long long>(g_statPixels), static_cast<unsigned long long>(g_statReads),
                         static_cast<unsigned long long>(g_statTexels), g_byId.size());
            g_statPixels = g_statReads = g_statTexels = 0u;
        }
        const uint32_t width = 1u << std::min(t.tw, 10u), height = 1u << std::min(t.th, 10u);
        const uint32_t entries = !t.indexed() ? 0u : bitsPerPixel(t.psm) == 8u ? 256u : 16u, palettePsm = t.cpsm == 0u ? 0x00u : 0x02u;
        const auto paletteAt = [&](uint32_t i, uint32_t &x, uint32_t &y)
        {
            const uint32_t slot = paletteSlot(entries == 256u ? i : t.csa * 16u + i);
            x = slot % 16u, y = slot / 16u;
        };
        if (!footprint.known)
        {
            std::vector<bool> touched(kBlocks, false);
            for (uint32_t y = 0; y < height; ++y)
                for (uint32_t x = 0; x < width; ++x)
                    touched[byteOf(t.psm, x, y, t.tbp, t.tbw) / kBlockBytes] = true;
            for (uint32_t i = 0; i < entries; ++i)
            {
                uint32_t x, y;
                paletteAt(i, x, y);
                touched[byteOf(palettePsm, x, y, t.cbp, 1u) / kBlockBytes] = true;
            }
            for (uint32_t block = 0; block < kBlocks; ++block)
                if (touched[block])
                    footprint.blocks.push_back(static_cast<uint16_t>(block));
            footprint.known = true;
        }
        // The contents, and the TEX0 fields decode() reads besides the addresses (format, size, alpha use, palette format, and
        // the palette offset, which picks 16 of a block's entries).
        uint64_t id = 0xCBF29CE484222325ull ^ ((tex0 >> 20) & 0x7FFFull) ^ (static_cast<uint64_t>(t.cpsm) << 16) ^ (static_cast<uint64_t>(t.csa) << 20);
        for (const uint16_t block : footprint.blocks)
        {
            if (g_blockDirty[block])
            {
                uint64_t h = 0xCBF29CE484222325ull;
                for (uint32_t i = 0; i < kBlockBytes; i += 8u)
                {
                    uint64_t word;
                    std::memcpy(&word, g_vram.data() + block * kBlockBytes + i, 8u);
                    h = (h ^ word) * 0x100000001B3ull;
                }
                g_blockHash[block] = h;
                g_blockDirty[block] = false;
            }
            id = (id ^ g_blockHash[block]) * 0x100000001B3ull;
        }
        // When the store is full, what nothing else holds any more goes: contents no TEX0 shows now and no draw in
        // flight uses. (Until November 17, 2026 everything was dropped, and every texture on the screen was read out of
        // GS memory again at once: a dip in the frame rate each time the store filled.)
        static size_t limit = 2048u;
        if (g_byId.size() > limit)
        {
            for (auto it = g_byId.begin(); it != g_byId.end();)
                it = it->second.use_count() == 1 ? g_byId.erase(it) : std::next(it);
            limit = std::max<size_t>(2048u, g_byId.size() * 2u);
        }
        std::shared_ptr<const TextureRef> &kept = g_byId[id];
        if (!kept)
            snapshotRead(tex0, id, width, height, entries, palettePsm, kept);
        footprint.transfers = g_transfers;
        footprint.last = kept;
        return kept;
    }
    } // namespace

    void decode(const TextureRef &ref, DecodedTexture &out)
    {
        const Tex0 t(ref.tex0);
        out.width = ref.width;
        out.height = ref.height;
        if (!ref.rgba.empty()) // made when the texture was read
        {
            out.rgba = ref.rgba;
            return;
        }
        out.rgba.resize(ref.texels.size() * 4u);
        const bool indexed = !ref.palette.empty();
        const bool sixteenBit = indexed ? t.cpsm != 0u : (t.psm == 0x02u || t.psm == 0x0Au);
        const bool noAlpha = t.tcc == 0u; // the vertex alpha is used then
        const bool twentyFourBit = !indexed && t.psm == 0x01u;
        for (size_t i = 0; i < ref.texels.size(); ++i)
        {
            const uint32_t texel = ref.texels[i];
            toRgba(indexed ? ref.palette[texel < ref.palette.size() ? texel : 0u] : texel, sixteenBit, noAlpha, twentyFourBit, ref.texa, &out.rgba[i * 4u]);
        }
    }
}
