#include "godhand/engine_capture.h"
#include "godhand/engine_textures.h"
#include "godhand/engine_texture_pack.h"
#include "godhand/function_hooks.h"
#include "godhand/log.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_vu1_run_hooks.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_async_vif.h"
#include "runtime/ps2_gif_observer.h"
#include "runtime/gs/gs_pcsx2_backend.h"

#include "pcsx2gs_api.h"
#include "raylib.h"
#include "raymath.h"
#include "rlgl.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <array>
#include <cmath>
#include <string>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// The few OpenGL calls rlgl has no wrapper for (opengl32 exports them): the GS's depth compare, an empty depth of 0,
// depth clamping and the near cut.
extern "C" {
__declspec(dllimport) void __stdcall glDepthFunc(unsigned int function);
__declspec(dllimport) void __stdcall glClearDepth(double depth);
__declspec(dllimport) void __stdcall glClear(unsigned int mask);
__declspec(dllimport) void __stdcall glEnable(unsigned int capability);
__declspec(dllimport) void __stdcall glDisable(unsigned int capability);
__declspec(dllimport) void __stdcall glFinish(void);
__declspec(dllimport) void __stdcall glGetIntegerv(unsigned int name, int *value);
__declspec(dllimport) void __stdcall glDrawBuffer(unsigned int mode);
__declspec(dllimport) void __stdcall glReadPixels(int x, int y, int width, int height, unsigned int format, unsigned int type, void *pixels);
__declspec(dllimport) void __stdcall glReadBuffer(unsigned int mode);
__declspec(dllimport) void __stdcall glPolygonOffset(float factor, float units);
__declspec(dllimport) void __stdcall glGenTextures(int count, unsigned int *names);
__declspec(dllimport) void __stdcall glBindTexture(unsigned int target, unsigned int name);
__declspec(dllimport) void __stdcall glPixelStorei(unsigned int name, int value);
__declspec(dllimport) void __stdcall glTexParameteri(unsigned int target, unsigned int name, int value);
__declspec(dllimport) void __stdcall glTexSubImage2D(unsigned int target, int level, int x, int y, int width, int height, unsigned int dataFormat, unsigned int type,
                                                     const void *texels);
__declspec(dllimport) void __stdcall glTexImage2D(unsigned int target, int level, int format, int width, int height, int border, unsigned int dataFormat,
                                                  unsigned int type, const void *texels);
__declspec(dllimport) void *__stdcall wglGetProcAddress(const char *name); // the renderbuffer calls rlgl has no wrapper for
void glfwSwapInterval(int interval); // raylib's own GLFW
}

// Scene capture for the new engine (docs/ENGINE.md). cModel_Trans(model) is the game's per-model draw, called each update
// after the bone matrices are built (it does not build them itself). A model holds its part count at +0x2B4 and its first
// part at +0x144; parts link on through +0x144, to their parent through +0x148, and keep their world matrix at +0x80
// (sceVu0 layout: four columns, translation in the last). The camera in use is at 0x5CAFF0, its view matrix at +0x140;
// func_001538F0 writes the projection to 0x4A6940.
namespace godhand
{
    namespace
    {
        constexpr uint32_t kModelTrans = 0x14A3E8u;
        constexpr uint32_t kFrameCounter = 0x7476B0u;
        constexpr uint32_t kCurrentCamera = 0x5CAFF0u;
        constexpr uint32_t kProjection = 0x4A6940u;
        constexpr uint32_t kMaxParts = 256u;

        using Matrix = std::array<float, 16>;

        struct Model
        {
            uint32_t address = 0u;
            std::vector<Matrix> parts;
            std::vector<int> parents; // index into parts, -1 for none
            std::vector<std::array<float, 9>> probes; // dump only: translations at part+0x00, +0x40, +0x80
        };

        struct Scene
        {
            uint32_t frame = 0u;
            Matrix view{};
            Matrix projection{};
            std::array<float, 4> eye{}; // camera+0x210 (the draw packets carry it too)
            std::vector<Model> models;
        };

        uint8_t *g_rdram = nullptr;
        GuestFunction g_modelTrans = nullptr;
        uint32_t g_partMatrix = 0x80u; // GODHAND_ENGINE_PART_MATRIX=<hex offset>: which of a part's matrices is its world one
        bool g_flipY = true; // view-space y is up and GS y is down (settled by GODHAND_ENGINE_OVERLAY_BOTH in a cutscene)
        Scene g_building, g_done;
        std::mutex g_doneMutex;
        FILE *g_dump = nullptr;
        uint32_t g_dumpEvery = 60u;

        uint32_t word(uint32_t address)
        {
            uint32_t value;
            std::memcpy(&value, g_rdram + (address & 0x01FFFFFCu), 4u);
            return value;
        }

        Matrix matrixAt(uint32_t address)
        {
            Matrix m;
            std::memcpy(m.data(), g_rdram + (address & 0x01FFFFF0u), sizeof(m));
            return m;
        }

        // sceVu0 order: m[0..3] is the first column, so v' = c0*x + c1*y + c2*z + c3*w.
        std::array<float, 4> transformBy(const Matrix &m, const std::array<float, 4> &v)
        {
            std::array<float, 4> out{};
            for (int row = 0; row < 4; ++row)
                out[row] = m[row] * v[0] + m[4 + row] * v[1] + m[8 + row] * v[2] + m[12 + row] * v[3];
            return out;
        }

        // World point to GS drawing coordinates. The game's projection (0x4A6940) has no perspective row: the VU1 programs divide
        // by the view depth first, then scale and offset by it. False behind the camera.
        bool toScreen(const Scene &scene, float wx, float wy, float wz, float &sx, float &sy, bool flipY = g_flipY)
        {
            const auto v = transformBy(scene.view, {wx, wy, wz, 1.0f});
            if (v[2] <= 0.01f)
                return false; // the camera looks down +z of view space (a 1.9-unit Gene was at +8 in a dump)
            const float inv = 1.0f / v[2];
            sx = scene.projection[0] * v[0] * inv + scene.projection[12];
            sy = scene.projection[5] * (flipY ? -v[1] : v[1]) * inv + scene.projection[13];
            return true;
        }

        void dumpScene(const Scene &scene)
        {
            std::fprintf(g_dump, "frame %u models %zu\n", scene.frame, scene.models.size());
            std::fprintf(g_dump, " view");
            for (float f : scene.view)
                std::fprintf(g_dump, " %.4f", f);
            std::fprintf(g_dump, "\n proj");
            for (float f : scene.projection)
                std::fprintf(g_dump, " %.4f", f);
            std::fprintf(g_dump, "\n");
            for (const Model &model : scene.models)
            {
                if (model.parts.empty())
                    continue;
                std::fprintf(g_dump, " model %08x parts %zu  eye %.2f %.2f %.2f  root distance %.2f\n", model.address, model.parts.size(),
                             scene.eye[0], scene.eye[1], scene.eye[2],
                             std::sqrt((model.parts[0][12] - scene.eye[0]) * (model.parts[0][12] - scene.eye[0]) +
                                       (model.parts[0][13] - scene.eye[1]) * (model.parts[0][13] - scene.eye[1]) +
                                       (model.parts[0][14] - scene.eye[2]) * (model.parts[0][14] - scene.eye[2])));
                for (size_t i = 0; i < model.probes.size(); ++i)
                {
                    const auto &p = model.probes[i];
                    std::fprintf(g_dump, "  part %zu parent %d  +00 %.2f %.2f %.2f  +40 %.2f %.2f %.2f  +80 %.2f %.2f %.2f", i, model.parents[i],
                                 p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8]);
                    for (int k = 0; k < 3; ++k)
                    {
                        const auto v = transformBy(scene.view, {p[k * 3], p[k * 3 + 1], p[k * 3 + 2], 1.0f});
                        float sx = 0.0f, sy = 0.0f;
                        const bool front = toScreen(scene, p[k * 3], p[k * 3 + 1], p[k * 3 + 2], sx, sy);
                        std::fprintf(g_dump, "  [%d] vz %.2f -> %s%.0f %.0f", k, v[2], front ? "" : "behind ", sx, sy);
                    }
                    std::fprintf(g_dump, "\n");
                }
            }
            std::fflush(g_dump);
        }

        // A new update started: hand the finished scene to the host thread.
        void finishIfNewFrame()
        {
            const uint32_t frame = word(kFrameCounter);
            if (frame == g_building.frame)
                return;
            if (!g_building.models.empty())
            {
                if (g_dump && g_building.frame % g_dumpEvery == 0u)
                    dumpScene(g_building);
                std::lock_guard<std::mutex> lock(g_doneMutex);
                std::swap(g_done, g_building);
            }
            g_building.models.clear();
            g_building.frame = frame;
            if (const uint32_t camera = word(kCurrentCamera))
            {
                g_building.view = matrixAt(camera + 0x140u);
                std::memcpy(g_building.eye.data(), g_rdram + ((camera + 0x210u) & 0x01FFFFF0u), 16u);
            }
            g_building.projection = matrixAt(kProjection);
        }

        // VU1 jobs read from VU1 data memory as the VIF left it (PS2Memory::setVu1BatchObserver), so every VIF rule is already
        // applied. See docs/ENGINE.md for the two layouts. Each job is kept with the to-screen matrix the VU1 program itself
        // uses and its vertices in the space that matrix takes (world for skinned batches, local for stage jobs), so drawing
        // needs nothing from the game thread. GODHAND_ENGINE_VU_OBJ=<file> writes the jobs of the update after
        // GODHAND_ENGINE_DUMP_AFTER: "j <stamp> <kind> <16 matrix floats>",
        // then "p x y z flags r g b a u v" per vertex (flags: bit 15 = no triangle ends here).
        struct VuVertex
        {
            float x, y, z, u, v;
            uint32_t flags;
            uint32_t color[4];
            float light; // 1: the color is the final one (the stage's color factor and the characters' lighting are applied)
            uint32_t rawAlpha = 0u; // the vertex's alpha before the program's arithmetic (for the vertex check)
            float fog = 255.0f;     // the GS's F: 255 = no fog, 0 = all fog color
            float depth = 0.0f;     // 'g' jobs: the GS's Z as kicked (VU1 jobs get theirs from the to-screen matrix)
        };
        // A skinned vertex as the game sends it, for the view's vertex shader (36 bytes, the vertex buffer's layout).
        struct SkinVertex
        {
            float position[3];
            float uv[2];       // with the batch's texture offset added
            uint8_t color[4];  // before lighting
            uint8_t bone[4];   // which of the 48 matrices each weight goes with (255: none)
            uint8_t weight[4]; // of 100
            int8_t normal[3];  // over 127
            uint8_t flags;     // bit 0: winding, bit 7: no triangle ends here
        };
        // What a skinned batch is drawn with: the bone matrices and the lighting data of its VU1 program (readSkinned).
        struct SkinData
        {
            // The 48 bone matrices. Batches of one model follow each other with the same matrices, so they share one copy:
            // the reader copies them only when they change, and the view sends them to the GPU only when the copy changes.
            std::shared_ptr<const std::array<float, 48 * 16>> bones;
            float lightDirection[3][4], lightColor[3][4], material[4], ambient[4];
            float shine[4]; // the highlight program's direction; w: how many times the shine is squared, 0 = no shine
            float fog = 255.0f;
            std::vector<SkinVertex> vertices; // the strip, in order
        };
        static_assert(offsetof(SkinData, fog) - offsetof(SkinData, lightDirection) == 36u * sizeof(float), "sameSkin compares these as one block");
        struct VuJob
        {
            std::shared_ptr<const SkinData> skin; // 'c' jobs skinned and lit by the GPU; `vertices` is then only filled for the vertex check
            uint32_t stamp = 0u; // the update it belongs to
            uint64_t serial = 0u; // counts the VU1 jobs, to find one again after its run
            uint64_t image = 0u;  // the VU1 program that drew it (0 for ready-made primitives)
            Matrix clip{};        // the program's clip matrix (stage: VU address 4, characters: 196); hasClip says it is set
            bool hasClip = false;
            char kind = 's';     // 's' stage, 'c' skinned (characters and props), 'g' ready-made GS primitives (HUD, effects)
            float materialAlpha = 0.0f, ambientW = 0.0f; // skinned: for the vertex check's detail lines
            std::shared_ptr<const engine::TextureRef> texture; // as GS memory had it when the job started; null = untextured
            engine::DrawState state; // blending and depth, as the GS had them set
            bool flat = false;       // 'g' only: screen primitives without depth (the HUD): strips of three, no strip flags
            int sourceFrame = -1;    // 'g' only: the texture is the picture in this GS frame (engine::ScreenBatch), read with sourceTex0
            uint64_t sourceTex0 = 0u;
            Matrix toScreen{};
            std::vector<VuVertex> vertices;
        };
        std::mutex g_vuMutex;
        std::vector<VuJob> g_vuJobs; // the update being collected (VU thread)
        uint32_t g_vuStamp = 0u;
        bool g_vuExport = false;     // GODHAND_ENGINE_VU_OBJ still to be written
        bool g_vuLive = false;       // GODHAND_ENGINE_VIEW: each finished update goes to the window thread
        std::mutex g_liveMutex;
        std::shared_ptr<const std::vector<VuJob>> g_liveJobs; // the last finished update
        std::chrono::steady_clock::time_point g_liveAt;       // when it was handed over
        std::atomic<uint32_t> g_clearColor{0u};               // what the game clears the picture to (red in the low byte)
        // GODHAND_ENGINE_FPS=<n> (0: off): the view draws n frames a second, each between the last two updates (drawEngineView).
        int g_viewFps = 0;
        // GODHAND_ENGINE_SCALE ([NativeRenderer] ResolutionScale): 0 = the picture is drawn at the size it has in the
        // window; above 0 = at that many times the PS2's own picture (512 x 448). Read every frame, so it can change live.
        float g_viewScale = 0.0f;
        // GODHAND_ENGINE_MSAA ([NativeRenderer] Msaa): 0 = off, 2, 4 or 8 samples a pixel. GODHAND_ENGINE_FXAA (Fxaa): 1 = edges
        // smoothed over the finished picture instead (cheaper, softer). Both read every frame.
        int g_viewMsaa = 0;
        bool g_viewFxaa = false;
        // The post effects (final steps, item 5), read every frame: Sharpen, Bloom and MotionBlur 0 (off) to 1, Deband 0 or 1.
        float g_viewSharpen = 0.0f, g_viewBloom = 0.0f, g_viewMotionBlur = 0.0f, g_viewSsao = 0.0f, g_viewOutline = 0.0f, g_viewVibrance = 0.0f, g_viewVignette = 0.0f;
        // HDR (final steps, item 6): linear-light blending in 16-bit float frames, tonemapped (ACES, times Exposure) at the end.
        bool g_viewHdr = false;
        float g_viewExposure = 1.0f;
        // Shadows (final steps, item 7): 0 (off) to 1, how much light a shadow takes; ShadowSize the light's picture.
        float g_viewShadows = 0.0f;
        int g_viewShadowSize = 2048;
        bool g_viewDeband = false;
        // Texture filtering, read every update. Mipmaps: 0 = as the PS2 (level 0, bilinear), 1 = the nearest mipmap level,
        // 2 = trilinear. Anisotropic: 1 (off) to 16; above 1 it needs mipmaps and works as trilinear.
        int g_viewMipmaps = 0;
        int g_viewAniso = 1;
        bool g_viewTextures = false; // replacement textures (engine_texture_pack.h), set at the start

        void writeVuJobs()
        {
            const char *path = std::getenv("GODHAND_ENGINE_VU_OBJ");
            FILE *file = path ? std::fopen(path, "w") : nullptr;
            if (!file)
                return;
            for (const VuJob &job : g_vuJobs)
            {
                std::fprintf(file, "j %u %c", job.stamp, job.kind);
                for (float f : job.toScreen)
                    std::fprintf(file, " %g", f);
                std::fprintf(file, " %016llx", static_cast<unsigned long long>(job.texture ? job.texture->tex0 : 0u)); // TEX0, 0 = none
                std::fprintf(file, " frame %03x from %d clamp %011llx alpha %010llx test %05x%s", job.state.frame, job.sourceFrame,
                             static_cast<unsigned long long>(job.state.clamp), static_cast<unsigned long long>(job.state.alpha), job.state.test,
                             job.flat ? " flat" : "");
                std::fputc(10, file);
                for (const VuVertex &v : job.vertices)
                    std::fprintf(file, "p %g %g %g %x %u %u %u %u %g %g\n", v.x, v.y, v.z, v.flags, v.color[0], v.color[1], v.color[2], v.color[3],
                                 v.u, v.v);
            }
            std::fclose(file);
        }

        // Under g_vuMutex: a new frame number means the update collected so far is complete.
        void rollUpdate(uint32_t frame, bool force = false)
        {
            static const uint32_t after = [] { const char *v = std::getenv("GODHAND_ENGINE_DUMP_AFTER"); return v ? static_cast<uint32_t>(std::atoi(v)) : 600u; }();
            const bool sameStamp = frame == g_vuStamp;
            if (sameStamp && !force)
                return;
            g_vuStamp = frame;
            // Nothing since the last update was handed over: a clear already did it. But a clear in a later frame with
            // nothing drawn since is an empty picture (the black between two screens), and is handed over as that.
            if (g_vuJobs.empty() && !(force && !sameStamp && g_vuLive))
                return;
            // GODHAND_ENGINE_DUMP_AT=<seconds> (study): write the first update that many seconds after the first one instead.
            static const double dumpAt = [] { const char *v = std::getenv("GODHAND_ENGINE_DUMP_AT"); return v && *v ? std::atof(v) : -1.0; }();
            static const auto firstUpdate = std::chrono::steady_clock::now();
            const bool dumpNow = dumpAt >= 0.0 ? std::chrono::duration<double>(std::chrono::steady_clock::now() - firstUpdate).count() > dumpAt : g_vuStamp > after;
            if (g_vuExport && dumpNow)
            {
                g_vuExport = false;
                writeVuJobs();
            }
            // GODHAND_ENGINE_GS_LOG=2 (study): what one handed-over update holds and in which order, every 120th: the HUD has
            // to come after the scene it lies over.
            static const bool orderLog = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG"); return v && *v == '2'; }();
            static uint32_t handed = 0u;
            if (orderLog && ++handed % 120u < 4u)
            {
                size_t stage = 0, skinned = 0, flat = 0, effects = 0, firstFlat = g_vuJobs.size(), lastScene = 0, lastFlat = 0;
                for (size_t i = 0; i < g_vuJobs.size(); ++i)
                {
                    const VuJob &job = g_vuJobs[i];
                    if (job.kind == 'g' && job.flat)
                        ++flat, firstFlat = std::min(firstFlat, i), lastFlat = i;
                    else
                        (job.kind == 's' ? stage : job.kind == 'c' ? skinned : effects) += 1, lastScene = i;
                }
                std::fprintf(stderr, "[engine-update] stamp %u%s: %zu jobs: stage %zu, characters %zu, effects %zu, flat %zu; first flat at %zu, "
                                     "last flat at %zu, last scene job at %zu\n",
                             frame, force ? " (clear)" : "", g_vuJobs.size(), stage, skinned, effects, flat, firstFlat, lastFlat, lastScene);
            }
            if (g_vuLive)
            {
                auto finished = std::make_shared<std::vector<VuJob>>(std::move(g_vuJobs));
                std::lock_guard<std::mutex> liveLock(g_liveMutex);
                g_liveJobs = std::move(finished);
                g_liveAt = std::chrono::steady_clock::now();
            }
            g_vuJobs.clear();
            g_vuStamp = frame;
        }

        // Ready-made GS primitives from the texture tracker, in the order they were sent. A vertex with a view depth becomes
        // (x w, y w, w), so the GPU divides and textures in perspective as the GS did; a flat one is (x, y, 1), drawn without
        // depth.
        void screenBatch(engine::ScreenBatch &&batch)
        {
            if (batch.clear) // the game clears the picture: what was collected is a finished update, whatever its frame number
            {
                std::lock_guard<std::mutex> lock(g_vuMutex);
                if (!batch.vertices.empty())
                    g_clearColor = batch.vertices[0].rgba[0] | (batch.vertices[0].rgba[1] << 8) | (batch.vertices[0].rgba[2] << 16);
                rollUpdate(ps2x::asyncvif::currentStamp(), true);
                return;
            }
            // The game's fades (blended quads over the whole picture: one right after the clear or between the scene and the
            // HUD, one at the end of the frame) are drawn like any batch. Every frame starts with the clear, on the logo,
            // title and menu screens too (pass log, November 17, 2026).
            VuJob job;
            job.kind = 'g';
            job.toScreen = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
            job.texture = std::move(batch.texture);
            job.sourceFrame = batch.sourceFrame, job.sourceTex0 = batch.sourceTex0;
            job.state = batch.state;
            // Flat primitives keep the GS's depth test too: the HUD is sent with "always", shadows on the ground with
            // "greater or equal" against the scene.
            const bool flat = batch.vertices[0].w == 0.0f;
            job.flat = flat;
            job.vertices.reserve(batch.vertices.size());
            for (const engine::ScreenVertex &v : batch.vertices)
            {
                const float w = flat || v.w == 0.0f ? 1.0f : v.w;
                VuVertex out{};
                out.x = v.x * w, out.y = v.y * w, out.z = w;
                out.u = v.u, out.v = v.v;
                out.light = 1.0f;
                out.fog = static_cast<float>(v.fog);
                out.depth = static_cast<float>(v.z);
                for (int c = 0; c < 4; ++c)
                    out.color[c] = v.rgba[c];
                job.vertices.push_back(out);
            }
            job.stamp = ps2x::asyncvif::currentStamp();
            std::lock_guard<std::mutex> lock(g_vuMutex);
            // Ready-made primitives do not end an update by their frame number: the game's counter moves before it copies the
            // picture to the display frame, which split every menu frame in two (the screen, then the two copies alone).
            // The clear ends it, or a VU1 job of a later frame.
            // shortcut: a screen that never clears and has no VU1 jobs would never hand over; the cap keeps memory bounded.
            if (g_vuJobs.size() > 20000u)
                rollUpdate(job.stamp, true);
            g_vuJobs.push_back(std::move(job));
        }

        // GODHAND_ENGINE_TIMING=1: where the engine's own time goes, printed about once a second by the view.
        std::atomic<uint64_t> g_nsJobs{0}, g_nsGif{0}, g_nsDraw{0}, g_countJobs{0}, g_countDraws{0};
        std::atomic<uint64_t> g_nsFinish{0}; // the view's frames: waiting for the GPU to finish one (timing only)
        struct Stopwatch
        {
            std::atomic<uint64_t> &total;
            std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
            explicit Stopwatch(std::atomic<uint64_t> &t) : total(t) {}
            ~Stopwatch() { total += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()); }
        };

        void observeGifTimed(int path, const uint8_t *data, uint32_t sizeBytes)
        {
            const Stopwatch watch(g_nsGif);
            engine::observeGif(path, data, sizeBytes);
        }

        // The comparison system's vertex check (docs/ENGINE.md, stage 0). For every job this reader understands, the screen
        // position, color and texture coordinates it derives are compared with the vertices the original VU1 program kicks to
        // the GS for the same data. The numbers say how far the native vertex path is from the original, per kind of job.
        bool g_vertexStats = false; // GODHAND_ENGINE_VERTEX_STATS=1
        uint64_t g_jobsRetextured = 0u; // jobs whose texture the program's own packet changed (VU thread)
        struct PendingVertex
        {
            float x, y, u, v, light;
            uint32_t color[4];
            uint32_t rawAlpha;
            float fog;
            uint32_t flags; // the vertex's strip flags (bit 15: no triangle ends here, bit 0: winding)
            float z = 0.0f; // the screen depth as the to-screen matrix gives it (the GS's Z before it is cut to an integer)
        };
        struct
        {
            bool valid = false;
            char kind = 's';
            float materialAlpha = 0.0f, ambientW = 0.0f; // skinned jobs: what the alpha formula used
            uint64_t image = 0u;
            uint32_t pc = 0u;
            uint64_t serial = 0u;  // the job in g_vuJobs this belongs to (0: it was not kept)
            bool textured = false; // the texture the reader took for the job, to compare with the one set after the run
            uint32_t prim = 0u;    // the PRIM the reader took from the job's tag, to compare with the kicked one
            uint32_t context = 0u;
            uint64_t textureId = 0u;
            std::vector<PendingVertex> vertices;
        } g_pending; // VU thread
        struct VertexTotals
        {
            uint64_t jobs = 0, countDiffers = 0, vertices = 0, overHalfPixel = 0, behind = 0, textureDiffers = 0, primDiffers = 0;
            double position = 0.0, color = 0.0, lit = 0.0, alpha = 0.0, uv = 0.0, fog = 0.0, depth = 0.0;
            // Depth: how the reader's Z compares with the kicked one, and how many are at or past the ends of the GS's range.
            uint64_t depthCompared = 0, depthOver = 0, kickedZero = 0, kickedTop = 0, mineNegative = 0, mineOver = 0;
            // Triangles the data lets through (no ADC in the vertex's flags): kept or dropped by the program, by the sign of
            // the triangle's area on the screen and by the vertex's winding flag: [area > 0][winding][dropped].
            uint64_t facing[2][2][2] = {};
            uint64_t facingDiffers = 0, facingCompared = 0;
            float worst = 0.0f;
        } g_vertexTotals[2]; // stage, skinned

        // Which VU1 program is loaded (fnv1a64 of the 16 KB image, as the compiled programs are named) and where this run
        // starts or resumes: the same data means different arithmetic in another program or another loop of it.
        uint64_t g_image = 0u, g_imageGeneration = ~0ull;
        uint32_t g_runPc = 0u;
        // The character program with highlights: its alpha is also multiplied by a shine term (see readSkinned).
        constexpr uint64_t kImageHighlight = 0x390AE9C7C1A68D47ull;

        void observeVu1Batch(const uint8_t *vu, uint32_t top, uint32_t startPc, uint32_t);
        bool g_lastJobRead = false;                            // the job observeVu1Batch just looked at was read (VU thread)
        std::atomic<uint64_t> g_runsSkipped{0}, g_runsKept{0}; // VU1 runs not done / done since the last timing line

        ps2x::vu1hooks::Action beforeVu1Run(const uint8_t *vuCode, uint32_t codeSize, uint64_t generation, const uint8_t *vuData, uint32_t pc,
                                            uint32_t top, bool isStart)
        {
            if (generation != g_imageGeneration)
            {
                g_imageGeneration = generation;
                // The game uploads its few programs again about a hundred times an update: the byte-wise hash of each
                // upload was a quarter of this thread's work. An image seen before is found by comparing instead.
                static std::vector<std::pair<std::vector<uint8_t>, uint64_t>> seen; // VU thread only
                auto it = std::find_if(seen.begin(), seen.end(), [&](const auto &s) { return s.first.size() == codeSize && std::memcmp(s.first.data(), vuCode, codeSize) == 0; });
                if (it == seen.end())
                {
                    uint64_t hash = 0xCBF29CE484222325ull;
                    for (uint32_t i = 0; i < codeSize; ++i)
                        hash = (hash ^ vuCode[i]) * 0x100000001B3ull;
                    if (seen.size() >= 32u) // programs that keep changing must not pile up
                        seen.clear();
                    it = seen.emplace(seen.end(), std::vector<uint8_t>(vuCode, vuCode + codeSize), hash);
                }
                g_image = it->second;
            }
            g_runPc = pc;
            observeVu1Batch(vuData, top, isStart ? pc : ~0u, 0u);
            // Speed: a job this reader has read is drawn by the view, and the VU1 program's run of it only feeds the original
            // picture (the programs send no settings of their own and nothing reads VU1 back: measured, docs/ENGINE.md). So
            // when the view is shown alone, that run is skipped: the continues (MSCNT) of the programs known here. A start
            // still runs (it is short and sets the program up, should a job it does not read follow). Not in comparison
            // mode or with the vertex check, which need the original. GODHAND_ENGINE_SKIP_VU1=0: run everything.
            static const bool skipRuns = []
            {
                const char *v = std::getenv("GODHAND_ENGINE_SKIP_VU1");
                return g_vuLive && !g_vertexStats && !ps2_host_display::hostViewSplit() && !(v && *v == '0');
            }();
            const bool knownProgram = g_image == 0xCD8F1FC2068BD71Dull || g_image == 0x2CFD7F04D22A4C7Full || g_image == 0x4DFEF01657B65F6Aull ||
                                      g_image == kImageHighlight || g_image == 0x5DCE334B68799D95ull;
            if (skipRuns && !isStart && g_lastJobRead && knownProgram)
            {
                ++g_runsSkipped;
                return ps2x::vu1hooks::Action::Skip;
            }
            ++g_runsKept;
            return g_pending.valid ? ps2x::vu1hooks::Action::RunAndReport : ps2x::vu1hooks::Action::Run;
        }

        void checkAgainstVu1(const std::vector<std::vector<uint8_t>> &packets)
        {
            if (!g_pending.valid)
                return;
            g_pending.valid = false;
            // The program's own packets can set the texture and the drawing state (TEX0, CLAMP, ALPHA, TEST, fog color) before
            // its vertices; the GS draws the job with those. The reader took them before the run, so they are taken again now,
            // and the job is corrected if they changed.
            if (g_pending.serial != 0u)
            {
                const auto textureNow = g_pending.textured ? engine::snapshot(g_pending.context) : nullptr;
                const engine::DrawState stateNow = engine::drawState(g_pending.context, g_pending.prim);
                std::lock_guard<std::mutex> lock(g_vuMutex);
                size_t looked = 0;
                for (auto it = g_vuJobs.rbegin(); it != g_vuJobs.rend() && looked < 256u; ++it, ++looked)
                    if (it->serial == g_pending.serial)
                    {
                        if (g_pending.textured && textureNow && (!it->texture || it->texture->id != textureNow->id))
                        {
                            it->texture = textureNow;
                            ++g_jobsRetextured;
                        }
                        it->state = stateNow;
                        break;
                    }
            }
            if (!g_vertexStats)
                return;
            // The kicked vertices, in order: PACKED data, one ST, RGBAQ and XYZ2/XYZF2 per vertex.
            struct Kicked
            {
                float s = 0, t = 0, q = 1, x = 0, y = 0, fog = 255;
                uint32_t z = 0; // XYZF: 24 bits, XYZ: 32
                bool noDraw = false; // the kick's ADC bit
                uint32_t color[4] = {};
            };
            std::vector<Kicked> kicked;
            uint32_t kickedPrim = ~0u; // the first tag's PRIM, if it has one (PRE)
            for (const auto &packet : packets)
            {
                size_t pos = 0;
                while (pos + 16u <= packet.size())
                {
                    uint64_t lo, hi;
                    std::memcpy(&lo, packet.data() + pos, 8u);
                    std::memcpy(&hi, packet.data() + pos + 8u, 8u);
                    pos += 16u;
                    const uint32_t nloop = static_cast<uint32_t>(lo & 0x7FFFu), flg = static_cast<uint32_t>((lo >> 58) & 3u);
                    if (((lo >> 46) & 1u) != 0u && nloop != 0u && kickedPrim == ~0u)
                        kickedPrim = static_cast<uint32_t>((lo >> 47) & 0x7FFu);
                    uint32_t nreg = static_cast<uint32_t>((lo >> 60) & 0xFu);
                    if (nreg == 0u)
                        nreg = 16u;
                    if (flg != 0u)
                    {
                        pos += flg == 1u ? ((size_t(nloop) * nreg + 1u) & ~size_t(1)) * 8u : size_t(nloop) * 16u;
                        continue;
                    }
                    for (uint32_t loop = 0; loop < nloop; ++loop)
                    {
                        Kicked vertex;
                        bool positioned = false;
                        for (uint32_t reg = 0; reg < nreg && pos + 16u <= packet.size(); ++reg, pos += 16u)
                        {
                            const uint32_t id = static_cast<uint32_t>((hi >> (reg * 4u)) & 0xFu);
                            uint32_t w[4];
                            std::memcpy(w, packet.data() + pos, 16u);
                            if (id == 2u) // ST, with Q in the third word
                                std::memcpy(&vertex.s, &w[0], 4u), std::memcpy(&vertex.t, &w[1], 4u), std::memcpy(&vertex.q, &w[2], 4u);
                            else if (id == 1u) // RGBAQ
                                vertex.color[0] = w[0] & 0xFFu, vertex.color[1] = w[1] & 0xFFu, vertex.color[2] = w[2] & 0xFFu, vertex.color[3] = w[3] & 0xFFu;
                            else if (id == 4u || id == 5u || id == 0xCu || id == 0xDu) // XYZF2 / XYZ2 / XYZF3 / XYZ3: 12.4 fixed point
                            {
                                vertex.x = (w[0] & 0xFFFFu) / 16.0f, vertex.y = (w[1] & 0xFFFFu) / 16.0f, positioned = true;
                                vertex.z = id == 4u || id == 0xCu ? (w[2] >> 4) & 0xFFFFFFu : w[2];
                                if (id == 4u || id == 0xCu)
                                    vertex.fog = static_cast<float>((w[3] >> 4) & 0xFFu); // XYZF's F
                                vertex.noDraw = id >= 0xCu || (w[3] & 0x8000u) != 0u;
                            }
                        }
                        if (positioned)
                            kicked.push_back(vertex);
                    }
                }
            }
            VertexTotals &t = g_vertexTotals[g_pending.kind == 'c' ? 1 : 0];
            ++t.jobs;
            if (kickedPrim != ~0u && kickedPrim != g_pending.prim)
            {
                ++t.primDiffers;
                static uint32_t shown = 0u;
                if (shown++ < 12u)
                    std::fprintf(stderr, "[engine-verts] another PRIM: mine %03x, kicked %03x (%s job, image %016llx pc %x)\n", g_pending.prim, kickedPrim,
                                 g_pending.kind == 'c' ? "skinned" : "stage", static_cast<unsigned long long>(g_pending.image), g_pending.pc);
            }
            // The texture: the reader took it before the run. If the GS has another one set after the run, the program (or a
            // packet since) changed it, and the job was drawn with a texture the reader did not take.
            if (g_pending.textured)
            {
                const auto now = engine::snapshot(g_pending.context);
                if (now && now->id != g_pending.textureId)
                    ++t.textureDiffers;
            }
            if (kicked.size() != g_pending.vertices.size())
            {
                ++t.countDiffers; // the program clipped the job (or it is not the layout this reader assumes)
                // Which jobs, and whether the program sent nothing, fewer or more vertices than the tag says.
                static std::map<std::string, uint32_t> tally;
                static uint32_t differing = 0u;
                char key[160];
                std::snprintf(key, sizeof(key), "image %016llx pc %x: the program kicked %s", static_cast<unsigned long long>(g_pending.image), g_pending.pc,
                              kicked.empty() ? "nothing" : kicked.size() < g_pending.vertices.size() ? "fewer" : "more");
                ++tally[key];
                if (++differing % 15000u == 0u)
                {
                    for (const auto &[text, n] : tally)
                        std::fprintf(stderr, "[engine-verts] another vertex count: %6u  %s%c", n, text.c_str(), 10);
                    tally.clear();
                }
            }
            else
                for (size_t i = 0; i < kicked.size(); ++i)
                {
                    const PendingVertex &mine = g_pending.vertices[i];
                    const Kicked &theirs = kicked[i];
                    ++t.vertices;
                    const auto wrapped = [](float d) { return std::fabs(d - 4096.0f * std::round(d / 4096.0f)); };
                    const float error = std::max(wrapped(mine.x - theirs.x), wrapped(mine.y - theirs.y));
                    if (!(error < 4096.0f) || !(std::fabs(mine.x) < 60000.0f && std::fabs(mine.y) < 60000.0f))
                    {
                        ++t.behind; // behind the camera or off the GS's coordinate range: the program's value wraps
                        continue;
                    }
                    t.position += error;
                    t.worst = std::max(t.worst, error);
                    t.overHalfPixel += error > 0.5f ? 1u : 0u;
                    for (int c = 0; c < 3; ++c)
                    {
                        t.color += std::fabs(static_cast<float>(mine.color[c]) - static_cast<float>(theirs.color[c])) / 3.0;
                        t.lit += std::fabs(std::min(255.0f, mine.color[c] * mine.light) - static_cast<float>(theirs.color[c])) / 3.0;
                    }
                    t.alpha += std::fabs(static_cast<float>(mine.color[3]) - static_cast<float>(theirs.color[3]));
                    t.fog += std::fabs(mine.fog - theirs.fog);
                    t.kickedZero += theirs.z == 0u ? 1u : 0u, t.kickedTop += theirs.z >= 0xFFFFFFu ? 1u : 0u;
                    t.mineNegative += mine.z < 0.0f ? 1u : 0u, t.mineOver += mine.z >= 16777216.0f ? 1u : 0u;
                    if (mine.z >= 0.0f && mine.z < 16777216.0f)
                    {
                        const double dz = std::fabs(static_cast<double>(mine.z) - static_cast<double>(theirs.z));
                        ++t.depthCompared, t.depth += dz, t.depthOver += dz > 256.0 ? 1u : 0u;
                    }
                    static uint32_t depthShown = 0u;
                    if ((mine.z < 0.0f || mine.z >= 16777216.0f || std::fabs(static_cast<double>(mine.z) - theirs.z) > 256.0) && depthShown < 24u && ++depthShown)
                        std::fprintf(stderr, "[engine-verts] depth: %s job, mine %.1f, kicked %u (image %016llx pc %x)%c", g_pending.kind == 'c' ? "skinned" : "stage",
                                     mine.z, theirs.z, static_cast<unsigned long long>(g_pending.image), g_pending.pc, 10);
                    if (theirs.q != 0.0f)
                        t.uv += std::max(std::fabs(mine.u - theirs.s / theirs.q), std::fabs(mine.v - theirs.t / theirs.q));
                }
            // GODHAND_ENGINE_VERTEX_STATS=2: also the first jobs that are off by more than 2 pixels or 0.05 in texture
            // coordinates, with their worst vertex, to find what the reader gets wrong.
            static const bool detail = [] { const char *v = std::getenv("GODHAND_ENGINE_VERTEX_STATS"); return v && *v == '2'; }();
            static uint32_t detailed = 0u;
            if (detail && detailed < 60u && kicked.size() == g_pending.vertices.size())
            {
                size_t worstAt = 0;
                float worstPosition = 0.0f, worstUv = 0.0f, worstAlpha = 0.0f, worstFog = 0.0f;
                for (size_t i = 0; i < kicked.size(); ++i)
                {
                    const PendingVertex &mine = g_pending.vertices[i];
                    const Kicked &theirs = kicked[i];
                    const auto wrapped = [](float d) { return std::fabs(d - 4096.0f * std::round(d / 4096.0f)); };
                    const float position = std::max(wrapped(mine.x - theirs.x), wrapped(mine.y - theirs.y));
                    const float uv = theirs.q != 0.0f ? std::max(std::fabs(mine.u - theirs.s / theirs.q), std::fabs(mine.v - theirs.t / theirs.q)) : 0.0f;
                    const float alpha = std::fabs(static_cast<float>(mine.color[3]) - static_cast<float>(theirs.color[3]));
                    if (!(std::fabs(mine.x) < 60000.0f && std::fabs(mine.y) < 60000.0f))
                        continue; // off the GS's coordinate range (w near 0): the program's value saturates
                    const float fog = std::fabs(mine.fog - theirs.fog);
                    if (position > worstPosition || uv > worstUv || alpha > worstAlpha || fog > worstFog)
                        worstAt = i;
                    worstFog = std::max(worstFog, fog);
                    worstPosition = std::max(worstPosition, position);
                    worstUv = std::max(worstUv, uv);
                    worstAlpha = std::max(worstAlpha, alpha);
                }
                if (worstPosition > 2.0f || worstUv > 0.05f || worstAlpha > 2.0f || worstFog > 2.0f)
                {
                    ++detailed;
                    const PendingVertex &mine = g_pending.vertices[worstAt];
                    const Kicked &theirs = kicked[worstAt];
                    std::fprintf(stderr,
                                 "[engine-verts] %s job of %zu, vertex %zu: position mine (%.2f, %.2f) theirs (%.2f, %.2f); texture mine "
                                 "(%.4f, %.4f) theirs (%.4f, %.4f) q %.6g; color mine %u %u %u %u theirs %u %u %u %u; fog mine %.0f theirs %.0f; image %016llx pc %x; material alpha %.3f, ambient w %.3f, raw alpha %u\n",
                                 g_pending.kind == 'c' ? "skinned" : "stage", kicked.size(), worstAt, mine.x, mine.y, theirs.x, theirs.y, mine.u, mine.v,
                                 theirs.q != 0.0f ? theirs.s / theirs.q : 0.0f, theirs.q != 0.0f ? theirs.t / theirs.q : 0.0f, theirs.q, mine.color[0],
                                 mine.color[1], mine.color[2], mine.color[3], theirs.color[0], theirs.color[1], theirs.color[2], theirs.color[3],
                                 mine.fog, theirs.fog, static_cast<unsigned long long>(g_pending.image), g_pending.pc, g_pending.materialAlpha,
                                 g_pending.ambientW, mine.rawAlpha);
                }
            }
            if (kicked.size() == g_pending.vertices.size())
                for (size_t i = 2; i < kicked.size(); ++i)
                {
                    if (g_pending.vertices[i].flags & 0x8000u)
                        continue;
                    const Kicked &a = kicked[i - 2], &b = kicked[i - 1], &c = kicked[i];
                    const float area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
                    if (!(std::fabs(area) < 1.0e9f) || area == 0.0f)
                        continue;
                    ++t.facing[area > 0.0f ? 1 : 0][g_pending.vertices[i].flags & 1u][c.noDraw ? 1 : 0];
                    ++t.facingCompared;
                    if (((g_pending.vertices[i].flags & 0x4000u) != 0u) != c.noDraw)
                        ++t.facingDiffers;
                }
            static uint64_t checked = 0u;
            if (++checked % 100000u == 0u)
                std::fprintf(stderr, "[engine-verts] settings sent in the programs' own packets so far: %llu; jobs given another texture after their run: %llu%c",
                             static_cast<unsigned long long>(engine::path1Settings()), static_cast<unsigned long long>(g_jobsRetextured), 10);
            if (checked % 100000u == 0u)
                for (int k = 0; k < 2; ++k)
                {
                    VertexTotals &s = g_vertexTotals[k];
                    const double n = static_cast<double>(std::max<uint64_t>(1u, s.vertices - s.behind));
                    std::fprintf(stderr,
                                 "[engine-verts] %s: %llu jobs, %llu with another vertex count, %llu with another texture after the run, %llu with another PRIM; %llu vertices: position error mean %.3f px, "
                                 "worst %.2f px, over half a pixel %.2f%%; color error %.1f as read, %.1f as drawn, alpha %.1f (of 255); "
                                 "fog error %.2f (of 255); texture coordinate error %.5f\n",
                                 k ? "skinned" : "stage", static_cast<unsigned long long>(s.jobs), static_cast<unsigned long long>(s.countDiffers),
                                 static_cast<unsigned long long>(s.textureDiffers), static_cast<unsigned long long>(s.primDiffers),
                                 static_cast<unsigned long long>(s.vertices), s.position / n, s.worst, 100.0 * static_cast<double>(s.overHalfPixel) / n,
                                 s.color / n, s.lit / n, s.alpha / n, s.fog / n, s.uv / n);
                    std::fprintf(stderr, "[engine-verts] %s triangles kept/dropped by the program: area<0 winding0 %llu/%llu, area<0 winding1 %llu/%llu, "
                                         "area>0 winding0 %llu/%llu, area>0 winding1 %llu/%llu; the reader decides otherwise for %llu of %llu%c",
                                 k ? "skinned" : "stage", static_cast<unsigned long long>(s.facing[0][0][0]), static_cast<unsigned long long>(s.facing[0][0][1]),
                                 static_cast<unsigned long long>(s.facing[0][1][0]), static_cast<unsigned long long>(s.facing[0][1][1]),
                                 static_cast<unsigned long long>(s.facing[1][0][0]), static_cast<unsigned long long>(s.facing[1][0][1]),
                                 static_cast<unsigned long long>(s.facing[1][1][0]), static_cast<unsigned long long>(s.facing[1][1][1]),
                                 static_cast<unsigned long long>(s.facingDiffers), static_cast<unsigned long long>(s.facingCompared), 10);
                    std::fprintf(stderr, "[engine-verts] %s depth: error mean %.2f over %llu, more than 256 off %llu; kicked at 0: %llu, kicked at the top: %llu; "
                                         "mine below 0: %llu, mine past 24 bits: %llu%c",
                                 k ? "skinned" : "stage", s.depth / static_cast<double>(std::max<uint64_t>(1u, s.depthCompared)),
                                 static_cast<unsigned long long>(s.depthCompared), static_cast<unsigned long long>(s.depthOver),
                                 static_cast<unsigned long long>(s.kickedZero), static_cast<unsigned long long>(s.kickedTop),
                                 static_cast<unsigned long long>(s.mineNegative), static_cast<unsigned long long>(s.mineOver), 10);
                    s = VertexTotals{};
                }
        }

        void observeVu1Batch(const uint8_t *vu, uint32_t top, uint32_t startPc, uint32_t)
        {
            g_pending.valid = false;
            const Stopwatch watch(g_nsJobs);
            ++g_countJobs;
            // The update this job belongs to: the game's frame number when its VIF data was queued, not the number now (the VU
            // thread runs behind the game thread).
            const uint32_t frame = ps2x::asyncvif::currentStamp();

            const auto qword = [&](uint32_t address) { return vu + ((address & 0x3FFu) * 16u); };
            const auto words = [&](uint32_t address, uint32_t *out) { std::memcpy(out, qword(address), 16u); };
            const auto floats = [&](uint32_t address, float *out) { std::memcpy(out, qword(address), 16u); };
            // The header at TOP is the job's GIF tag: NLOOP (its low 15 bits) is the vertex count.
            uint32_t header[4];
            words(top, header);
            const uint32_t count = std::min<uint32_t>(header[0] & 0x7FFFu, 128u);
            VuJob job;
            job.stamp = frame;
            job.vertices.reserve(count);
            // PRIM is in the tag (PRE): TME = textured, ABE = blended, CTXT = which TEX0.
            const uint32_t prim = (header[1] >> 15) & 0x7FFu;
            if (prim & 0x10u)
                job.texture = engine::snapshot((prim >> 9) & 1u);
            job.state = engine::drawState((prim >> 9) & 1u, prim);
            const auto readSkinned = [&]
            {
                // A skinned batch (MSCNT): six qwords per vertex from TOP+2: position, color, texture coordinates, bone slots, bone
                // weights (each byte a word here), normal. The 32 bone matrices are at VU address 0 (world), the world-to-screen
                // matrix at 0xC0.
                job.kind = 'c';
                std::memcpy(job.toScreen.data(), qword(0xC0u), 64u);
                std::memcpy(job.clip.data(), qword(0xC4u), 64u);
                job.hasClip = true;
                // 48 of them fit below the to-screen matrix; a model with more than 32 bones had its vertices collapse to one
                // point (found by the vertex check).
                Matrix skin[48];
                for (uint32_t m = 0; m < 48u; ++m)
                    std::memcpy(skin[m].data(), qword(m * 4u), 64u);
                // The program's lighting data, as it loads it (image 2cfd, 0x2E0-0x4E0): three light directions as the columns of
                // a matrix at VU address 200-202, the material color at 203, the three lights' colors at 204-206, the ambient
                // color at 207 (its w scales alpha), and the texture offset at 211.
                float lightDirection[3][4], lightColor[3][4], material[4], ambient[4], textureOffset[4];
                for (uint32_t i = 0; i < 3u; ++i)
                {
                    floats(200u + i, lightDirection[i]);
                    floats(204u + i, lightColor[i]);
                }
                floats(203u, material);
                floats(207u, ambient);
                floats(211u, textureOffset);
                job.materialAlpha = material[3], job.ambientW = ambient[3];
                // Image 390a (0x2B8-0x3F8 and its loop): the turned normal dotted with the direction at VU address 208, kept
                // within 0..1 and squared several times, multiplies alpha: how strongly the highlight pass shows at this vertex.
                float shineDirection[4];
                floats(208u, shineDirection);
                const bool highlight = g_image == kImageHighlight;
                uint32_t sharpenWords[4];
                words(210u, sharpenWords);
                const uint32_t sharpen = std::min<uint32_t>(40u, std::max<uint32_t>(1u, sharpenWords[0] & 0xFFFFu)); // past 40 a value below 1 is 0
                // GPU skinning (GODHAND_ENGINE_GPU_SKIN=0: off): the job keeps the vertices as they are, with the bone matrices and
                // the lighting data next to them, and the view's vertex shader does the arithmetic below. The matrices stay
                // apart from the vertices, which drawing between two updates needs, and the work leaves the VU thread. The
                // arithmetic here is still done for the vertex check, or when the GPU path is off.
                static const bool gpuSkin = [] { const char *v = std::getenv("GODHAND_ENGINE_GPU_SKIN"); return !(v && *v == '0'); }();
                const bool onCpu = !gpuSkin || g_vertexStats;
                std::shared_ptr<SkinData> skinData;
                if (gpuSkin)
                {
                    skinData = std::make_shared<SkinData>();
                    static std::shared_ptr<const std::array<float, 48 * 16>> lastBones; // VU thread only
                    if (!lastBones || std::memcmp(lastBones->data(), qword(0u), sizeof(float) * 48u * 16u) != 0)
                    {
                        auto fresh = std::make_shared<std::array<float, 48 * 16>>();
                        std::memcpy(fresh->data(), qword(0u), sizeof(float) * 48u * 16u);
                        lastBones = std::move(fresh);
                    }
                    skinData->bones = lastBones;
                    std::memcpy(skinData->lightDirection, lightDirection, sizeof(lightDirection));
                    std::memcpy(skinData->lightColor, lightColor, sizeof(lightColor));
                    std::memcpy(skinData->material, material, sizeof(material));
                    std::memcpy(skinData->ambient, ambient, sizeof(ambient));
                    std::memcpy(skinData->shine, shineDirection, sizeof(float) * 3u);
                    skinData->shine[3] = highlight ? static_cast<float>(sharpen) : 0.0f;
                    skinData->fog = std::floor(std::min(255.0f, std::max(0.0f, lightDirection[1][3])));
                    skinData->vertices.reserve(count);
                }
                for (uint32_t v = 0; v < count; ++v)
                {
                    const uint32_t at = top + 2u + v * 6u;
                    float p[4];
                    floats(at, p);
                    VuVertex vertex{};
                    std::memcpy(&vertex.flags, &p[3], 4u);
                    words(at + 1u, vertex.color);
                    uint32_t st[4], slots[4], weights[4];
                    words(at + 2u, st);
                    words(at + 3u, slots);
                    words(at + 4u, weights);
                    // Only the strip flags in w, byte colors with alpha, weights adding up to 100: otherwise this is not the
                    // skinned layout (some batches use another one, not decoded yet), and the job is left out.
                    if ((vertex.flags & ~0x8001u) != 0u || weights[0] + weights[1] + weights[2] + weights[3] != 100u ||
                        (vertex.color[0] | vertex.color[1] | vertex.color[2] | vertex.color[3]) > 0xFFu || vertex.color[3] == 0u)
                        return false;
                    uint32_t normal[4];
                    words(at + 5u, normal);
                    vertex.light = 1.0f; // the color below is the lit one
                    vertex.u = static_cast<int32_t>(st[0]) / 4096.0f + textureOffset[0];
                    vertex.v = static_cast<int32_t>(st[1]) / 4096.0f + textureOffset[1];
                    if (skinData)
                    {
                        SkinVertex raw{};
                        raw.position[0] = p[0], raw.position[1] = p[1], raw.position[2] = p[2];
                        raw.uv[0] = vertex.u, raw.uv[1] = vertex.v;
                        for (int k = 0; k < 4; ++k)
                        {
                            const uint32_t matrix = slots[(k + 1) & 3] / 4u;
                            raw.color[k] = static_cast<uint8_t>(vertex.color[k]);
                            raw.bone[k] = static_cast<uint8_t>(matrix < 48u ? matrix : 255u);
                            raw.weight[k] = static_cast<uint8_t>(weights[k]);
                        }
                        for (int k = 0; k < 3; ++k)
                            raw.normal[k] = static_cast<int8_t>(std::clamp(static_cast<int32_t>(normal[k]), -127, 127));
                        raw.flags = static_cast<uint8_t>((vertex.flags & 1u) | ((vertex.flags & 0x8000u) != 0u ? 0x80u : 0u));
                        skinData->vertices.push_back(raw);
                    }
                    if (!onCpu)
                        continue;
                    // Bone k's slot is word k+1 (a qword offset into the matrices) and its weight word k. The normal (bytes
                    // over 127) turns with the same blend of the bones, without their translation.
                    const float n[3] = {static_cast<int32_t>(normal[0]) / 127.0f, static_cast<int32_t>(normal[1]) / 127.0f,
                                        static_cast<int32_t>(normal[2]) / 127.0f};
                    float out[3] = {}, turned[3] = {};
                    for (int k = 0; k < 4; ++k)
                    {
                        const uint32_t matrix = slots[(k + 1) & 3] / 4u;
                        if (!weights[k] || matrix >= 48u)
                            continue;
                        const auto q = transformBy(skin[matrix], {p[0], p[1], p[2], 1.0f});
                        const auto r = transformBy(skin[matrix], {n[0], n[1], n[2], 0.0f});
                        for (int c = 0; c < 3; ++c)
                        {
                            out[c] += q[c] * (weights[k] / 100.0f);
                            turned[c] += r[c] * (weights[k] / 100.0f);
                        }
                    }
                    vertex.x = out[0], vertex.y = out[1], vertex.z = out[2];
                    // The program's lighting: each light's strength is its direction dotted with the normal, not below zero;
                    // the lights' colors times those strengths, plus the ambient color, multiply the vertex color times the
                    // material color; the result is capped at 255 and cut to an integer. Alpha takes the ambient's w instead.
                    float strength[3];
                    for (int light = 0; light < 3; ++light)
                        strength[light] = std::max(0.0f, lightDirection[0][light] * turned[0] + lightDirection[1][light] * turned[1] +
                                                             lightDirection[2][light] * turned[2]);
                    vertex.rawAlpha = vertex.color[3];
                    // Fog: one amount for the whole batch, the w of VU address 201 (the program loads it into vf22 at 0x208).
                    vertex.fog = std::floor(std::min(255.0f, std::max(0.0f, lightDirection[1][3])));
                    float shine = 1.0f;
                    if (highlight)
                    {
                        shine = std::min(1.0f, std::max(0.0f, turned[0] * shineDirection[0] + turned[1] * shineDirection[1] + turned[2] * shineDirection[2]));
                        // Squared as many times as the first word of VU address 210 says (the loop at 0x3A8: at least once).
                        for (uint32_t i = 0; i < sharpen; ++i)
                            shine *= shine;
                    }
                    for (int c = 0; c < 4; ++c)
                    {
                        const float lit = c == 3 ? ambient[3] * shine
                                                 : lightColor[0][c] * strength[0] + lightColor[1][c] * strength[1] + lightColor[2][c] * strength[2] +
                                                       ambient[c];
                        vertex.color[c] = static_cast<uint32_t>(std::min(255.0f, std::max(0.0f, static_cast<float>(vertex.color[c]) * material[c] * lit)));
                    }
                    job.vertices.push_back(vertex);
                }
                job.skin = std::move(skinData);
                return true;
            };
            const auto readStage = [&]
            {
                // A piece of a stage mesh (an MSCNT after the mesh's MSCAL at 0 or 0x2000):
                // three qwords per vertex from TOP+2: integer position (the program multiplies it by 0.01), color, texture
                // coordinates (z, w in 4.12 fixed point). The local-to-screen matrix is at VU address 0.
                std::memcpy(job.toScreen.data(), qword(0u), 64u);
                std::memcpy(job.clip.data(), qword(4u), 64u);
                job.hasClip = true;
                // GODHAND_ENGINE_JOB_STATS=1 (study): what the MSCAL jobs look like, per program address.
                static const bool jobStats = [] { const char *v = std::getenv("GODHAND_ENGINE_JOB_STATS"); return v && *v == '1'; }();
                static std::map<std::string, uint32_t> tally;
                static uint32_t tallied = 0u;
                const auto note = [&](const char *what, uint32_t value)
                {
                    if (!jobStats)
                        return;
                    char key[96];
                    std::snprintf(key, sizeof(key), "pc %x n %u %s %x", startPc, header[0] & 0x7FFFu, what, value);
                    ++tally[key];
                };
                if (jobStats && ++tallied % 20000u == 0u)
                {
                    for (const auto &[key, n] : tally)
                        if (n >= 20u)
                            std::fprintf(stderr, "[engine-jobs] %6u  %s\n", n, key.c_str());
                    tally.clear();
                }
                float textureOffset[4], colorFactor[4], fogBase[4], fogSlope[4];
                floats(14u, textureOffset);
                floats(15u, colorFactor);
                floats(8u, fogBase);
                floats(9u, fogSlope);
                for (uint32_t v = 0; v < count; ++v)
                {
                    const uint32_t at = top + 2u + v * 3u;
                    uint32_t position[4], st[4];
                    words(at, position);
                    words(at + 2u, st);
                    VuVertex vertex{};
                    vertex.x = static_cast<int32_t>(position[0]) * 0.01f;
                    vertex.y = static_cast<int32_t>(position[1]) * 0.01f;
                    vertex.z = static_cast<int32_t>(position[2]) * 0.01f;
                    vertex.flags = position[3];
                    vertex.light = 1.0f;
                    words(at + 1u, vertex.color);
                    // A stage vertex has only the strip flags in w and byte colors; anything else is a setup run's memory.
                    // Positions are sign-extended 16-bit integers: a skinned batch's floats, left in memory under a setup run,
                    // are far outside that.
                    // shortcut: told apart by the data, since the observer does not know which VU1 program is loaded; pass
                    // the program's identity to the observer if a case slips through.
                    const auto fits = [](uint32_t value) { return static_cast<int32_t>(value) >= -32768 && static_cast<int32_t>(value) <= 32767; };
                    if ((vertex.flags & 0x7FFEu) != 0u || (vertex.color[0] | vertex.color[1] | vertex.color[2] | vertex.color[3]) > 0xFFu ||
                        !fits(position[0]) || !fits(position[1]) || !fits(position[2]))
                    {
                        note((vertex.flags & 0x7FFEu) != 0u ? "rejected at vertex, flags" : !fits(position[0]) || !fits(position[1]) || !fits(position[2]) ? "rejected at vertex, position" : "rejected at vertex, color", (vertex.flags & 0x7FFEu) != 0u ? vertex.flags : v);
                        return false;
                    }
                    // The program adds the mesh's texture offset (VU address 14) and multiplies the color by the mesh's color
                    // factor (VU address 15), capped at 255 and cut to an integer, as its MUL, MINI and FTOI0 do.
                    vertex.u = static_cast<int32_t>(st[2]) / 4096.0f + textureOffset[0];
                    vertex.v = static_cast<int32_t>(st[3]) / 4096.0f + textureOffset[1];
                    for (int c = 0; c < 4; ++c)
                        vertex.color[c] = static_cast<uint32_t>(std::min(255.0f, std::max(0.0f, static_cast<float>(vertex.color[c]) * colorFactor[c])));
                    // The program's fog amount: the w of VU address 8 plus the w of address 9 times the vertex's depth (the w of
                    // its screen position), kept within 0..255 and cut to an integer.
                    {
                        const float depth = job.toScreen[3] * vertex.x + job.toScreen[7] * vertex.y + job.toScreen[11] * vertex.z + job.toScreen[15];
                        vertex.fog = std::floor(std::min(255.0f, std::max(0.0f, fogBase[3] + fogSlope[3] * depth)));
                    }
                    job.vertices.push_back(vertex);
                }
                note("accepted, prim", (header[1] >> 15) & 0x7FFu);
                return true;
            };
            // A continuation (MSCNT) is a skinned batch or a piece of a stage mesh: the data tells which.
            // A start (MSCAL) draws nothing in the programs read here: the stage program loads its constants from 0 and ends at 0xB8;
            // the vertices are processed from 0xC8, which the next MSCNT reaches. At a start, TOP still holds a piece from two
            // jobs ago, and reading it drew that old piece again with the new mesh's matrix and texture: pieces of the stage
            // floating where the original shows none (found on November 17, 2026: the program kicked nothing for every one).
            bool known = startPc == ~0u && readSkinned();
            if (!known && startPc == ~0u)
            {
                job.vertices.clear();
                job.kind = 's';
                known = readStage();
            }
            // A character program's start (MSCAL at 0) is a setup run: the tag at TOP may already name the first batch (26
            // vertices in Stage 2), but the program does not process it until the MSCNT that follows (tried on November 16,
            // 2026: read as a batch here, its vertex count never matched the program's output and the model broke).
            // What the engine does not read itself is drawn from the VU1 program's own output (path 1) until the next job.
            engine::wantPath1(!known);
            g_lastJobRead = known;
            // GODHAND_ENGINE_GS_LOG=2 (study): the jobs this reader does not understand, by program, address and vertex count
            // in the tag, and the ones it does, by program and address: what is still drawn from the programs' own output.
            static const bool jobLog = [] { const char *v = std::getenv("GODHAND_ENGINE_GS_LOG"); return v && *v == '2'; }();
            if (jobLog)
            {
                static std::map<std::string, uint32_t> tally;
                static uint32_t seen = 0u;
                char key[192];
                std::snprintf(key, sizeof(key), "%s image %016llx %s %x, %u in the tag, prim %03x alpha %010llx test %05x fog %06x", known ? (job.kind == 'c' ? "read as character" : "read as stage") : "NOT READ",
                              static_cast<unsigned long long>(g_image), startPc != ~0u ? "start" : "resume", g_runPc, known ? 0u : header[0] & 0x7FFFu,
                              prim, static_cast<unsigned long long>(job.state.alpha), job.state.test, job.state.fogColor);
                ++tally[key];
                if (++seen % 150000u == 0u)
                {
                    for (const auto &[text, n] : tally)
                        if (n >= 40u)
                            std::fprintf(stderr, "[engine-jobs] %7u  %s%c", n, text.c_str(), 10);
                    tally.clear();
                }
            }
            if (!known)
                return;
            // Vertex check (GODHAND_ENGINE_VERTEX_STATS=1): what this reader makes of the job, kept until the VU1 program has
            // run on the same data, then compared with what the program kicked (checkAgainstVu1).
            // The programs drop the triangles that face away (measured against their output on November 16, 2026: about half
            // of all triangles): a triangle is kept when the sign of its area on the screen matches the winding flag of its
            // last vertex (bit 0), area above zero with the flag set. Thin two-sided things (Gene's coat tails: an outer and
            // an inner surface in the same place) depend on it. The view leaves that to the GPU's face culling (it holds
            // for a frame drawn between two updates too); here it is only worked out for the vertex check, in bit 14 of
            // the flags.
            if (g_vertexStats && job.vertices.size() >= 3u)
            {
                std::vector<std::array<float, 3>> onScreen(job.vertices.size());
                for (size_t i = 0; i < job.vertices.size(); ++i)
                {
                    const VuVertex &v = job.vertices[i];
                    const auto s = transformBy(job.toScreen, {v.x, v.y, v.z, 1.0f});
                    onScreen[i] = {s[3] > 0.001f ? s[0] / s[3] : 0.0f, s[3] > 0.001f ? s[1] / s[3] : 0.0f, s[3]};
                }
                for (size_t i = 2; i < job.vertices.size(); ++i)
                {
                    VuVertex &v = job.vertices[i];
                    const auto &a = onScreen[i - 2], &b = onScreen[i - 1], &c = onScreen[i];
                    if ((v.flags & 0x8000u) != 0u || a[2] <= 0.001f || b[2] <= 0.001f || c[2] <= 0.001f)
                        continue;
                    const float area = (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]);
                    if (area != 0.0f && (area > 0.0f) != ((v.flags & 1u) != 0u))
                        v.flags |= 0x4000u;
                }
            }
            static uint64_t serial = 0u;
            job.serial = ++serial;
            job.image = g_image;
            const size_t jobSize = job.skin ? job.skin->vertices.size() : job.vertices.size();
            g_pending.serial = jobSize >= 3u ? job.serial : 0u;
            g_pending.textured = job.texture != nullptr;
            g_pending.prim = prim;
            g_pending.context = (prim >> 9) & 1u;
            g_pending.textureId = job.texture ? job.texture->id : 0u;
            g_pending.valid = g_pending.serial != 0u;
            if (g_vertexStats)
            {
                g_pending.kind = job.kind;
                g_pending.materialAlpha = job.materialAlpha, g_pending.ambientW = job.ambientW;
                g_pending.image = g_image, g_pending.pc = g_runPc;
                g_pending.vertices.clear();
                for (const VuVertex &vertex : job.vertices)
                {
                    const auto s = transformBy(job.toScreen, {vertex.x, vertex.y, vertex.z, 1.0f});
                    const float inv = s[3] != 0.0f ? 1.0f / s[3] : 0.0f;
                    g_pending.vertices.push_back({s[0] * inv, s[1] * inv, vertex.u, vertex.v, vertex.light,
                                                  {vertex.color[0], vertex.color[1], vertex.color[2], vertex.color[3]}, vertex.rawAlpha, vertex.fog, vertex.flags, s[2] * inv});
                }
                g_pending.valid = !g_pending.vertices.empty();
            }
            else
                g_pending.vertices.clear();
            std::lock_guard<std::mutex> lock(g_vuMutex);
            rollUpdate(frame);
            if (jobSize >= 3u)
                g_vuJobs.push_back(std::move(job));

        }

        // GODHAND_ENGINE_VIEW=1: the window shows the engine's own drawing of the last finished update instead of the game's
        // picture: every job through its own to-screen matrix, on the GPU with depth testing and clipping. No textures yet:
        // vertex colors only.
        // The GS shades in this order: texture times vertex color (0x80 = 1.0, capped), then fog, then blending. Its color and
        // fog run straight across the screen (no perspective), only the texture coordinates are perspective-correct.
        const char *const kVertexShader =
            "#version 330\n"
            "in vec3 vertexPosition; in vec2 vertexTexCoord; in vec4 vertexColor; uniform mat4 mvp; uniform mat4 clipMatrix; uniform int depthFrom; uniform float depthMax;"
            // Skinned batches (skinned != 0) come from the view's own vertex buffer with these three more per vertex, and are
            // skinned and lit here exactly as readSkinned does it on the CPU (same order of operations, results cut off).
            "layout(location = 9) in vec4 skinBones; layout(location = 10) in vec4 skinWeights; layout(location = 11) in vec3 skinNormal;"
            "uniform int skinned; uniform vec4 bones[192]; uniform vec4 lightDirections[3]; uniform vec4 lightColors[3]; uniform vec4 materialColor;"
            "uniform vec4 ambientColor; uniform vec4 shine; uniform float batchFog;"
            // All other jobs come from the plain vertex buffer: the fog amount (1 = none, 0 = all fog color) and the kicked Z, and
            // where the vertex was in the update before (position, kicked Z). `part` is how far this frame is from that
            // update (0) to the one drawn (1).
            "layout(location = 12) in vec4 oldPlace; layout(location = 13) in vec2 fogDepth; uniform float part;"
            "centroid out vec2 fragTexCoord; noperspective out vec4 fragColor; noperspective out float fragFog; out vec4 fragClip;"
            // Shadows (final steps, item 7): shadowMatrix takes a point from the camera's clip space (the same for every job)
            // back into the world and on into the light's. shadowPass = 1: the scene's depth as the light sees it.
            "out vec4 fragShadow; uniform mat4 shadowMatrix; uniform int shadowPass;"
            "void main() { vec3 position = oldPlace.xyz + (vertexPosition - oldPlace.xyz) * part; vec4 color = vertexColor; float fog = fogDepth.x;"
            " if (skinned != 0) { vec3 world = vec3(0.0); vec3 turned = vec3(0.0); vec3 normal = skinNormal / 127.0;"
            " for (int k = 0; k < 4; ++k) { int m = int(skinBones[k]); if (skinWeights[k] > 0.0 && m < 48) {"
            " mat4 bone = mat4(bones[m * 4], bones[m * 4 + 1], bones[m * 4 + 2], bones[m * 4 + 3]); float w = skinWeights[k] / 100.0;"
            " world += (bone * vec4(vertexPosition, 1.0)).xyz * w; turned += (bone * vec4(normal, 0.0)).xyz * w; } }"
            " vec3 strength = max(vec3(0.0), lightDirections[0].xyz * turned.x + lightDirections[1].xyz * turned.y + lightDirections[2].xyz * turned.z);"
            " vec3 lit = lightColors[0].rgb * strength.x + lightColors[1].rgb * strength.y + lightColors[2].rgb * strength.z + ambientColor.rgb;"
            " float gloss = 1.0; if (shine.w > 0.5) { gloss = clamp(dot(turned, shine.xyz), 0.0, 1.0); for (int i = 0; i < int(shine.w); ++i) gloss *= gloss; }"
            " vec4 raw = floor(vertexColor * 255.0 + 0.5);"
            " color = vec4(floor(clamp(raw.rgb * materialColor.rgb * lit, 0.0, 255.0)), floor(clamp(raw.a * materialColor.a * (ambientColor.a * gloss), 0.0, 255.0))) / 255.0;"
            " position = world; fog = batchFog; }"
            " fragTexCoord = vertexTexCoord; fragColor = color; fragFog = fog; fragClip = clipMatrix * vec4(position, 1.0);"
            // Depth is the GS's own Z: the to-screen matrix's third row over the fourth (VU1 jobs, depthFrom 0) or the kicked
            // value (ready-made primitives, depthFrom 1), cut to an integer and to 24 bits as the programs' FTOI4 and XYZF2 do,
            // then capped at what the depth buffer's format holds (depthMax).
            // A Z below zero wraps to the top of the range, which is nearest: backdrop meshes past the far
            // end of the range are drawn over what is behind them and hide what comes after (measured on November 17, 2026).
            // The GS runs Z straight across the screen, which is what the GPU does with z / w. A vertex at or behind the camera
            // keeps its unwrapped value, and the plane at w = 0.1 cuts there.
            " vec4 p = mvp * vec4(position, 1.0); fragShadow = shadowMatrix * p;"
            " if (p.w > 0.1) { float z = depthFrom == 1 ? oldPlace.w + (fogDepth.y - oldPlace.w) * part : floor(p.z / p.w); z -= 16777216.0 * floor(z / 16777216.0); z = min(z, depthMax);"
            " p.z = (z / 8388607.5 - 1.0) * p.w; } else p.z = p.z / 8388607.5 - p.w;"
            " gl_ClipDistance[0] = p.w - 0.1; gl_Position = p; if (shadowPass != 0) { gl_ClipDistance[0] = 1.0; gl_Position = fragShadow; } }";
        const char *const kModulateShader =
            "#version 330\n"
            "#extension GL_ARB_sample_shading : enable\n" // gl_SampleMask, for the alpha test under MSAA
            // centroid: with MSAA a pixel half inside a sprite is sampled inside it, not past its edge in the texture page.
            "centroid in vec2 fragTexCoord; noperspective in vec4 fragColor; noperspective in float fragFog; in vec4 fragClip; uniform sampler2D texture0;"
            // Shadows: shadowPass = 1 writes depth only (cut-outs cut by their alpha test); otherwise a job that takes shadows
            // (shadowReceive: the stage and the characters) is darkened by shadowStrength where the light's depth is nearer.
            "in vec4 fragShadow; uniform sampler2DShadow shadowMap; uniform int shadowPass; uniform int shadowReceive; uniform float shadowStrength; uniform float shadowTexel;"
            // shadowDebug (GODHAND_ENGINE_SHADOW_STUDY=2): red outside the light's view, green lit, blue in shadow.
            "uniform int shadowDebug;"
            // coverage = MSAA samples a pixel (0 = off). The alpha test then cuts an edge by samples, not by whole pixels.
            "uniform int coverage;"
            "uniform vec3 fogColor; uniform int useClip; uniform int fogOn;"
            // CLAMP: per axis 0 = repeat, 1 = clamp to the texture, 2 = clamp to a region (lo..hi in texels), 3 = repeat a
            // region (texel AND lo, OR hi). wrapModes = (WMS, WMT); wrapRegion = (MINU, MAXU, MINV, MAXV); textureSize in texels.
            "uniform ivec2 wrapModes; uniform vec4 wrapRegion; uniform vec2 textureSize;"
            // The alpha test: alphaTest = (ATE, ATST, AFAIL), alphaRef = AREF. The tested alpha is the GS's own: texture times
            // vertex alpha over 128, capped at 255. A pixel that fails is dropped when AFAIL keeps the old color (0 KEEP, 2
            // ZB_ONLY); with 1 (FB_ONLY) and 3 (RGB_ONLY) its color is still written.
            "uniform ivec3 alphaTest; uniform float alphaRef; uniform ivec2 textureFunction; uniform int alphaPart;"
            // The picture keeps the GS's alpha (0x80 = 1.0) as it is. Blending multiplies the color by a factor over 128: the
            // pixel's alpha, or ALPHA's FIX when the equation uses that (fixedFactor >= 0). The factor goes up to 255 / 128,
            // which a GPU's own blend factor cannot (it stops at 1: bright fire came out half as bright), so the color is
            // multiplied here, cut off as the GS does, and only the frame's share (1 - factor, not below 0) is left to the
            // GPU, through a second output (dual-source blending).
            "layout(location = 0, index = 0) out vec4 finalColor; layout(location = 0, index = 1) out vec4 blendFactor; uniform float fixedFactor;"
            "uniform int multiplyByFactor; uniform int hdr; uniform int linearSource;"
            "float wrapAxis(float t, int mode, float lo, float hi, float size) {"
            " if (mode == 1) return clamp(t, 0.5 / size, 1.0 - 0.5 / size);"
            " if (mode == 2) return clamp(t, (lo + 0.5) / size, (hi + 0.5) / size);"
            " if (mode == 3) { float texel = t * size; return (float((int(floor(texel)) & int(lo)) | int(hi)) + fract(texel)) / size; }"
            " return t; }"
            // The game's clip volume (the VU1 CLIP test on the vertex times the job's clip matrix): what the programs drop or cut
            // away is not drawn. The far plane is the one that shows: far stage pieces the original never draws.
            // The sample mask must be written on every path once it is written on one (unset, it dropped every other draw).
            "void main() { gl_SampleMask[0] = -1; if (shadowPass == 0 && useClip != 0 && (fragClip.w <= 0.0 || abs(fragClip.x) > fragClip.w || abs(fragClip.y) > fragClip.w || abs(fragClip.z) > fragClip.w)) discard;"
            " vec2 uv = vec2(wrapAxis(fragTexCoord.x, wrapModes.x, wrapRegion.x, wrapRegion.y, textureSize.x),"
            " wrapAxis(fragTexCoord.y, wrapModes.y, wrapRegion.z, wrapRegion.w, textureSize.y));"
            // The GS's texture function, in its own byte values (Ct, At the texel; Cf, Af the vertex color): textureFunction =
            // (TFX, TCC). MODULATE: Ct x Cf / 128 and At x Af / 128. DECAL: Ct and At. HIGHLIGHT: Ct x Cf / 128 + Af and
            // At + Af. HIGHLIGHT2: the same color and At. Without TCC the alpha is Af. HIGHLIGHT is how the highlight program's
            // shine reaches the picture: added to the color, not used as transparency.
            // The GS works in whole numbers and cuts every result off (the texel, the vertex color, their product over 128,
            // the fog sum over 256); rounding to nearest instead left the whole picture about 2 of 255 too bright (measured
            // on November 17, 2026). The 0.01 keeps a value that is whole already from falling one short.
            // A texture that is one region of a page (CLAMP 2 or 3) stays on level 0: smaller mipmap levels mix in the page's
            // neighbours, and a repeated region's jump in uv would pick the smallest level along the seam.
            " vec4 sampled = (wrapModes.x >= 2 || wrapModes.y >= 2 ? textureLod(texture0, uv, 0.0) : texture(texture0, uv)) * 255.0;"
            " vec4 texel = floor(sampled + 0.01); vec4 vertex = floor(fragColor * 255.0 + 0.01); int tfx = textureFunction.x;"
            " vec3 rgb = tfx == 1 ? texel.rgb : min(floor(texel.rgb * vertex.rgb / 128.0), vec3(255.0)); if (tfx >= 2) rgb = min(rgb + vec3(vertex.a), vec3(255.0));"
            // HDR ([NativeRenderer] Hdr=1): the same texture function on the colors without the GS's cuts (no rounding down,
            // nothing capped at 255), so what adds up past white stays past it. One of the GS's own pictures holds linear
            // light then (linearSource) and is first turned back to the GS's values. The alpha stays the GS's, exactly.
            " if (hdr != 0) { vec3 t = linearSource != 0 ? pow(max(sampled.rgb, 0.0) / 255.0, vec3(1.0 / 2.2)) * 255.0 : sampled.rgb; vec3 v = fragColor.rgb * 255.0;"
            " rgb = tfx == 1 ? t : t * v / 128.0; if (tfx >= 2) rgb += vec3(vertex.a); }"
            // Shadow: nine taps of the light's depth (each a 2 x 2 compare) around the point; up to half the light taken off.
            " if (shadowStrength > 0.0 && shadowReceive != 0) { vec3 s = fragShadow.xyz / fragShadow.w * 0.5 + 0.5;"
            " if (all(greaterThan(s, vec3(0.0))) && all(lessThan(s, vec3(1.0)))) { float lit = 0.0;"
            " for (int i = -1; i <= 1; ++i) for (int j = -1; j <= 1; ++j) lit += texture(shadowMap, vec3(s.xy + vec2(i, j) * shadowTexel, s.z - 0.0015));"
            " float shade = 1.0 - shadowStrength * 0.5 * (1.0 - lit / 9.0); rgb = hdr != 0 ? rgb * shade : floor(rgb * shade);"
            " if (shadowDebug != 0) rgb = vec3(0.0, lit / 9.0, 1.0 - lit / 9.0) * 255.0; }"
            " else if (shadowDebug != 0) rgb = vec3(255.0, 0.0, 0.0); }"
            " float a = textureFunction.y == 0 ? vertex.a : tfx == 0 ? min(floor(texel.a * vertex.a / 128.0), 255.0) : tfx == 2 ? min(texel.a + vertex.a, 255.0) : texel.a;"
            " if (alphaTest.x != 0) { a = floor(a); bool pass = true; int f = alphaTest.y;"
            " if (f == 0) pass = false; else if (f == 2) pass = a < alphaRef; else if (f == 3) pass = a <= alphaRef; else if (f == 4) pass = a == alphaRef;"
            " else if (f == 5) pass = a >= alphaRef; else if (f == 6) pass = a > alphaRef; else if (f == 7) pass = a != alphaRef;"
            " if (shadowPass != 0 && !pass) discard;"
            // alphaPart: 0 = one pass (a failing pixel is dropped only under AFAIL KEEP), 1 = only the pixels that pass, 2 = only
            // the ones that fail (drawn again with what AFAIL lets them write).
            // Under MSAA a "keep" test of the kind cut-out textures use (alpha >= or > AREF) covers as many of the pixel's
            // samples as the alpha is over AREF, measured in pixels (fwidth): a smooth edge where the test alone gives steps.
            // What the covered samples get is unchanged (color, the GS's alpha, depth).
            " if (coverage > 0 && alphaPart == 0 && alphaTest.z == 0 && (f == 5 || f == 6)) {"
            " int n = int(clamp((a - alphaRef) / max(fwidth(a), 1.0) + 0.5, 0.0, 1.0) * float(coverage) + 0.5);"
            " if (n == 0) discard; gl_SampleMask[0] = (1 << n) - 1; }"
            " else if (alphaPart == 1 ? !pass : alphaPart == 2 ? pass : (!pass && alphaTest.z == 0)) discard; }"
            " else if (alphaPart == 2) discard;"
            " if (shadowPass != 0) { finalColor = vec4(0.0); blendFactor = vec4(0.0); return; }"
            // Fog (PRIM's FGE): (color x F + fog color x (256 - F)) / 256 with F 0..255, so even F = 255 takes a little off.
            " if (fogOn != 0) { float f = floor(clamp(fragFog, 0.0, 1.0) * 255.0 + 0.01); vec3 fogged = (rgb * f + floor(fogColor * 255.0 + 0.5) * (256.0 - f)) / 256.0;"
            " rgb = hdr != 0 ? fogged : floor(fogged); }"
            " float factor = fixedFactor >= 0.0 ? fixedFactor : a;"
            // HDR: the color goes into linear light (the screen's gamma, 2.2) before it is blended, so blending mixes light, not
            // the screen's values; the picture is a 16-bit float one and keeps what is past white for the tonemap at the end.
            " if (hdr != 0) { vec3 light = pow(max(rgb, 0.0) / 255.0, vec3(2.2)); if (multiplyByFactor != 0) light *= factor / 128.0;"
            " finalColor = vec4(light, a / 255.0); blendFactor = vec4(min(factor / 128.0, 1.0)); return; }"
            " if (multiplyByFactor != 0) rgb = min(floor(rgb * factor / 128.0), vec3(255.0));"
            " finalColor = vec4(rgb / 255.0, a / 255.0); blendFactor = vec4(min(factor / 128.0, 1.0)); }";

        // In-between frames (GODHAND_ENGINE_FPS=<n>, docs/ENGINE.md): the view draws n frames a second whatever the game's
        // update rate. Each frame is the newer of the last two updates, with every job's matrices (to-screen, clip, bones,
        // lights) part of the way from those of the same job in the update before. The game runs exactly as without it.
        // What a job is recognized by in the next update, and where it is on the screen.
        struct JobMark
        {
            uint64_t key = 0u;        // from what does not change between updates; 0: never drawn in between (the HUD)
            float x = 0.0f, y = 0.0f; // its first vertex on the screen, in GS pixels
            bool placed = false;      // false: that vertex is behind the camera
        };
        // Farther than this in one update (GS pixels) is not a movement to draw the middle of: one job, and the middle one
        // of all jobs (a cut to another camera).
        constexpr float kMaxJobMove = 128.0f, kMaxSceneMove = 64.0f;

        // 4 x 4 matrices for the shadows' light, column-major (m[c * 4 + r]), in OpenGL's conventions.
        void multiply4(const float *a, const float *b, float *out) // out = a x b
        {
            float r[16];
            for (int c = 0; c < 4; ++c)
                for (int row = 0; row < 4; ++row)
                    r[c * 4 + row] = a[row] * b[c * 4] + a[4 + row] * b[c * 4 + 1] + a[8 + row] * b[c * 4 + 2] + a[12 + row] * b[c * 4 + 3];
            std::memcpy(out, r, sizeof(r));
        }
        bool invert4(const float *m, float *out) // by cofactors; false when it has none
        {
            float inv[16];
            inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] + m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
            inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] - m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
            inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] + m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
            inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] - m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
            inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] - m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
            inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] + m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
            inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] - m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
            inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] + m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
            inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] + m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
            inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] - m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
            inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] + m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
            inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] - m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
            inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] - m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
            inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] + m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
            inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] - m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
            inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] + m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
            const double det = static_cast<double>(m[0]) * inv[0] + static_cast<double>(m[1]) * inv[4] + static_cast<double>(m[2]) * inv[8] + static_cast<double>(m[3]) * inv[12];
            if (std::abs(det) < 1e-30)
                return false;
            for (int i = 0; i < 16; ++i)
                out[i] = static_cast<float>(inv[i] / det);
            return true;
        }
        void lookAt4(Vector3 eye, Vector3 target, Vector3 up, float *out)
        {
            const Vector3 f = Vector3Normalize(Vector3Subtract(target, eye)), s = Vector3Normalize(Vector3CrossProduct(f, up)), u = Vector3CrossProduct(s, f);
            const float m[16] = {s.x, u.x, -f.x, 0.0f, s.y, u.y, -f.y, 0.0f, s.z, u.z, -f.z, 0.0f,
                                 -Vector3DotProduct(s, eye), -Vector3DotProduct(u, eye), Vector3DotProduct(f, eye), 1.0f};
            std::memcpy(out, m, sizeof(m));
        }
        void ortho4(float left, float right, float bottom, float top, float nearZ, float farZ, float *out)
        {
            const float m[16] = {2.0f / (right - left), 0.0f, 0.0f, 0.0f, 0.0f, 2.0f / (top - bottom), 0.0f, 0.0f, 0.0f, 0.0f, -2.0f / (farZ - nearZ), 0.0f,
                                 -(right + left) / (right - left), -(top + bottom) / (top - bottom), -(farZ + nearZ) / (farZ - nearZ), 1.0f};
            std::memcpy(out, m, sizeof(m));
        }

        JobMark markOf(const VuJob &job)
        {
            JobMark mark;
            // The HUD stays at the update rate. So do characters skinned on the CPU (GODHAND_ENGINE_GPU_SKIN=0): their
            // vertices are moved already.
            if ((job.kind == 'g' && job.flat) || (job.kind == 'c' && !job.skin))
                return mark;
            uint64_t hash = 0xCBF29CE484222325ull;
            const auto mix = [&](const void *data, size_t size)
            {
                const uint8_t *bytes = static_cast<const uint8_t *>(data);
                for (size_t i = 0; i < size; ++i)
                    hash = (hash ^ bytes[i]) * 0x100000001B3ull;
            };
            mix(&job.kind, 1u);
            std::array<float, 4> first{0.0f, 0.0f, 0.0f, 1.0f}; // the first vertex, in the space the to-screen matrix takes
            if (const SkinData *skin = job.skin.get())
            {
                const std::vector<SkinVertex> &v = skin->vertices;
                const size_t n = v.size();
                if (n == 0u)
                    return mark;
                mix(&n, sizeof(n));
                for (const size_t i : {size_t(0), n / 2u, n - 1u})
                    mix(&v[i], sizeof(SkinVertex));
                for (int k = 0; k < 4; ++k)
                {
                    if (v[0].weight[k] == 0u || v[0].bone[k] >= 48u)
                        continue;
                    const float *bone = skin->bones->data() + v[0].bone[k] * 16u;
                    for (int c = 0; c < 3; ++c)
                        first[c] += (bone[c] * v[0].position[0] + bone[4 + c] * v[0].position[1] + bone[8 + c] * v[0].position[2] + bone[12 + c]) *
                                    (v[0].weight[k] / 100.0f);
                }
            }
            else
            {
                const std::vector<VuVertex> &v = job.vertices;
                const size_t n = v.size();
                if (n == 0u)
                    return mark;
                mix(&n, sizeof(n));
                if (job.kind == 's') // a stage piece's vertices stay where they are: x, y, z
                    for (const size_t i : {size_t(0), n / 2u, n - 1u})
                        mix(&v[i], 3u * sizeof(float));
                else // ready-made primitives move: the same count, blending and texture size, and matchJobs takes the nearest
                {
                    const uint32_t size[2] = {job.texture ? job.texture->width : 0u, job.texture ? job.texture->height : 0u};
                    mix(size, sizeof(size));
                    mix(&job.state.alpha, sizeof(job.state.alpha));
                    mix(&job.state.test, sizeof(job.state.test));
                }
                first = {v[0].x, v[0].y, v[0].z, 1.0f};
            }
            const auto s = transformBy(job.toScreen, first);
            mark.key = hash != 0u ? hash : 1u;
            mark.placed = s[3] > 0.1f;
            if (mark.placed)
                mark.x = s[0] / s[3], mark.y = s[1] / s[3];
            return mark;
        }

        // The same mesh piece in two updates: every vertex as it was (the marks only sample three). Ready-made primitives
        // have moved: none of their vertices farther than a movement goes.
        bool sameGeometry(const VuJob &older, const VuJob &newer)
        {
            if (older.kind != newer.kind)
                return false;
            if (older.skin || newer.skin)
                return older.skin && newer.skin && older.skin->vertices.size() == newer.skin->vertices.size() &&
                       std::memcmp(older.skin->vertices.data(), newer.skin->vertices.data(), newer.skin->vertices.size() * sizeof(SkinVertex)) == 0;
            if (older.vertices.size() != newer.vertices.size())
                return false;
            for (size_t i = 0; i < newer.vertices.size(); ++i)
            {
                const VuVertex &a = older.vertices[i], &b = newer.vertices[i];
                if (newer.kind == 's')
                {
                    if (std::memcmp(&a, &b, 3u * sizeof(float)) != 0)
                        return false;
                }
                else if (a.z > 0.1f && b.z > 0.1f && std::hypot(a.x / a.z - b.x / b.z, a.y / a.z - b.y / b.z) > kMaxJobMove) // (x w, y w, w)
                    return false;
            }
            return true;
        }

        // For each job of the newer update, the job of the older one it continues (-1: none, it is drawn as it is). False:
        // the picture changed too much to draw anything between the two (a cut, another screen).
        struct MatchStats // for the log (GODHAND_ENGINE_TIMING=2)
        {
            size_t wanted = 0u, found = 0u, unplaced = 0u; // jobs to continue, found again, pairs with an end behind the camera
            float median = 0.0f;                           // the middle job's move, GS pixels
            size_t crossed = 0u, torn = 0u;                // characters the nearest first vertex would have given another one's part; characters left whole at the newer update
            size_t tornWhy[4] = {};                        // torn: no older job of this piece, none with the character's older bones, moved too far, other geometry
            size_t missed[3] = {};                         // jobs not continued: stage pieces, characters, the rest
            size_t stageWhy[4] = {};                       // stage pieces not continued: no older job of the piece, all taken, moved too far, other geometry
        };
        // How far one set of bone matrices is from another: small for the same character one update on.
        float boneChange(const std::array<float, 48 * 16> &a, const std::array<float, 48 * 16> &b)
        {
            float sum = 0.0f;
            for (size_t i = 0; i < a.size(); ++i)
                if (const float d = std::fabs(a[i] - b[i]); d == d) // slots no bone uses can hold anything
                    sum += d;
            return sum;
        }
        bool matchJobs(const std::vector<VuJob> &older, const std::vector<JobMark> &olderMarks, const std::vector<VuJob> &newer,
                       const std::vector<JobMark> &newerMarks, std::vector<int> &from, MatchStats *stats = nullptr)
        {
            from.assign(newer.size(), -1);
            std::vector<std::pair<uint64_t, int>> byKey;
            for (size_t i = 0; i < olderMarks.size(); ++i)
                if (olderMarks[i].key != 0u)
                    byKey.emplace_back(olderMarks[i].key, static_cast<int>(i));
            std::sort(byKey.begin(), byKey.end());
            std::vector<char> taken(older.size(), 0);
            std::vector<float> moves;
            size_t wanted = 0u, found = 0u, unplaced = 0u, crossed = 0u, torn = 0u, tornWhy[4] = {}, stageWhy[4] = {};
            // A character is several batches with one set of bone matrices: all of them continue the same older character,
            // or none does. Batch by batch, an enemy thrown across the screen had some parts in between and the rest
            // already there, and of two enemies of one kind in line a part could continue the other one's.
            std::map<const void *, const void *> olderOf; // a newer set of bones -> the older one it continues (null: none)
            std::vector<const void *> claimed;
            const auto bonesOf = [](const VuJob &job) -> const void * { return job.skin ? job.skin->bones.get() : nullptr; };
            for (size_t j = 0; j < newer.size(); ++j)
            {
                const JobMark &mark = newerMarks[j];
                if (mark.key == 0u)
                    continue;
                ++wanted;
                const void *bones = bonesOf(newer[j]);
                const auto known = olderOf.find(bones);
                const bool decided = bones && known != olderOf.end();
                // Several jobs can be the same piece (two enemies of one kind, a mesh drawn in two passes): the nearest one.
                // A character's first batch goes by the bones instead, which tell two enemies apart whatever one vertex
                // does; its other batches go with the same older character.
                int best = -1, nearest = -1;
                float bestMove = 0.0f, bestRank = 0.0f, nearestMove = 0.0f;
                size_t free = 0u, same = 0u; // older jobs of this piece not taken yet, and all of them
                for (auto it = std::lower_bound(byKey.begin(), byKey.end(), std::make_pair(mark.key, 0)); it != byKey.end() && it->first == mark.key; ++it)
                {
                    ++same;
                    if (taken[static_cast<size_t>(it->second)])
                        continue;
                    ++free;
                    const VuJob &candidate = older[static_cast<size_t>(it->second)];
                    const void *oldBones = bonesOf(candidate);
                    if (bones && (!oldBones || (decided ? oldBones != known->second : std::find(claimed.begin(), claimed.end(), oldBones) != claimed.end())))
                        continue;
                    const JobMark &old = olderMarks[static_cast<size_t>(it->second)];
                    const float move = mark.placed && old.placed ? std::hypot(mark.x - old.x, mark.y - old.y) : 0.0f;
                    const float rank = bones && !decided ? boneChange(*newer[j].skin->bones, *candidate.skin->bones) : move;
                    if (best < 0 || rank < bestRank)
                        best = it->second, bestMove = move, bestRank = rank;
                    if (nearest < 0 || move < nearestMove)
                        nearest = it->second, nearestMove = move;
                }
                bool continued = false;
                if (best >= 0)
                {
                    moves.push_back(bestMove);
                    unplaced += mark.placed && olderMarks[static_cast<size_t>(best)].placed ? 0u : 1u;
                    crossed += nearest != best ? 1u : 0u;
                    // How far a piece may move is asked of a character's first batch only: the bones say the rest is the
                    // same character, and a part next to the camera crosses the screen in one update (in a fight most
                    // characters left whole were left for that).
                    // Nor is it asked of a stage piece or a character there is only one of: it is the same one wherever it went.
                    continued = (decided || bestMove <= kMaxJobMove || (newer[j].kind != 'g' && same == 1u)) && sameGeometry(older[static_cast<size_t>(best)], newer[j]);
                }
                if (bones && !decided)
                {
                    olderOf[bones] = continued ? bonesOf(older[static_cast<size_t>(best)]) : nullptr;
                    if (continued)
                        claimed.push_back(bonesOf(older[static_cast<size_t>(best)]));
                }
                else if (decided && known->second && !continued) // one of its batches cannot: the whole character stays as it is
                    known->second = nullptr, ++torn, ++tornWhy[best >= 0 ? (bestMove > kMaxJobMove ? 2 : 3) : free != 0u ? 1 : 0];
                if (!continued)
                {
                    if (newer[j].kind == 's')
                        ++stageWhy[best >= 0 ? (bestMove > kMaxJobMove ? 2 : 3) : same != 0u ? 1 : 0];
                    continue;
                }
                taken[static_cast<size_t>(best)] = 1;
                from[j] = best;
                ++found;
            }
            for (size_t j = 0; torn != 0u && j < newer.size(); ++j)
                if (from[j] >= 0 && newer[j].skin && olderOf[bonesOf(newer[j])] == nullptr)
                    from[j] = -1, --found;
            float median = 0.0f;
            if (!moves.empty())
            {
                std::nth_element(moves.begin(), moves.begin() + static_cast<std::ptrdiff_t>(moves.size() / 2u), moves.end());
                median = moves[moves.size() / 2u];
            }
            if (stats)
            {
                *stats = {wanted, found, unplaced, median, crossed, torn, {tornWhy[0], tornWhy[1], tornWhy[2], tornWhy[3]}};
                for (size_t j = 0; j < newer.size(); ++j)
                    if (newerMarks[j].key != 0u && from[j] < 0)
                        ++stats->missed[newer[j].kind == 's' ? 0 : newer[j].kind == 'c' ? 1 : 2];
                std::copy(stageWhy, stageWhy + 4, stats->stageWhy);
            }
            if (wanted == 0u)
                return true; // only the HUD: nothing to draw in between, and nothing wrong
            return found * 2u >= wanted && median <= kMaxSceneMove;
        }

        // The check of the three functions above (GODHAND_ENGINE_FPS set, once at the first drawn frame): a piece that moved
        // is found again, one of two equal pieces goes with the nearer, and a picture that jumped is a cut.
        void checkMatching()
        {
            const auto piece = [](float x, float shift)
            {
                VuJob job;
                job.kind = 's';
                job.toScreen = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, shift, 0, 0, 1}; // moves x by `shift`
                for (int i = 0; i < 3; ++i)
                {
                    VuVertex v{};
                    v.x = x + static_cast<float>(i), v.y = static_cast<float>(i * i);
                    job.vertices.push_back(v);
                }
                return job;
            };
            const auto marks = [](const std::vector<VuJob> &jobs)
            {
                std::vector<JobMark> out;
                for (const VuJob &job : jobs)
                    out.push_back(markOf(job));
                return out;
            };
            // Two equal pieces 100 apart and another one; in the newer update the equal ones are listed the other way round.
            const std::vector<VuJob> older{piece(0.0f, 0.0f), piece(0.0f, 100.0f), piece(500.0f, 0.0f)};
            const std::vector<VuJob> newer{piece(0.0f, 103.0f), piece(0.0f, 2.0f), piece(500.0f, 1.0f), piece(900.0f, 0.0f)};
            std::vector<int> from;
            const bool moved = matchJobs(older, marks(older), newer, marks(newer), from);
            const std::vector<VuJob> jumped{piece(0.0f, 300.0f), piece(0.0f, 400.0f), piece(500.0f, 300.0f)};
            std::vector<int> fromJumped;
            const bool cut = !matchJobs(older, marks(older), jumped, marks(jumped), fromJumped);
            if (!(moved && from == std::vector<int>{1, 0, 2, -1} && cut))
            {
                std::fprintf(stderr, "[engine] in-between frames: the matching check failed (%d, %d %d %d %d, %d)%c", moved, from[0], from[1], from[2], from[3], cut, 10);
                std::abort();
            }
            // Characters: two batches each (the first vertex on bone 0, then on bone 1), every bone moved along x by the
            // amounts given. Two enemies of one kind 100 apart, listed the other way round in the newer update, where the
            // first one's bone 0 has swung nearer to where the other one was: each still continues itself, the second with
            // its bone 1 far away too. A third whose second batch is another mesh now is not continued at all, not even its
            // first batch.
            const auto body = [](float bone0, float others, float y, size_t second = 2u)
            {
                auto bones = std::make_shared<std::array<float, 48 * 16>>();
                bones->fill(0.0f);
                for (size_t b = 0; b < 48u; ++b)
                {
                    for (size_t d : {0u, 5u, 10u, 15u})
                        (*bones)[b * 16u + d] = 1.0f;
                    (*bones)[b * 16u + 12u] = b == 0u ? bone0 : others, (*bones)[b * 16u + 13u] = y;
                }
                std::vector<VuJob> batches(2);
                for (size_t b = 0; b < 2u; ++b)
                {
                    auto skin = std::make_shared<SkinData>();
                    skin->bones = bones;
                    SkinVertex v{};
                    v.bone[0] = static_cast<uint8_t>(b), v.bone[1] = v.bone[2] = v.bone[3] = 255u, v.weight[0] = 100u;
                    skin->vertices.assign(b == 0u ? 1u : second, v);
                    batches[b].kind = 'c';
                    batches[b].toScreen = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                    batches[b].skin = std::move(skin);
                }
                return batches;
            };
            const auto all = [](std::initializer_list<std::vector<VuJob>> bodies)
            {
                std::vector<VuJob> out;
                for (const auto &batches : bodies)
                    out.insert(out.end(), batches.begin(), batches.end());
                return out;
            };
            const std::vector<VuJob> olderBodies = all({body(100.0f, 100.0f, 0.0f), body(0.0f, 0.0f, 0.0f), body(0.0f, 0.0f, 300.0f)});
            const std::vector<VuJob> newerBodies = all({body(60.0f, 2.0f, 0.0f), body(101.0f, 300.0f, 0.0f), body(5.0f, 5.0f, 300.0f, 3u)});
            std::vector<int> fromBodies;
            MatchStats stats;
            matchJobs(olderBodies, marks(olderBodies), newerBodies, marks(newerBodies), fromBodies, &stats);
            if (fromBodies != std::vector<int>{2, 3, 0, 1, -1, -1} || stats.crossed != 1u || stats.torn != 1u)
            {
                std::fprintf(stderr, "[engine] in-between frames: the character matching check failed (%d %d %d %d %d %d, %zu crossed, %zu torn)%c", fromBodies[0],
                             fromBodies[1], fromBodies[2], fromBodies[3], fromBodies[4], fromBodies[5], stats.crossed, stats.torn, 10);
                std::abort();
            }
        }

        // When each update starts to be shown in between. Updates are handed over a little early or late, so each is
        // given its place on an even beat that follows the hand-over times slowly.
        struct UpdateBeat
        {
            double beat = 0.0, interval = 1.0 / 60.0, lastHanded = -1.0, lastGap = 1.0 / 60.0;
            double start(double handed)
            {
                const double gap = handed - lastHanded;
                lastHanded = handed;
                if (!(gap > 0.0 && gap < 0.1)) // a pause: the beat starts again
                {
                    lastGap = interval;
                    return beat = handed;
                }
                // The update rate itself changed (cutscenes run at 30 a second): two gaps in a row far off the beat on
                // the same side. Following slowly took 3 s of uneven frames.
                const auto side = [&](double g) { return g < 0.75 * interval ? -1 : g > 1.25 * interval ? 1 : 0; };
                if (side(gap) != 0 && side(gap) == side(lastGap))
                    interval = 0.5 * (gap + lastGap), beat = handed;
                else
                {
                    interval += 0.05 * (gap - interval);
                    beat += interval;
                    beat += 0.1 * (handed - beat);
                    // Never so late that the next update arrives first: it would replace this one unshown, and the
                    // picture stood still for a second after a cutscene (30 back to 60).
                    if (std::fabs(beat - handed) > 0.5 * std::min(gap, interval))
                        beat = handed;
                }
                lastGap = gap;
                return beat;
            }
        };

        // The check of UpdateBeat, with checkMatching: 60 updates a second handed over 3 ms early and late in turn, a
        // cutscene at 30, and 60 again. The rate is followed within four updates and no update starts later than half
        // a gap after it was handed over.
        void checkBeat()
        {
            UpdateBeat pace;
            double handed = 0.0, worstLate = 0.0;
            const auto run = [&](int updates, double gap)
            {
                for (int i = 0; i < updates; ++i)
                {
                    handed += gap + (i % 2 ? 0.003 : -0.003);
                    worstLate = std::max(worstLate, (pace.start(handed) - handed) / gap);
                }
                return pace.interval / gap;
            };
            const double at60 = run(120, 1.0 / 60.0), at30 = run(4, 1.0 / 30.0), back = run(4, 1.0 / 60.0);
            if (!(std::fabs(at60 - 1.0) < 0.05 && std::fabs(at30 - 1.0) < 0.15 && std::fabs(back - 1.0) < 0.25 && worstLate <= 0.5))
            {
                std::fprintf(stderr, "[engine] in-between frames: the beat check failed (%.3f %.3f %.3f, %.3f late)%c", at60, at30, back, worstLate, 10);
                std::abort();
            }
        }

        void drawEngineView(float windowWidth, float windowHeight)
        {
            std::shared_ptr<const std::vector<VuJob>> jobs;
            std::chrono::steady_clock::time_point handedAt;
            {
                std::lock_guard<std::mutex> lock(g_liveMutex);
                jobs = g_liveJobs;
                handedAt = g_liveAt;
            }
            if (!jobs)
                return;
            // In-between frames. Not in comparison mode: the original half has none.
            const bool between = g_viewFps > 0 && !ps2_host_display::hostViewSplit();
            static std::shared_ptr<const std::vector<VuJob>> shown, before, waiting; // the update drawn, the one before it, the next
            static UpdateBeat pace;
            const double &interval = pace.interval;
            // GODHAND_ENGINE_SWAP=<n> (tests, with vsync): a frame every n refreshes, which is how a screen n times slower
            // paces the view (2 on a 120 Hz screen: 60 Hz).
            // GODHAND_ENGINE_FRAME_CAP=<n> ([NativeRenderer] FrameCap, final steps item 9): with vsync, at most n frames a second,
            // as a frame every round(refresh / n) refreshes (60 on a 120 Hz screen: every second one), so they stay even.
            // Without vsync FrameRate is the limit already.
            static const int swapSet = []
            {
                if (const char *v = std::getenv("GODHAND_ENGINE_SWAP"))
                    return std::max(1, std::atoi(v));
                const char *cap = std::getenv("GODHAND_ENGINE_FRAME_CAP");
                const int limit = cap ? std::atoi(cap) : 0, refresh = GetMonitorRefreshRate(GetCurrentMonitor());
                if (limit <= 0 || refresh <= 0 || !IsWindowState(FLAG_VSYNC_HINT) || limit >= refresh)
                    return 1;
                return std::max(1, static_cast<int>(std::lround(static_cast<double>(refresh) / limit)));
            }();
            // GODHAND_ENGINE_GUARD ([NativeRenderer] KeepGameSpeed, default 1): when the graphics card cannot hold the screen's
            // rate for a second (under three quarters of it), a frame every second refresh instead: half the work and even,
            // where it swung between 55 and 112 and the game itself, which shares the card, fell to 45 updates of 60 (the
            // five-boss fight, a hot card, 2026-12-21). It tries the full rate again after 4 seconds, and after twice as
            // long (up to 32) each time that fails at once.
            static bool guarding = false;
            static int screenRate = 0, untilAsked = 0; // asked now and then: the answer comes from Windows, not from a variable
            static const bool guardOn = [] { const char *v = std::getenv("GODHAND_ENGINE_GUARD"); return !(v && *v == '0'); }();
            if (guardOn && between && IsWindowState(FLAG_VSYNC_HINT))
            {
                static double windowStart = GetTime(), changedAt = 0.0, wait = 4.0;
                static int frames = 0, slowWindows = 0;
                ++frames;
                const double now = GetTime();
                if (const double length = now - windowStart; length >= 0.5)
                {
                    const double rate = frames / length;
                    frames = 0, windowStart = now;
                    // A window a load or a pause stood in (over a second long) says nothing about the card.
                    slowWindows = !guarding && length < 1.0 && screenRate >= 100 && rate < 0.75 * screenRate ? slowWindows + 1 : 0;
                    if (slowWindows >= 2)
                    {
                        wait = now - changedAt < 5.0 ? std::min(32.0, wait * 2.0) : 4.0;
                        guarding = true, changedAt = now, slowWindows = 0, untilAsked = 0;
                        std::fprintf(stderr, "[engine] the card gives %.0f of %d frames/s: every second refresh for %.0f s\n", rate, screenRate, wait);
                    }
                    else if (guarding && now - changedAt >= wait)
                        guarding = false, changedAt = now, untilAsked = 0;
                }
            }
            const int swapEvery = swapSet * (guarding ? 2 : 1);
            // Only a screen faster than the game has room for them (120 Hz in play, 60 Hz in a cutscene of 30 updates a
            // second). On one that is not they give no frame more and show the picture up to an update late: there each
            // frame waits for its update and shows it whole, as the window does without this view's own rate
            // (PS2X_PRESENT_SYNC in ps2_runtime.cpp; the 50 ms keep the window alive while the game loads).
            if (untilAsked-- <= 0) // every ten seconds or so: Windows takes its time over the answer
                untilAsked = 1200, screenRate = IsWindowState(FLAG_VSYNC_HINT) ? GetMonitorRefreshRate(GetCurrentMonitor()) / swapEvery : 0;
            const double framesPerUpdate = (screenRate > 0 ? screenRate : g_viewFps) * interval;
            const bool faster = framesPerUpdate > 1.15; // over the 1.0 of an equal rate by more than one slow update moves the beat
            if (between && !faster && !waiting)
                for (const auto start = std::chrono::steady_clock::now(); jobs == shown && std::chrono::steady_clock::now() - start < std::chrono::milliseconds(50);)
                {
                    std::this_thread::sleep_for(std::chrono::microseconds(250));
                    std::lock_guard<std::mutex> lock(g_liveMutex);
                    jobs = g_liveJobs;
                    handedAt = g_liveAt;
                }
            // GODHAND_ENGINE_VIEW_SCRIPT=<seconds>:<NAME>=<value>;... (tests): changes the view's settings (setViewOption,
            // names without GODHAND_ENGINE_) by the time since the first frame, to compare them in one run and one scene.
            {
                struct Change { double at; std::string name, value; };
                static std::vector<Change> script = [] {
                    std::vector<Change> changes;
                    const char *text = std::getenv("GODHAND_ENGINE_VIEW_SCRIPT");
                    std::stringstream list(text ? text : "");
                    for (std::string entry; std::getline(list, entry, ';');)
                        if (const size_t colon = entry.find(':'), equals = entry.find('='); colon != std::string::npos && equals != std::string::npos && colon < equals)
                            changes.push_back({std::atof(entry.c_str()), "GODHAND_ENGINE_" + entry.substr(colon + 1, equals - colon - 1), entry.substr(equals + 1)});
                    return changes;
                }();
                static const double began = GetTime();
                while (!script.empty() && GetTime() - began >= script.front().at)
                {
                    setViewOption(script.front().name, script.front().value);
                    std::fprintf(stderr, "[engine-script] %s=%s\n", script.front().name.c_str(), script.front().value.c_str());
                    script.erase(script.begin());
                }
            }
            const Stopwatch watch(g_nsDraw);
            static const char timingLevel = [] { const char *v = std::getenv("GODHAND_ENGINE_TIMING"); return v ? *v : '0'; }();
            static const bool timing = timingLevel == '1' || timingLevel == '2'; // 2: also a line per update shown in between
            static std::vector<JobMark> shownMarks, beforeMarks;
            static std::vector<int> from; // per job of `shown`: the job of `before` it continues
            static std::vector<int> matrixFrom; // and the one whose matrices it moves from (show())
            static bool continues = false; // `shown` is drawn part of the way from `before`
            static double shownStart = 0.0, waitingStart = 0.0;
            static uint32_t statFrames = 0u, statUpdates = 0u, statRepeats = 0u, statCuts = 0u;
            static uint32_t statGroups = 0u, statCalls = 0u; // per timing line: runs of jobs with one set of settings, and draw calls
            static uint32_t fpsCuts = 0u;                    // per GODHAND_ENGINE_SHOW_FPS line: updates shown without frames in between
            // What this frame spent on the things that are not done every frame (seconds), for the line a long frame gets.
            static double hitchMatch = 0.0, hitchExpand = 0.0, hitchTextures = 0.0;
            static uint32_t hitchNew = 0u; // textures decoded and sent in this frame
            const double viewStart = GetTime();
            static uint64_t statWanted = 0u, statFound = 0u;
            // How even the motion is: each frame's step in updates (0.5 at twice the update rate), its mean and how far the
            // steps stray from it.
            static double statPlace = 0.0, statStepSum = 0.0, statStepSquares = 0.0, statStepWorst = 0.0;
            static uint64_t shownCount = 0u;
            // How even the frames themselves are: the time from one to the next against the mean of the second before.
            static double lastFrameAt = 0.0, frameTime = 1.0 / 120.0, statLongest = 0.0;
            static uint32_t statLate = 0u;
            float part = 1.0f; // how far this frame is from `before` (0) to `shown` (1)
            if (!between)
                shown = jobs;
            else
            {
                static const auto epoch = std::chrono::steady_clock::now();
                const auto seconds = [](std::chrono::steady_clock::time_point at) { return std::chrono::duration<double>(at - epoch).count(); };
                static bool first = true;
                if (first)
                {
                    first = false;
                    checkMatching();
                    checkBeat();
                    // With vsync the screen sets the pace: a limit next to it gave 118 frames on a 119.87 Hz screen, so
                    // a refresh showed the frame before it again more than once a second.
                    SetTargetFPS(IsWindowState(FLAG_VSYNC_HINT) ? 0 : g_viewFps);
                    if (swapEvery > 1)
                        glfwSwapInterval(swapEvery);
                }
                const auto show = [&] // the waiting update becomes the one shown
                {
                    before = std::move(shown);
                    beforeMarks.swap(shownMarks);
                    shown = std::move(waiting);
                    waiting = nullptr;
                    shownStart = waitingStart;
                    shownMarks.clear();
                    for (const VuJob &job : *shown)
                        shownMarks.push_back(markOf(job));
                    MatchStats stats;
                    const double matchStart = GetTime();
                    continues = before && matchJobs(*before, beforeMarks, *shown, shownMarks, from, &stats);
                    hitchMatch += GetTime() - matchStart;
                    // A job that is not continued still moves with the camera: its matrices go from where a continued job
                    // with the same matrices in this update had them. Without that, a stage piece that came into view, or
                    // whose first vertex is next to the camera, stood where the newer update has it while the rest of the
                    // stage was in between: about 60 pieces an update in a fight.
                    matrixFrom = from;
                    size_t still = 0u;
                    if (continues)
                    {
                        const auto matrices = [](const VuJob &job)
                        {
                            std::array<uint32_t, 32> bits; // as bits: floats that are not numbers would not sort
                            std::memcpy(bits.data(), job.toScreen.data(), 64u), std::memcpy(bits.data() + 16, job.clip.data(), 64u);
                            return bits;
                        };
                        std::map<std::array<uint32_t, 32>, int> moved;
                        for (size_t j = 0; j < shown->size(); ++j)
                            if (from[j] >= 0 && (*shown)[j].kind != 'g')
                                moved.emplace(matrices((*shown)[j]), from[j]);
                        for (size_t j = 0; j < shown->size(); ++j)
                            if (from[j] < 0 && shownMarks[j].key != 0u && (*shown)[j].kind != 'g')
                            {
                                if (const auto it = moved.find(matrices((*shown)[j])); it != moved.end())
                                    matrixFrom[j] = it->second;
                                else
                                    ++still;
                            }
                    }
                    if (timingLevel == '2' && before)
                        std::fprintf(stderr, "[engine-between] %zu jobs stay where the newer update has them; stage pieces not continued: %zu new, %zu taken, %zu too far, %zu other geometry%c",
                                     still, stats.stageWhy[0], stats.stageWhy[1], stats.stageWhy[2], stats.stageWhy[3], 10);
                    if (timingLevel == '2' && before)
                        std::fprintf(stderr, "[engine-between] %.3f s: %zu jobs, %zu to continue, %zu found, %zu out of view, middle move %.1f px, %zu crossed, %zu torn (%zu %zu %zu %zu), missed %zu stage %zu character %zu other%s%c",
                                     GetTime(), shown->size(), stats.wanted, stats.found, stats.unplaced, stats.median, stats.crossed, stats.torn, stats.tornWhy[0],
                                     stats.tornWhy[1], stats.tornWhy[2], stats.tornWhy[3], stats.missed[0], stats.missed[1], stats.missed[2], continues ? "" : ", cut", 10);
                    ++statUpdates, ++shownCount;
                    statCuts += before && !continues ? 1u : 0u, fpsCuts += before && !continues ? 1u : 0u;
                    for (size_t j = 0; continues && j < from.size(); ++j)
                        statWanted += shownMarks[j].key != 0u ? 1u : 0u, statFound += from[j] >= 0 ? 1u : 0u;
                };
                if (jobs != shown && jobs != waiting)
                {
                    // An update is never replaced unshown. On a 60 Hz screen (a frame per update) the frames can fall
                    // just before the starts, and then every other update was: 30 shown a second.
                    if (waiting)
                        show();
                    waiting = jobs;
                    waitingStart = pace.start(seconds(handedAt));
                }
                // With vsync the screen shows the frames evenly, whenever each was drawn (2-3 ms early or late): a frame's
                // place comes from an even beat over the draw times. Without it a frame is shown when it is drawn.
                static const bool vsync = IsWindowState(FLAG_VSYNC_HINT);
                static UpdateBeat frames;
                const double drawnAt = seconds(std::chrono::steady_clock::now()), now = vsync ? frames.start(drawnAt) : drawnAt;
                if (waiting && (!faster || now >= waitingStart))
                    show();
                if (!shown)
                    return; // the first update is still waiting for its beat
                if (continues && faster)
                    part =static_cast<float>(std::clamp((now - shownStart) / interval, 0.0, 1.0));
                static float lastPart = -1.0f;
                static const void *lastShown = nullptr;
                if (lastFrameAt > 0.0)
                    statLongest = std::max(statLongest, drawnAt - lastFrameAt), statLate += drawnAt - lastFrameAt > 1.5 * frameTime ? 1u : 0u;
                lastFrameAt = drawnAt;
                ++statFrames;
                statRepeats += part == lastPart && shown.get() == lastShown ? 1u : 0u;
                lastPart = part, lastShown = shown.get();
                {
                    const double place = static_cast<double>(shownCount) + part, step = place - statPlace;
                    statPlace = place;
                    statStepSum += step, statStepSquares += step * step, statStepWorst = std::max(statStepWorst, std::fabs(step - 1.0 / (interval * g_viewFps)));
                }
                jobs = shown;
            }
            if (timing && ++g_countDraws % 60u == 0u)
            {
                const double updates = std::max<double>(1.0, static_cast<double>(g_countJobs.exchange(0)) / std::max<size_t>(jobs->size(), 1u));
                std::fprintf(stderr, "[engine-time] per update: %zu jobs, reader %.2f ms, texture tracker %.2f ms; per drawn frame: GPU draw %.2f ms, %.0f groups, %.0f draw calls\n",
                             jobs->size(), g_nsJobs.exchange(0) / 1e6 / updates, g_nsGif.exchange(0) / 1e6 / updates, g_nsDraw.exchange(0) / 1e6 / 60.0, statGroups / 60.0,
                             statCalls / 60.0);
                statGroups = statCalls = 0u;
                std::fprintf(stderr, "[engine-time] VU1 runs skipped %llu, done %llu%c", static_cast<unsigned long long>(g_runsSkipped.exchange(0)),
                             static_cast<unsigned long long>(g_runsKept.exchange(0)), 10);
                if (between)
                {
                    static auto since = std::chrono::steady_clock::now();
                    const auto now = std::chrono::steady_clock::now();
                    const double seconds = std::max(1e-3, std::chrono::duration<double>(now - since).count());
                    since = now;
                    std::fprintf(stderr, "[engine-time] in between: %.1f frames/s shown from %.1f updates/s; %u frames repeated the one before, %u updates "
                                         "not continued (cuts), %.1f%% of the jobs continued; the GPU finishing a frame %.2f ms; a frame's step %.3f updates, spread %.3f, "
                                         "worst %.3f off; %u frames late (over 1.5 frame times), the longest %.1f ms; in-between frames %s (%.2f frames per update)%c",
                                 statFrames / seconds, statUpdates / seconds, statRepeats, statCuts,
                                 100.0 * static_cast<double>(statFound) / static_cast<double>(std::max<uint64_t>(1u, statWanted)),
                                 g_nsFinish.exchange(0) / 1e6 / std::max(1u, statFrames), statStepSum / std::max(1u, statFrames),
                                 std::sqrt(std::max(0.0, statStepSquares / std::max(1u, statFrames) - (statStepSum / std::max(1u, statFrames)) * (statStepSum / std::max(1u, statFrames)))),
                                 statStepWorst, statLate, statLongest * 1e3, faster ? "on" : "off", framesPerUpdate, 10);
                    frameTime = seconds / std::max(1u, statFrames);
                    statLongest = 0.0, statLate = 0u;
                    statStepSum = statStepSquares = statStepWorst = 0.0;
                    statFrames = statUpdates = statRepeats = statCuts = 0u;
                    statWanted = statFound = 0u;
                }
            }
            // The GS modulates: texture x vertex color x 2; for alpha 0x80 is 1.0 on both sides (x 4). Transparent texels are dropped.
            static const Shader shader = LoadShaderFromMemory(kVertexShader, kModulateShader);
            static const int fogColorLocation = GetShaderLocation(shader, "fogColor");
            static const int wrapModesLocation = GetShaderLocation(shader, "wrapModes"), wrapRegionLocation = GetShaderLocation(shader, "wrapRegion"),
                             textureSizeLocation = GetShaderLocation(shader, "textureSize"), alphaTestLocation = GetShaderLocation(shader, "alphaTest"),
                             alphaRefLocation = GetShaderLocation(shader, "alphaRef"), textureFunctionLocation = GetShaderLocation(shader, "textureFunction"),
                             clipMatrixLocation = GetShaderLocation(shader, "clipMatrix"), useClipLocation = GetShaderLocation(shader, "useClip"),
                             depthFromLocation = GetShaderLocation(shader, "depthFrom"), depthMaxLocation = GetShaderLocation(shader, "depthMax"),
                             fogOnLocation = GetShaderLocation(shader, "fogOn"), fixedFactorLocation = GetShaderLocation(shader, "fixedFactor"),
                             multiplyByFactorLocation = GetShaderLocation(shader, "multiplyByFactor"), alphaPartLocation = GetShaderLocation(shader, "alphaPart"),
                             coverageLocation = GetShaderLocation(shader, "coverage"), hdrLocation = GetShaderLocation(shader, "hdr"),
                             linearSourceLocation = GetShaderLocation(shader, "linearSource"), shadowMatrixLocation = GetShaderLocation(shader, "shadowMatrix"),
                             shadowPassLocation = GetShaderLocation(shader, "shadowPass"), shadowReceiveLocation = GetShaderLocation(shader, "shadowReceive"),
                             shadowStrengthLocation = GetShaderLocation(shader, "shadowStrength"), shadowMapLocation = GetShaderLocation(shader, "shadowMap"),
                             shadowTexelLocation = GetShaderLocation(shader, "shadowTexel"), shadowDebugLocation = GetShaderLocation(shader, "shadowDebug");
            static const bool shadowUnitSet = [&]
            {
                const int unit = 8; // raylib unbinds units 1 to 4 each time it draws its batch (every blend mode change)
                rlEnableShader(shader.id);
                rlSetUniform(shadowMapLocation, &unit, SHADER_UNIFORM_INT, 1);
                return true;
            }();
            (void)shadowUnitSet;
            static const int skinnedLocation = GetShaderLocation(shader, "skinned"), bonesLocation = GetShaderLocation(shader, "bones"),
                             lightDirectionsLocation = GetShaderLocation(shader, "lightDirections"), lightColorsLocation = GetShaderLocation(shader, "lightColors"),
                             materialColorLocation = GetShaderLocation(shader, "materialColor"), ambientColorLocation = GetShaderLocation(shader, "ambientColor"),
                             shineLocation = GetShaderLocation(shader, "shine"), batchFogLocation = GetShaderLocation(shader, "batchFog"),
                             partLocation = GetShaderLocation(shader, "part");
            // GODHAND_ENGINE_CLIP=0 (study): without the game's clip volume, as before.
            static const bool clipOn = [] { const char *v = std::getenv("GODHAND_ENGINE_CLIP"); return !(v && *v == '0'); }();
            // GODHAND_ENGINE_SKIN_CULL=back (study): cull the other side of the GPU-skinned triangles.
            static const bool skinCullFront = [] { const char *v = std::getenv("GODHAND_ENGINE_SKIN_CULL"); return !(v && *v == 'b'); }();
            struct Cached
            {
                Texture2D texture{};
                uint32_t lastUsed = 0u;
                int lowestAlpha = 0; // of its texels (for the alpha test's second pass)
                int filter = 1;      // what filterTexture last set: mipmaps x 100 + anisotropic
            };
            static std::map<uint64_t, Cached> cache; // by TextureRef::id
            static uint32_t drawn = 0u;
            ++drawn;
            const int aniso = std::clamp(g_viewAniso, 1, 16);
            const int wantFilter = (aniso > 1 ? 2 : std::clamp(g_viewMipmaps, 0, 2)) * 100 + aniso;
            const auto filterTexture = [&](Cached &c)
            {
                if (c.filter == wantFilter || c.texture.id == 0u)
                    return;
                // shortcut: a texture made before the setting was turned on keeps level 0 only (its storage has no room for
                // more); it gets its levels when the game sends it again. Make them here if a menu needs the change at once.
                const bool levels = c.texture.mipmaps > 1;
                rlTextureParameters(c.texture.id, RL_TEXTURE_MIN_FILTER,
                                    levels && wantFilter >= 200 ? RL_TEXTURE_FILTER_MIP_LINEAR : levels && wantFilter >= 100 ? RL_TEXTURE_FILTER_LINEAR_MIP_NEAREST : RL_TEXTURE_FILTER_LINEAR);
                rlTextureParameters(c.texture.id, RL_TEXTURE_FILTER_ANISOTROPIC, aniso);
                c.filter = wantFilter;
            };
            // A game texture a pack texture took the place of is deleted ten frames later, not at once: deleted right after
            // the frames that drew it, the frame after the swap was 20 to 27 ms long (November 18, 2026, in the fight).
            static std::vector<std::pair<Texture2D, uint32_t>> retired;
            const auto retire = [&](const Texture2D &texture) { retired.emplace_back(texture, drawn); };
            while (!retired.empty() && drawn - retired.front().second > 10u)
                UnloadTexture(retired.front().first), retired.erase(retired.begin());
            // A texture of `count` mipmap levels on the graphics card, its texels not sent yet; left bound.
            // Names from a pool and storage of a fixed size (glTexStorage2D), filled level by level. Asking the driver for one
            // name a texture made the first upload of an update wait about 7 ms; levels sent with glTexImage2D made the frame
            // that first drew the texture about 25 ms long (measured on November 18, 2026, in the fight).
            const auto newStorage = [&](int width, int height, int count)
            {
                static std::vector<unsigned int> pool;
                if (pool.empty())
                    pool.resize(256u), glGenTextures(256, pool.data());
                const unsigned int id = pool.back();
                pool.pop_back();
                using Storage = void(__stdcall *)(unsigned int, int, unsigned int, int, int);
                static const Storage texStorage = reinterpret_cast<Storage>(wglGetProcAddress("glTexStorage2D"));
                glBindTexture(0x0DE1u, id);                    // GL_TEXTURE_2D
                glTexParameteri(0x0DE1u, 0x813Du, count - 1); // GL_TEXTURE_MAX_LEVEL
                if (texStorage)
                    texStorage(0x0DE1u, count, 0x8058u, width, height); // GL_RGBA8
                else
                    for (int i = 0, w = width, h = height; i < count; ++i, w = std::max(1, w / 2), h = std::max(1, h / 2))
                        glTexImage2D(0x0DE1u, i, 0x8058, w, h, 0, 0x1908u, 0x1401u, nullptr);
                glTexParameteri(0x0DE1u, 0x2801u, 0x2601), glTexParameteri(0x0DE1u, 0x2800u, 0x2601); // bilinear, as before
                return Texture2D{id, width, height, count, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            };
            // Rows of one level sent to the bound texture: red first, or blue first (a pack's files).
            const auto sendRows = [](int level, int row, int width, int rows, const uint8_t *texels, bool blueFirst)
            {
                glPixelStorei(0x0CF5u, 1); // GL_UNPACK_ALIGNMENT
                glTexSubImage2D(0x0DE1u, level, 0, row, width, rows, blueFirst ? 0x80E1u : 0x1908u, blueFirst ? 0x8367u : 0x1401u, texels);
            };
            // A texture sent to the graphics card at once: `count` mipmap levels, one after the other in `levels`.
            const auto uploadLevels = [&](const uint8_t *levels, int width, int height, int count)
            {
                const Texture2D texture = width > 0 && height > 0 ? newStorage(width, height, count) : Texture2D{};
                for (int i = 0, w = width, h = height; texture.id != 0u && i < count; ++i, w = std::max(1, w / 2), h = std::max(1, h / 2))
                    sendRows(i, 0, w, h, levels, false), levels += static_cast<size_t>(w) * h * 4u;
                glBindTexture(0x0DE1u, 0u);
                return texture;
            };
            // A new texture, with its mipmap levels when the setting asks for them (0.1 ms for 128 x 128); the game sends
            // new textures many times a second in a fight.
            const auto loadTexture = [&](const uint8_t *rgba, int width, int height)
            {
                static std::vector<uint8_t> levels;
                if (wantFilter < 100 || width <= 0 || height <= 0)
                    return uploadLevels(rgba, width, height, 1);
                const int count = engine::pack::buildLevels(rgba, width, height, levels);
                return uploadLevels(levels.data(), width, height, count);
            };
            // Untextured jobs: a texel of 0x80 everywhere, so the shader's doubling leaves the vertex color.
            static const Texture2D plain = []
            {
                const uint8_t texel[4] = {0x80u, 0x80u, 0x80u, 0x80u};
                return LoadTextureFromImage(Image{const_cast<uint8_t *>(texel), 1, 1, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8});
            }();
            rlDrawRenderBatchActive();
            rlSetShader(shader.id, shader.locs);
            // The game's picture rectangle: the window's width or height, at the display aspect, centered.
            // The widescreen option squeezes the 3D for one target shape (GODHAND_ANAMORPHIC, e.g. 2.389 for 21:9): the view is
            // drawn at that shape, so proportions are right in any window. Without it, the display aspect.
            static const float anamorphic = [] { const char *v = std::getenv("GODHAND_ANAMORPHIC"); return v ? static_cast<float>(std::atof(v)) : 0.0f; }();
            const float aspect = anamorphic > 1.0f ? anamorphic : ps2_host_display::aspect();
            // The whole picture, as large as fits the window, centered (bars where the shapes differ). Nothing is cut off: on a
            // 16:9 screen use the 16:9 widescreen option, which Start-Engine-View.cmd sets.
            // Comparison mode (GODHAND_ENGINE_COMPARE=1): the original picture has the left half of the window, this view the
            // right half, each stretched to its half, so the two can be compared pixel for pixel in one screenshot.
            const bool split = ps2_host_display::hostViewSplit();
            static bool titled = false;
            if (!titled)
            {
                titled = true; // never to be mistaken for the game itself
                SetTraceLogLevel(LOG_WARNING); // raylib writes a line for every texture it makes or frees: slow into a console window
                SetWindowTitle(split ? "Level Die - renderer comparison: original (left), native (right)"
                                     : "Level Die");
            }
            // The owner's widescreen setup is the game's own: the 3D squeezed for one shape (GODHAND_ANAMORPHIC) and the picture
            // stretched over the whole window (PS2X_PCSX2_STRETCH=1). This view follows the same two settings.
            static const bool stretch = [] { const char *v = std::getenv("PS2X_PCSX2_STRETCH"); return v && *v == '1'; }();
            const float pictureWidth = split ? windowWidth * 0.5f : stretch ? windowWidth : std::min(windowWidth, windowHeight * aspect);
            const float pictureHeight = split || stretch ? windowHeight : pictureWidth / aspect;
            const float pictureLeft = split ? windowWidth * 0.5f : (windowWidth - pictureWidth) * 0.5f;
            const float pixels = static_cast<float>(GetRenderWidth()) / windowWidth; // window units to framebuffer pixels
            // The scene is drawn into a picture of its own and that is laid into the window, as the GS draws into its frame
            // (the game's passes over the finished picture will need it). Its size is the picture's place in the window; in
            // comparison mode it is the GS's own picture (512 x 448) times PS2X_GS_SCALE, the size the original half is
            // drawn at before it is stretched, so the two halves are equally sharp and the numbers compare like with like.
            static const int gsScale = [] { const char *v = std::getenv("PS2X_GS_SCALE"); return std::clamp(v ? std::atoi(v) : 1, 1, 8); }();
            // The frame most of the update is drawn into is the one shown, and its rectangle (scissor) is the picture.
            uint32_t sceneFrame = 0u;
            float pictureArea[4] = {1792.0f, 1936.0f, 2304.0f, 2160.0f}; // left, top, right, bottom in GS drawing coordinates
            {
                std::map<uint32_t, uint32_t> perFrame;
                uint32_t most = 0u;
                for (const VuJob &job : *jobs)
                    if (++perFrame[job.state.frame] > most)
                        most = perFrame[job.state.frame], sceneFrame = job.state.frame;
                // The rectangle most of that frame's jobs are cut to. Not the first job's: on the loading screen that is a
                // step of the distance blur with a scissor 32 pixels wide, and the whole picture was drawn as that strip.
                std::map<std::array<float, 4>, uint32_t> perArea;
                uint32_t mostJobs = 0u;
                for (const VuJob &job : *jobs)
                    if (job.state.frame == sceneFrame && job.state.right > job.state.left && job.state.bottom > job.state.top)
                    {
                        const std::array<float, 4> area{job.state.left, job.state.top, job.state.right, job.state.bottom};
                        if (++perArea[area] > mostJobs)
                        {
                            mostJobs = perArea[area];
                            std::copy(area.begin(), area.end(), pictureArea);
                        }
                    }
            }
            const float areaWidth = pictureArea[2] - pictureArea[0], areaHeight = pictureArea[3] - pictureArea[1];
            if (timing && g_countDraws % 60u == 0u) // with GODHAND_ENGINE_TIMING=1: how many jobs go to each GS frame, and how many sample a picture
            {
                std::map<uint32_t, std::array<uint32_t, 2>> perFrame;
                for (const VuJob &job : *jobs)
                    ++perFrame[job.state.frame][job.sourceFrame >= 0 ? 1 : 0];
                for (const auto &[frame, n] : perFrame)
                    std::fprintf(stderr, "[engine-time] frame %03x: %u jobs, %u more that sample a picture%c", frame, n[0], n[1], 10);
            }
            // The resolution scale counts from the PS2's 448 lines also where the game draws a field of 224 (the picture
            // would be half as sharp there). Nothing else follows the size: positions are GS coordinates as floats, and
            // each job's scissor is scaled below.
            static const int largest = [] { int n = 0; glGetIntegerv(0x0D33u, &n); return std::max(n, 2048); }(); // GL_MAX_TEXTURE_SIZE
            const float scale = split ? static_cast<float>(gsScale) : g_viewScale;
            const float scaledLines = split ? areaHeight : std::max(areaHeight, 448.0f);
            const int targetWidth = std::clamp(static_cast<int>(scale > 0.0f ? areaWidth * scale : pictureWidth * pixels), 1, largest);
            const int targetHeight = std::clamp(static_cast<int>(scale > 0.0f ? scaledLines * scale : pictureHeight * pixels), 1, largest);
            // One picture per GS frame the update draws into (by FRAME's address), all the size of the scene's: the scene's
            // own, and the buffers of the game's passes over the finished picture (the glow). They keep their contents
            // between updates, as GS memory does. A batch whose texture is one of these frames samples that picture.
            // shortcut: each has a depth buffer of its own where the GS has one for all; the passes handed on test "always".
            static std::map<uint32_t, RenderTexture2D> targets;
            static int targetsWidth = 0, targetsHeight = 0;
            // HDR (final steps, item 6): the frames hold linear light in 16-bit floats; made again when it is switched.
            const bool hdr = g_viewHdr;
            static bool targetsHdr = false;
            if (targetsWidth != targetWidth || targetsHeight != targetHeight || targetsHdr != hdr)
            {
                for (auto &[frame, old] : targets)
                    UnloadRenderTexture(old);
                targets.clear();
                targetsWidth = targetWidth, targetsHeight = targetHeight, targetsHdr = hdr;
            }
            uint32_t boundFrame = ~0u;
            const auto targetFor = [&](uint32_t frame) -> const RenderTexture2D &
            {
                auto it = targets.find(frame);
                if (it == targets.end())
                {
                    RenderTexture2D created = LoadRenderTexture(targetWidth, targetHeight);
                    if (hdr) // a 16-bit float color picture in place of raylib's 8-bit one
                    {
                        const unsigned int color = rlLoadTexture(nullptr, targetWidth, targetHeight, RL_PIXELFORMAT_UNCOMPRESSED_R16G16B16A16, 1);
                        rlFramebufferAttach(created.id, color, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_TEXTURE2D, 0);
                        rlUnloadTexture(created.texture.id);
                        created.texture.id = color, created.texture.format = PIXELFORMAT_UNCOMPRESSED_R16G16B16A16;
                    }
                    SetTextureFilter(created.texture, TEXTURE_FILTER_BILINEAR);
                    SetTextureWrap(created.texture, TEXTURE_WRAP_CLAMP);
                    // The depth as a texture (24 bits, as the multisampled one) rather than raylib's renderbuffer, so the
                    // post effects that need it (SSAO, outline) can read it. rlUnloadFramebuffer deletes either kind.
                    {
                        using DeleteBuffers = void(__stdcall *)(int, const unsigned int *);
                        static const DeleteBuffers deleteDepth = reinterpret_cast<DeleteBuffers>(wglGetProcAddress("glDeleteRenderbuffers"));
                        unsigned int depth = 0u;
                        glGenTextures(1, &depth);
                        glBindTexture(0x0DE1u, depth);
                        glTexImage2D(0x0DE1u, 0, 0x81A6, targetWidth, targetHeight, 0, 0x1902u, 0x1405u, nullptr); // DEPTH_COMPONENT24
                        glTexParameteri(0x0DE1u, 0x2801u, 0x2600), glTexParameteri(0x0DE1u, 0x2800u, 0x2600);         // nearest
                        glTexParameteri(0x0DE1u, 0x2802u, 0x812F), glTexParameteri(0x0DE1u, 0x2803u, 0x812F);         // clamp
                        glBindTexture(0x0DE1u, 0u);
                        rlFramebufferAttach(created.id, depth, RL_ATTACHMENT_DEPTH, RL_ATTACHMENT_TEXTURE2D, 0);
                        if (deleteDepth && created.depth.id != 0u)
                            deleteDepth(1, &created.depth.id);
                        created.depth = Texture2D{depth, targetWidth, targetHeight, 1, 0};
                    }
                    rlEnableFramebuffer(created.id);
                    rlDisableScissorTest();
                    rlColorMask(true, true, true, true);
                    rlClearColor(0, 0, 0, 0);
                    rlClearScreenBuffers(); // GS memory starts empty
                    it = targets.emplace(frame, created).first;
                    boundFrame = ~0u; // whatever was bound is not any more
                }
                return it->second;
            };
            // MSAA: each frame is drawn into a multisampled buffer of its own (color and depth), and that is resolved into
            // the frame's picture whenever the picture is read: as a texture by one of the game's passes, and for the window.
            using GenBuffers = void(__stdcall *)(int, unsigned int *);
            using BindBuffer = void(__stdcall *)(unsigned int, unsigned int);
            using StoreBuffer = void(__stdcall *)(unsigned int, int, unsigned int, int, int);
            static const GenBuffers genRenderbuffers = reinterpret_cast<GenBuffers>(wglGetProcAddress("glGenRenderbuffers"));
            static const GenBuffers deleteRenderbuffers = reinterpret_cast<GenBuffers>(wglGetProcAddress("glDeleteRenderbuffers"));
            static const BindBuffer bindRenderbuffer = reinterpret_cast<BindBuffer>(wglGetProcAddress("glBindRenderbuffer"));
            static const StoreBuffer storeMultisample = reinterpret_cast<StoreBuffer>(wglGetProcAddress("glRenderbufferStorageMultisample"));
            static const int mostSamples = [] { int n = 0; glGetIntegerv(0x8D57u, &n); return n; }(); // GL_MAX_SAMPLES
            const int samples = genRenderbuffers && deleteRenderbuffers && bindRenderbuffer && storeMultisample && g_viewMsaa >= 2
                                    ? std::min(g_viewMsaa >= 8 ? 8 : g_viewMsaa >= 4 ? 4 : 2, mostSamples) : 0;
            struct Smooth
            {
                unsigned int fbo, color, depth;
                bool changed;
                bool depthChanged; // since the depth was last copied into the frame's own (only for SSAO and outline)
            };
            static std::map<uint32_t, Smooth> smooth;
            static uint32_t statResolves = 0u; // since the last [engine-fps] line
            static int smoothSamples = 0, smoothWidth = 0, smoothHeight = 0;
            static bool smoothHdr = false;
            if (smoothSamples != samples || smoothWidth != targetWidth || smoothHeight != targetHeight || smoothHdr != hdr)
            {
                for (auto &[frame, old] : smooth)
                {
                    rlUnloadFramebuffer(old.fbo); // takes the depth buffer with it
                    deleteRenderbuffers(1, &old.color);
                }
                smooth.clear();
                smoothSamples = samples, smoothWidth = targetWidth, smoothHeight = targetHeight, smoothHdr = hdr;
            }
            const auto bindFrame = [&](uint32_t frame)
            {
                const RenderTexture2D &target = targetFor(frame);
                boundFrame = frame;
                // Only a frame that is, or once was, the scene's (the game swaps two): the others are its passes over the
                // finished picture (whole-screen sprites, no edges of models), and multisampling them only costs. Once
                // multisampled a frame stays so: drawn into directly in between, its two buffers would part ways.
                auto it = smooth.find(frame);
                if (samples == 0 || (frame != sceneFrame && it == smooth.end()))
                    return rlEnableFramebuffer(target.id);
                if (it == smooth.end())
                {
                    Smooth made{rlLoadFramebuffer(), 0u, 0u, false, false};
                    genRenderbuffers(1, &made.color), genRenderbuffers(1, &made.depth);
                    bindRenderbuffer(0x8D41u, made.color), storeMultisample(0x8D41u, samples, hdr ? 0x881Au : 0x8058u, targetWidth, targetHeight); // RGBA16F or RGBA8
                    bindRenderbuffer(0x8D41u, made.depth), storeMultisample(0x8D41u, samples, 0x81A6u, targetWidth, targetHeight); // 24-bit depth
                    bindRenderbuffer(0x8D41u, 0u);
                    rlFramebufferAttach(made.fbo, made.color, RL_ATTACHMENT_COLOR_CHANNEL0, RL_ATTACHMENT_RENDERBUFFER, 0);
                    rlFramebufferAttach(made.fbo, made.depth, RL_ATTACHMENT_DEPTH, RL_ATTACHMENT_RENDERBUFFER, 0);
                    rlEnableFramebuffer(made.fbo);
                    rlDisableScissorTest();
                    rlColorMask(true, true, true, true);
                    rlClearColor(0, 0, 0, 0);
                    rlClearScreenBuffers(); // GS memory starts empty
                    it = smooth.emplace(frame, made).first;
                }
                it->second.changed = it->second.depthChanged = true;
                rlEnableFramebuffer(it->second.fbo);
            };
            // The frame's picture, up to date (and its depth too with `withDepth`). Leaves no frame bound and the scissor
            // off: bind and set again after it.
            const auto pictureOf = [&](uint32_t frame, bool withDepth = false) -> const RenderTexture2D &
            {
                const RenderTexture2D &target = targetFor(frame);
                if (const auto it = smooth.find(frame); withDepth && it != smooth.end() && it->second.depthChanged)
                {
                    it->second.depthChanged = false;
                    rlDisableScissorTest();
                    rlBindFramebuffer(RL_READ_FRAMEBUFFER, it->second.fbo);
                    rlBindFramebuffer(RL_DRAW_FRAMEBUFFER, target.id);
                    rlBlitFramebuffer(0, 0, targetWidth, targetHeight, 0, 0, targetWidth, targetHeight, 0x0100); // GL_DEPTH_BUFFER_BIT
                    boundFrame = ~0u;
                }
                if (const auto it = smooth.find(frame); it != smooth.end() && it->second.changed)
                {
                    it->second.changed = false;
                    ++statResolves;
                    rlDisableScissorTest(); // a blit is cut by the scissor too
                    rlBindFramebuffer(RL_READ_FRAMEBUFFER, it->second.fbo);
                    rlBindFramebuffer(RL_DRAW_FRAMEBUFFER, target.id);
                    rlBlitFramebuffer(0, 0, targetWidth, targetHeight, 0, 0, targetWidth, targetHeight, 0x4000); // GL_COLOR_BUFFER_BIT
                    boundFrame = ~0u;
                }
                return target;
            };
            bindFrame(sceneFrame);
            rlViewport(0, 0, targetWidth, targetHeight);
            const VuJob *previous = nullptr;
            const ::Matrix savedProjection = rlGetMatrixProjection(), savedModelview = rlGetMatrixModelview();
            rlSetMatrixModelview(MatrixIdentity());
            rlEnableDepthTest();
            rlDisableBackfaceCulling();
            // The GS's depth: larger is nearer, an empty buffer is 0, and Z never clips (GL_DEPTH_CLAMP); see the vertex shader.
            rlEnableDepthMask();
            glClearDepth(0.0);
            {
                const uint32_t clearColor = g_clearColor;
                rlDisableScissorTest();
                rlColorMask(true, true, true, true);
                rlClearColor(clearColor & 0xFFu, (clearColor >> 8) & 0xFFu, (clearColor >> 16) & 0xFFu, 0); // the game's clear leaves alpha 0
                rlClearScreenBuffers(); // color and depth
            }
            glEnable(0x864Fu); // GL_DEPTH_CLAMP
            glEnable(0x3000u); // GL_CLIP_DISTANCE0
            // GODHAND_ENGINE_ONLY=<letters> (study): draw only these kinds of job: s stage, c characters, g primitives with
            // depth from the programs' own output and the EE (effects, unread jobs), f flat ones (HUD).
            static const char *const only = std::getenv("GODHAND_ENGINE_ONLY");
            static const bool cycle = [] { const char *v = std::getenv("GODHAND_ENGINE_CYCLE"); return v && *v == '1'; }();
            // GODHAND_ENGINE_FOG_TEST=1 (study): every vertex fully fogged, to see that the fog amount and color reach the shader.
            static const bool fogTest = [] { const char *v = std::getenv("GODHAND_ENGINE_FOG_TEST"); return v && *v == '1'; }();
            const int cyclePhase = cycle ? static_cast<int>(GetTime() / 4.0) % 6 : 0;
            // Every job's triangles are in one of two vertex buffers, filled once when a new update is shown: the skinned
            // jobs' vertices as the game sends them (the vertex shader skins and lights them), all others as the reader
            // left them. Drawing a frame then sends no vertices, only settings and ranges of those buffers. (Until November
            // 17, 2026 the others went through rlgl's batch every frame, about 1,400 small uploads and draws: the graphics
            // driver took 12 to 17 ms over a frame in the Stage 2 alley, measured with glFinish.)
            // A triangle of a strip is kept by the VU1 programs when the sign of its area on the screen matches the winding
            // flag of its last vertex; here the two other corners are swapped when the flag is clear, so every kept triangle
            // turns the same way and the GPU's own face culling drops the rest.
            struct PlainVertex
            {
                float position[3];
                float uv[2];
                uint8_t color[4];
                float fog, depth; // the fog amount (1: none) and the kicked Z (ready-made primitives)
                float old[4];     // position and kicked Z in the update before, for a frame between the two (else the same)
            };
            struct Range
            {
                int first = 0, count = 0;
                int lowestAlpha = 255; // of its vertices; -1: not known (skinned: the vertex shader makes it)
            };
            struct Buffer
            {
                unsigned int array = 0u, buffer = 0u;
                size_t capacity = 0u; // in vertices
            };
            static std::shared_ptr<const std::vector<VuJob>> expanded;
            static std::vector<Range> ranges; // per job, in the buffer of its kind
            static Buffer skinBuffer, plainBuffer;
            if (expanded != jobs)
            {
                // A new update's textures go to the GPU here, before the frame's draw calls. Sent in the middle of them, the
                // first new texture of a frame cost 8-9 ms whatever its size (64 x 64 ones too): the driver first finishes
                // what is queued. (With GODHAND_ENGINE_TEX_DUMP they are made where they are first drawn, as before.)
                static const bool dumping = std::getenv("GODHAND_ENGINE_TEX_DUMP") != nullptr;
                // Replacement textures that finished loading take the place of the game's own once they are sent, about
                // 1 MB an update. Sent at once, a pack texture of 512 x 512 or more made the frame 22 to 24 ms long: the
                // driver waits for the frames queued before it (measured November 18, 2026, in the fight; 68 long frames
                // in 21 seconds). The game's own texture is drawn until then.
                static engine::pack::Loaded streaming;
                static Texture2D streamTexture{};
                static int streamLevel = 0, streamRow = 0;
                static size_t streamOffset = 0u;
                for (size_t budget = 1u << 20; g_viewTextures && budget > 0u;)
                {
                    if (streamTexture.id == 0u)
                    {
                        if (!engine::pack::take(streaming))
                            break;
                        // Sent by the loader thread already: only swapped in.
                        if (streaming.texture != 0u)
                        {
                            const Texture2D sent{streaming.texture, streaming.width, streaming.height, streaming.count, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                            if (const auto it = cache.find(streaming.id); it != cache.end())
                            {
                                retire(it->second.texture);
                                it->second.texture = sent;
                                it->second.lowestAlpha = streaming.lowestAlpha, it->second.filter = 1;
                                ++hitchNew;
                            }
                            else
                                UnloadTexture(sent);
                            continue;
                        }
                        if (cache.find(streaming.id) == cache.end() || streaming.width <= 0 || streaming.height <= 0)
                            continue;
                        streamTexture = newStorage(streaming.width, streaming.height, streaming.count);
                        glBindTexture(0x0DE1u, 0u);
                        streamLevel = 0, streamRow = 0, streamOffset = 0u;
                    }
                    const double textureStart = GetTime();
                    const int w = std::max(1, streaming.width >> streamLevel), h = std::max(1, streaming.height >> streamLevel);
                    const int rows = std::clamp(static_cast<int>(budget / (static_cast<size_t>(w) * 4u)), 1, h - streamRow);
                    const size_t sent = static_cast<size_t>(rows) * w * 4u;
                    // Through a staging buffer: the piece is copied into it, and the card copies it into the texture on its
                    // own. Sent from the program's memory, each piece of about 1 MB held the program 6 to 8 ms, some 20 to
                    // 24 ms (measured November 18, 2026). The buffer is given new memory for each piece (orphaned), so a
                    // piece never waits for the card to finish with the one before.
                    using GenBuffers = void(__stdcall *)(int, unsigned int *);
                    using BindBuffer = void(__stdcall *)(unsigned int, unsigned int);
                    using BufferData = void(__stdcall *)(unsigned int, std::ptrdiff_t, const void *, unsigned int);
                    using MapRange = void *(__stdcall *)(unsigned int, std::ptrdiff_t, std::ptrdiff_t, unsigned int);
                    using Unmap = unsigned char(__stdcall *)(unsigned int);
                    static const GenBuffers genBuffers = reinterpret_cast<GenBuffers>(wglGetProcAddress("glGenBuffers"));
                    static const BindBuffer bindBuffer = reinterpret_cast<BindBuffer>(wglGetProcAddress("glBindBuffer"));
                    static const BufferData bufferData = reinterpret_cast<BufferData>(wglGetProcAddress("glBufferData"));
                    static const MapRange mapRange = reinterpret_cast<MapRange>(wglGetProcAddress("glMapBufferRange"));
                    static const Unmap unmap = reinterpret_cast<Unmap>(wglGetProcAddress("glUnmapBuffer"));
                    static const unsigned int staging = [] { unsigned int b = 0u; if (genBuffers) genBuffers(1, &b); return b; }();
                    const uint8_t *piece = streaming.levels.data() + streamOffset;
                    glBindTexture(0x0DE1u, streamTexture.id);
                    void *mapped = nullptr;
                    if (staging != 0u && bindBuffer && bufferData && mapRange && unmap)
                    {
                        bindBuffer(0x88ECu, staging);                                     // GL_PIXEL_UNPACK_BUFFER
                        bufferData(0x88ECu, static_cast<std::ptrdiff_t>(sent), nullptr, 0x88E0u); // GL_STREAM_DRAW
                        mapped = mapRange(0x88ECu, 0, static_cast<std::ptrdiff_t>(sent), 0x0002u | 0x0008u); // write, invalidate
                        if (mapped)
                            std::memcpy(mapped, piece, sent), piece = nullptr; // the texels then come from the buffer's start
                        if (!mapped || !unmap(0x88ECu))
                            bindBuffer(0x88ECu, 0u), piece = streaming.levels.data() + streamOffset;
                    }
                    sendRows(streamLevel, streamRow, w, rows, piece, true);
                    if (mapped)
                        bindBuffer(0x88ECu, 0u); // every other upload reads the program's memory
                    glBindTexture(0x0DE1u, 0u);
                    streamOffset += sent, streamRow += rows, budget -= std::min(budget, sent);
                    if (streamRow == h)
                        ++streamLevel, streamRow = 0;
                    if (streamLevel == streaming.count)
                    {
                        if (const auto it = cache.find(streaming.id); it != cache.end())
                        {
                            retire(it->second.texture);
                            it->second.texture = streamTexture;
                            it->second.lowestAlpha = streaming.lowestAlpha, it->second.filter = 1;
                        }
                        else
                            UnloadTexture(streamTexture);
                        streamTexture = Texture2D{};
                        ++hitchNew;
                    }
                    hitchTextures += GetTime() - textureStart;
                }
                for (const VuJob &job : *jobs)
                    if (job.texture && !dumping && !job.texture->rgba.empty())
                    {
                        Cached &cached = cache[job.texture->id];
                        if (cached.texture.id == 0u)
                        {
                            const double textureStart = GetTime();
                            cached.texture = loadTexture(job.texture->rgba.data(), static_cast<int>(job.texture->width), static_cast<int>(job.texture->height));
                            cached.lowestAlpha = job.texture->lowestAlpha, cached.lastUsed = drawn;
                            if (g_viewTextures)
                                engine::pack::request(*job.texture);
                            hitchTextures += GetTime() - textureStart, ++hitchNew;
                        }
                        filterTexture(cached); // here too for a setting changed while the game runs
                    }
                const double expandStart = GetTime();
                expanded = jobs;
                static std::vector<SkinVertex> skinTriangles;
                static std::vector<PlainVertex> plainTriangles;
                skinTriangles.clear(), plainTriangles.clear();
                ranges.assign(jobs->size(), Range{});
                for (size_t j = 0; j < jobs->size(); ++j)
                {
                    const VuJob &job = (*jobs)[j];
                    if (const SkinData *skin = job.skin.get())
                    {
                        const std::vector<SkinVertex> &v = skin->vertices;
                        ranges[j].first = static_cast<int>(skinTriangles.size());
                        for (size_t i = 2; i < v.size(); ++i)
                        {
                            if ((v[i].flags & 0x80u) != 0u)
                                continue;
                            const bool winding = (v[i].flags & 1u) != 0u;
                            skinTriangles.push_back(v[i - 2]);
                            skinTriangles.push_back(v[winding ? i - 1 : i]);
                            skinTriangles.push_back(v[winding ? i : i - 1]);
                        }
                        ranges[j].count = static_cast<int>(skinTriangles.size()) - ranges[j].first;
                        ranges[j].lowestAlpha = -1;
                        continue;
                    }
                    const bool list = job.kind == 'g'; // triangle lists; the VU1 jobs are strips with restart flags
                    const float sourceScale[2] = {static_cast<float>(1u << ((job.sourceTex0 >> 26) & 0xFu)) / areaWidth,
                                                  static_cast<float>(1u << ((job.sourceTex0 >> 30) & 0xFu)) / areaHeight};
                    // Ready-made primitives that continue a job of the update before: each vertex with where it was.
                    const VuJob *old = list && continues && from[j] >= 0 ? &(*before)[static_cast<size_t>(from[j])] : nullptr;
                    ranges[j].first = static_cast<int>(plainTriangles.size());
                    for (size_t i = 2; i < job.vertices.size(); i += list ? 3 : 1)
                    {
                        if (!list && (job.vertices[i].flags & 0x8000u)) // no triangle ends here
                            continue;
                        const bool swap = !list && (job.vertices[i].flags & 1u) == 0u;
                        for (const size_t k : {i - 2, swap ? i : i - 1, swap ? i - 1 : i})
                        {
                            const VuVertex &v = job.vertices[k], &o = old ? old->vertices[k] : v;
                            PlainVertex out;
                            out.position[0] = v.x, out.position[1] = v.y, out.position[2] = v.z;
                            out.uv[0] = job.sourceFrame >= 0 ? v.u * sourceScale[0] : v.u;
                            out.uv[1] = job.sourceFrame >= 0 ? 1.0f - v.v * sourceScale[1] : v.v;
                            for (int c = 0; c < 3; ++c)
                                out.color[c] = static_cast<uint8_t>(std::min(255.0f, v.color[c] * v.light));
                            out.color[3] = static_cast<uint8_t>(v.color[3]);
                            ranges[j].lowestAlpha = std::min<int>(ranges[j].lowestAlpha, out.color[3]);
                            out.fog = fogTest ? 0.0f : job.state.fog ? v.fog / 255.0f : 1.0f;
                            out.depth = v.depth;
                            out.old[0] = o.x, out.old[1] = o.y, out.old[2] = o.z, out.old[3] = o.depth;
                            plainTriangles.push_back(out);
                        }
                    }
                    ranges[j].count = static_cast<int>(plainTriangles.size()) - ranges[j].first;
                }
                const auto fill = [](Buffer &into, const void *data, size_t count, int stride, bool skinned)
                {
                    if (count > into.capacity)
                    {
                        if (into.buffer != 0u)
                            rlUnloadVertexBuffer(into.buffer);
                        if (into.array != 0u)
                            rlUnloadVertexArray(into.array);
                        // Room for a heavy fight from the start (15 MB): making a larger buffer in the middle of one took 7 ms.
                        into.capacity = std::max<size_t>(count + count / 2u + 4096u, 300000u);
                        into.array = rlLoadVertexArray();
                        rlEnableVertexArray(into.array);
                        into.buffer = rlLoadVertexBuffer(nullptr, static_cast<int>(into.capacity) * stride, true);
                        // position, texture coordinates and color where raylib's shaders have them (0, 1, 3)
                        rlSetVertexAttribute(0u, 3, RL_FLOAT, false, stride, 0), rlEnableVertexAttribute(0u);
                        rlSetVertexAttribute(1u, 2, RL_FLOAT, false, stride, 12), rlEnableVertexAttribute(1u);
                        rlSetVertexAttribute(3u, 4, RL_UNSIGNED_BYTE, true, stride, 20), rlEnableVertexAttribute(3u);
                        if (skinned) // bones, weights, normal
                        {
                            rlSetVertexAttribute(9u, 4, RL_UNSIGNED_BYTE, false, stride, 24), rlEnableVertexAttribute(9u);
                            rlSetVertexAttribute(10u, 4, RL_UNSIGNED_BYTE, false, stride, 28), rlEnableVertexAttribute(10u);
                            rlSetVertexAttribute(11u, 3, 0x1400 /* GL_BYTE */, false, stride, 32), rlEnableVertexAttribute(11u);
                        }
                        else // fog amount and kicked Z, then the place in the update before
                        {
                            rlSetVertexAttribute(13u, 2, RL_FLOAT, false, stride, 24), rlEnableVertexAttribute(13u);
                            rlSetVertexAttribute(12u, 4, RL_FLOAT, false, stride, 32), rlEnableVertexAttribute(12u);
                        }
                        rlDisableVertexArray();
                    }
                    if (count != 0u)
                        rlUpdateVertexBuffer(into.buffer, data, static_cast<int>(count) * stride, 0);
                };
                fill(skinBuffer, skinTriangles.data(), skinTriangles.size(), static_cast<int>(sizeof(SkinVertex)), true);
                fill(plainBuffer, plainTriangles.data(), plainTriangles.size(), static_cast<int>(sizeof(PlainVertex)), false);
                hitchExpand += GetTime() - expandStart;
            }
            // This frame's place between the two updates: each job's matrices as they are drawn, and the job it continues.
            struct Pose
            {
                Matrix toScreen, clip;
                const VuJob *old = nullptr;
            };
            static std::vector<Pose> poses;
            poses.resize(jobs->size());
            for (size_t j = 0; j < jobs->size(); ++j)
            {
                const VuJob &job = (*jobs)[j];
                Pose &pose = poses[j];
                pose.old = part < 1.0f && from[j] >= 0 ? &(*before)[static_cast<size_t>(from[j])] : nullptr;
                pose.toScreen = job.toScreen, pose.clip = job.clip;
                if (const VuJob *moved = part < 1.0f && matrixFrom[j] >= 0 ? &(*before)[static_cast<size_t>(matrixFrom[j])] : nullptr)
                    for (size_t i = 0; i < 16u; ++i)
                    {
                        pose.toScreen[i] = moved->toScreen[i] + (job.toScreen[i] - moved->toScreen[i]) * part;
                        pose.clip[i] = moved->clip[i] + (job.clip[i] - moved->clip[i]) * part;
                    }
            }
            // GODHAND_ENGINE_SHADOW_STUDY=1 (study, final steps item 7): once a second, whether the stage's jobs share one
            // to-screen matrix (the camera's), the camera that matrix has, and where the stage's vertices lie.
            if (static const bool shadowStudy = [] { const char *v = std::getenv("GODHAND_ENGINE_SHADOW_STUDY"); return v && *v == '1'; }(); shadowStudy)
            {
                static double lastStudy = 0.0;
                if (GetTime() - lastStudy >= 1.0)
                {
                    lastStudy = GetTime();
                    std::map<std::vector<float>, size_t> kinds;
                    size_t stage = 0u;
                    for (const VuJob &job : *jobs)
                        if (job.kind == 's')
                            ++stage, ++kinds[std::vector<float>(job.toScreen.begin(), job.toScreen.end())];
                    if (!kinds.empty())
                    {
                        const auto most = std::max_element(kinds.begin(), kinds.end(), [](const auto &a, const auto &b) { return a.second < b.second; });
                        const std::vector<float> &m = most->first; // column-major: m[c * 4 + r]
                        const auto row = [&](int r) { return Vector3{m[r], m[4 + r], m[8 + r]}; };
                        const Vector3 f = Vector3Normalize(row(3)), x = row(0), y = row(1);
                        Vector3 up = Vector3Subtract(y, Vector3Scale(f, Vector3DotProduct(y, f)));
                        up = Vector3Normalize(up);
                        // The camera: where w, and x and y less their screen centre times w, are all 0.
                        const float cx = m[12] / std::max(m[15], 1e-6f), cy = m[13] / std::max(m[15], 1e-6f);
                        (void)cx, (void)cy;
                        float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, wSum = 0.0f;
                        size_t n = 0u;
                        for (const VuJob &job : *jobs)
                            if (job.kind == 's' && std::equal(job.toScreen.begin(), job.toScreen.end(), m.begin()))
                                for (const VuVertex &v : job.vertices)
                                {
                                    const float p[3] = {v.x, v.y, v.z};
                                    for (int k = 0; k < 3; ++k)
                                        lo[k] = std::min(lo[k], p[k]), hi[k] = std::max(hi[k], p[k]);
                                    wSum += m[3] * v.x + m[7] * v.y + m[11] * v.z + m[15], ++n;
                                }
                        size_t skinnedAll = 0u, skinnedSame = 0u;
                        for (const VuJob &job : *jobs)
                            if (job.kind == 'c')
                                ++skinnedAll, skinnedSame += std::equal(job.toScreen.begin(), job.toScreen.end(), m.begin()) ? 1u : 0u;
                        std::fprintf(stderr, "[engine-shadow] %.0f s: %zu stage jobs, %zu to-screen matrices (most: %zu); characters %zu, %zu with it;"
                                             " forward %.2f %.2f %.2f, up %.2f %.2f %.2f;"
                                             " stage x %.0f..%.0f y %.0f..%.0f z %.0f..%.0f, mean w %.1f; w row %.3f %.3f %.3f %.1f%c",
                                     lastStudy, stage, kinds.size(), most->second, skinnedAll, skinnedSame, f.x, f.y, f.z, up.x, up.y, up.z, lo[0], hi[0], lo[1],
                                     hi[1], lo[2], hi[2], n ? wSum / n : 0.0f, m[3], m[7], m[11], m[15], 10);
                    }
                }
            }
            // What the shader has now: a setting is sent only when it changes (most stay the same from job to job). Every
            // frame starts over.
            static std::vector<std::vector<uint8_t>> sentUniforms; // by location
            for (std::vector<uint8_t> &sent : sentUniforms)
                sent.clear();
            const auto uniform = [&](int location, const void *value, int type, int count = 1)
            {
                if (location < 0)
                    return;
                const size_t size = static_cast<size_t>(type % 4 + 1) * 4u * static_cast<size_t>(count); // FLOAT..VEC4, INT..IVEC4
                if (sentUniforms.size() <= static_cast<size_t>(location))
                    sentUniforms.resize(static_cast<size_t>(location) + 1u);
                std::vector<uint8_t> &sent = sentUniforms[static_cast<size_t>(location)];
                if (sent.size() == size && std::memcmp(sent.data(), value, size) == 0)
                    return;
                sent.assign(static_cast<const uint8_t *>(value), static_cast<const uint8_t *>(value) + size);
                rlSetUniform(location, value, type, count);
            };
            ::Matrix sentMatrices[2];
            bool haveMatrices[2] = {false, false};
            const auto uniformMatrix = [&](int which, int location, const ::Matrix &value) // 0: to the screen, 1: the clip volume
            {
                if (haveMatrices[which] && std::memcmp(&sentMatrices[which], &value, sizeof(value)) == 0)
                    return;
                sentMatrices[which] = value, haveMatrices[which] = true;
                rlSetUniformMatrix(location, value);
            };
            rlEnableShader(shader.id);
            rlActiveTextureSlot(0);
            uniform(partLocation, &part, SHADER_UNIFORM_FLOAT);
            const void *sentBones = nullptr, *sentOldBones = nullptr; // the bone matrices the shader has now (this frame)
            // What a pixel may write: FBMSK and ZMSK, and for a pixel that fails the alpha test what AFAIL leaves of that
            // (1 FB_ONLY: color, no depth; 2 ZB_ONLY: depth, no color; 3 RGB_ONLY: color without alpha, no depth). The
            // stage's TEST 0x517FD is "alpha above 0x7F, else FB_ONLY": the see-through parts of a mesh are drawn but do
            // not hide what comes after them. Writing their depth hid the fire clouds behind the flame cards of the Stage 2
            // opening cutscene.
            const auto writeMasks = [&](const engine::DrawState &state, uint32_t failing)
            {
                const uint32_t mask = state.frameMask;
                const bool color = failing != 2u;
                rlColorMask(color && (mask & 0xFFu) != 0xFFu, color && (mask & 0xFF00u) != 0xFF00u, color && (mask & 0xFF0000u) != 0xFF0000u,
                            color && failing != 3u && (mask >> 24) != 0xFFu);
                if (state.depthWrite && failing != 1u && failing != 3u)
                    rlEnableDepthMask();
                else
                    rlDisableDepthMask();
            };
            // Consecutive jobs of one state are a group. When its alpha test can fail and AFAIL writes something, the group
            // is drawn a second time for the failing pixels.
            std::vector<const VuJob *> group;
            uint32_t secondPass = 0u; // AFAIL of the group's failing pixels, 0 = no second pass
            int groupTexelAlpha = -1; // the lowest alpha of the group's texture; -1: not known
            // The group's jobs follow each other in their buffer: one draw call for each unbroken run of them.
            const auto drawGroup = [&]
            {
                if (group.empty())
                    return;
                rlEnableVertexArray(group.front()->skin ? skinBuffer.array : plainBuffer.array);
                int first = 0, count = 0;
                for (const VuJob *queued : group)
                {
                    const Range &range = ranges[static_cast<size_t>(queued - jobs->data())];
                    if (range.count == 0)
                        continue;
                    if (count != 0 && range.first == first + count)
                    {
                        count += range.count;
                        continue;
                    }
                    if (count != 0)
                        rlDrawVertexArray(first, count), ++statCalls;
                    first = range.first, count = range.count;
                }
                if (count != 0)
                    rlDrawVertexArray(first, count), ++statCalls;
                rlDisableVertexArray();
            };
            // The second pass draws nothing when no pixel of the group can fail: the lowest alpha a pixel can have (the
            // texture's lowest texel and the jobs' lowest vertex alpha, through the texture function as the shader has it)
            // passes a test that lets every higher value through too. Most of the stage is drawn with "alpha above 0x7F,
            // else color only" and textures without see-through texels: it was 280 of 650 draw calls a frame in a fight,
            // each over the same pixels again.
            const auto noneCanFail = [&]
            {
                const VuJob &job = *group.front();
                const uint32_t atst = (job.state.test >> 1) & 7u;
                if ((atst != 5u && atst != 6u) || groupTexelAlpha < 0)
                    return false;
                int vertexAlpha = 255;
                for (const VuJob *queued : group)
                    vertexAlpha = std::min(vertexAlpha, ranges[static_cast<size_t>(queued - jobs->data())].lowestAlpha);
                if (vertexAlpha < 0)
                    return false;
                const bool textured = job.texture != nullptr;
                const uint64_t tex0 = textured ? job.texture->tex0 : 0u;
                const uint32_t tfx = textured ? static_cast<uint32_t>((tex0 >> 35) & 3u) : 0u, tcc = textured ? static_cast<uint32_t>((tex0 >> 34) & 1u) : 1u;
                const int lowest = tcc == 0u ? vertexAlpha : tfx == 0u ? std::min(groupTexelAlpha * vertexAlpha / 128, 255) : tfx == 2u ? std::min(groupTexelAlpha + vertexAlpha, 255) : groupTexelAlpha;
                const int reference = static_cast<int>((job.state.test >> 4) & 0xFFu);
                return atst == 5u ? lowest >= reference : lowest > reference;
            };
            const auto closeGroup = [&]
            {
                statGroups += group.empty() ? 0u : 1u;
                drawGroup();
                // GODHAND_ENGINE_SECOND_PASS=1 (study): always draw it, as before.
                static const bool always = [] { const char *v = std::getenv("GODHAND_ENGINE_SECOND_PASS"); return v && *v == '1'; }();
                if (secondPass != 0u && !group.empty() && (always || !noneCanFail()))
                {
                    const int failing = 2;
                    uniform(alphaPartLocation, &failing, SHADER_UNIFORM_INT);
                    writeMasks(group.front()->state, secondPass);
                    drawGroup();
                }
                group.clear();
            };
            // Skinned jobs go together when their bones and lighting are the same too (the batches of one model).
            const auto sameSkin = [](const SkinData *a, const SkinData *b)
            {
                return a == b || (a && b && a->bones == b->bones && std::memcmp(a->lightDirection, b->lightDirection, 37u * sizeof(float)) == 0);
            };
            // Shadows (final steps, item 7; [NativeRenderer] Shadows, ShadowSize). Every job ends up in the camera's clip
            // space (the to-screen matrix most of the stage's jobs share, measured November 18, 2026: 126 of about 500), so
            // one matrix a frame takes any point back into the world and on into the light's view, characters included.
            // The light: one sun from above, a little to the side (+Y is up in God Hand's world, about a meter a unit); its
            // view is 60 units across around a point 20 ahead of the camera, snapped to its texels so shadows do not crawl.
            // shortcut: a fixed sun for every stage; the game's own lights are per character. A key when a stage needs one.
            const float shadowStrength = std::clamp(g_viewShadows, 0.0f, 1.0f);
            const int shadowSize = std::clamp(g_viewShadowSize, 256, std::min(8192, largest));
            static unsigned int shadowFbo = 0u, shadowDepth = 0u;
            static int shadowMade = 0;
            bool shadowReady = false;
            float shadowMatrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            if (shadowStrength > 0.0f)
            {
                static const void *cameraOf = nullptr;
                static size_t cameraJob = ~size_t{0};
                if (cameraOf != jobs.get())
                {
                    std::map<std::vector<float>, std::pair<size_t, size_t>> kinds; // matrix: (jobs with it, the first)
                    for (size_t j = 0; j < jobs->size(); ++j)
                        if ((*jobs)[j].kind == 's')
                        {
                            auto &entry = kinds[std::vector<float>((*jobs)[j].toScreen.begin(), (*jobs)[j].toScreen.end())];
                            entry.second = entry.first++ == 0u ? j : entry.second;
                        }
                    cameraJob = ~size_t{0};
                    size_t most = 0u;
                    for (const auto &[matrix, entry] : kinds)
                        if (entry.first > most)
                            most = entry.first, cameraJob = entry.second;
                    cameraOf = jobs.get();
                }
                if (cameraJob < jobs->size())
                {
                    if (shadowMade != shadowSize)
                    {
                        if (shadowFbo != 0u)
                            rlUnloadFramebuffer(shadowFbo); // takes the depth texture with it
                        shadowFbo = rlLoadFramebuffer();
                        glGenTextures(1, &shadowDepth);
                        glBindTexture(0x0DE1u, shadowDepth);
                        glTexImage2D(0x0DE1u, 0, 0x81A6, shadowSize, shadowSize, 0, 0x1902u, 0x1405u, nullptr); // DEPTH_COMPONENT24
                        glTexParameteri(0x0DE1u, 0x2801u, 0x2601), glTexParameteri(0x0DE1u, 0x2800u, 0x2601); // linear: a 2 x 2 compare
                        glTexParameteri(0x0DE1u, 0x2802u, 0x812F), glTexParameteri(0x0DE1u, 0x2803u, 0x812F); // clamp
                        glTexParameteri(0x0DE1u, 0x884Cu, 0x884E), glTexParameteri(0x0DE1u, 0x884Du, 0x0203); // compare, LEQUAL
                        glBindTexture(0x0DE1u, 0u);
                        rlFramebufferAttach(shadowFbo, shadowDepth, RL_ATTACHMENT_DEPTH, RL_ATTACHMENT_TEXTURE2D, 0);
                        rlEnableFramebuffer(shadowFbo);
                        glDrawBuffer(0u), glReadBuffer(0u); // depth only
                        rlDisableFramebuffer();
                        boundFrame = ~0u;
                        shadowMade = shadowSize;
                    }
                    // The camera's clip matrix, made as each job's is below (column-major: m[c * 4 + r]).
                    const Matrix &m = poses[cameraJob].toScreen;
                    const float offsetX = static_cast<float>(targetWidth) == areaWidth ? 0.5f : -0.25f;
                    const float offsetY = static_cast<float>(targetHeight) == areaHeight ? 0.5f : -0.25f;
                    const float centerX = (pictureArea[0] + pictureArea[2]) * 0.5f - offsetX, centerY = (pictureArea[1] + pictureArea[3]) * 0.5f - offsetY;
                    float camera[16];
                    for (int c = 0; c < 4; ++c)
                    {
                        const float x = m[c * 4], y = m[c * 4 + 1], w = m[c * 4 + 3];
                        camera[c * 4] = (x - centerX * w) / (areaWidth * 0.5f);
                        camera[c * 4 + 1] = -(y - centerY * w) / (areaHeight * 0.5f);
                        camera[c * 4 + 2] = m[c * 4 + 2];
                        camera[c * 4 + 3] = w;
                    }
                    float back[16];
                    if (invert4(camera, back))
                    {
                        // The eye: what the clip space's (0, 0, 1, 0) comes back to; ahead: the w row.
                        const float e[4] = {back[8], back[9], back[10], back[11]};
                        const Vector3 eye = std::abs(e[3]) > 1e-9f ? Vector3{e[0] / e[3], e[1] / e[3], e[2] / e[3]} : Vector3{0.0f, 0.0f, 0.0f};
                        const Vector3 ahead = Vector3Normalize(Vector3{m[3], m[7], m[11]});
                        const Vector3 focus = Vector3Add(eye, Vector3Scale(ahead, 20.0f));
                        const Vector3 toLight = Vector3Normalize(Vector3{0.35f, 1.0f, 0.25f});
                        float view[16], box[16], light[16];
                        lookAt4(Vector3Scale(toLight, 1000.0f), Vector3{0.0f, 0.0f, 0.0f}, Vector3{0.0f, 0.0f, 1.0f}, view);
                        const float fx = view[0] * focus.x + view[4] * focus.y + view[8] * focus.z + view[12];
                        const float fy = view[1] * focus.x + view[5] * focus.y + view[9] * focus.z + view[13];
                        const float fz = view[2] * focus.x + view[6] * focus.y + view[10] * focus.z + view[14];
                        const float reach = 30.0f, texel = 2.0f * reach / static_cast<float>(shadowSize);
                        const float sx = std::round(fx / texel) * texel, sy = std::round(fy / texel) * texel;
                        ortho4(sx - reach, sx + reach, sy - reach, sy + reach, -fz - 80.0f, -fz + 80.0f, box);
                        multiply4(box, view, light);
                        multiply4(light, back, shadowMatrix);
                        shadowReady = true;
                        static double lastLog = 0.0;
                        if (static const bool log = std::getenv("GODHAND_ENGINE_SHADOW_STUDY") != nullptr; log && GetTime() - lastLog >= 1.0)
                        {
                            lastLog = GetTime();
                            // A stage vertex of the camera job, through the job's own clip matrix and then the shadow matrix.
                            float probe[4] = {0.0f, 0.0f, 0.0f, 0.0f}, lightSpace[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                            if (!(*jobs)[cameraJob].vertices.empty())
                            {
                                const VuVertex &v = (*jobs)[cameraJob].vertices.front();
                                for (int r = 0; r < 4; ++r)
                                    probe[r] = camera[r] * v.x + camera[4 + r] * v.y + camera[8 + r] * v.z + camera[12 + r];
                                for (int r = 0; r < 4; ++r)
                                    lightSpace[r] = shadowMatrix[r] * probe[0] + shadowMatrix[4 + r] * probe[1] + shadowMatrix[8 + r] * probe[2] + shadowMatrix[12 + r] * probe[3];
                            }
                            std::fprintf(stderr, "[engine-shadow] %.0f s: eye %.1f %.1f %.1f, ahead %.2f %.2f %.2f, focus %.1f %.1f %.1f; a stage vertex in the light: %.3f %.3f %.3f w %.3f%c",
                                         lastLog, eye.x, eye.y, eye.z, ahead.x, ahead.y, ahead.z, focus.x, focus.y, focus.z, lightSpace[0], lightSpace[1], lightSpace[2],
                                         lightSpace[3], 10);
                        }
                    }
                }
            }
            {
                ::Matrix toLight;
                std::memcpy(&toLight, shadowMatrix, sizeof(shadowMatrix)); // column-major, as the to-screen matrix above
                toLight = MatrixTranspose(toLight);
                rlSetUniformMatrix(shadowMatrixLocation, toLight);
            }
            for (int lightPass = shadowReady ? 1 : 0; lightPass >= 0; --lightPass)
            {
                const int passValue = lightPass;
                uniform(shadowPassLocation, &passValue, SHADER_UNIFORM_INT);
                const float strength = shadowReady ? shadowStrength : 0.0f, texelSize = 1.0f / static_cast<float>(shadowSize);
                uniform(shadowStrengthLocation, &strength, SHADER_UNIFORM_FLOAT);
                uniform(shadowTexelLocation, &texelSize, SHADER_UNIFORM_FLOAT);
                static const int shadowDebug = [] { const char *v = std::getenv("GODHAND_ENGINE_SHADOW_STUDY"); return v && *v == '2' ? 1 : 0; }();
                uniform(shadowDebugLocation, &shadowDebug, SHADER_UNIFORM_INT);
                previous = nullptr;
                if (lightPass)
                {
                    rlEnableFramebuffer(shadowFbo);
                    boundFrame = ~0u;
                    rlViewport(0, 0, shadowSize, shadowSize);
                    rlDisableScissorTest();
                    rlEnableDepthMask();
                    glClearDepth(1.0), glClear(0x0100u), glClearDepth(0.0); // the light's depth: nearer is smaller
                    glEnable(0x8037u), glPolygonOffset(2.0f, 4.0f);         // GL_POLYGON_OFFSET_FILL: less shadow on lit faces
                    // No depth clamp for the light: the sky around the stage lies above the light's near end, and clamped
                    // onto it, it covered the whole light's picture at depth 0 (everything was in shadow).
                    glDisable(0x864Fu);
                }
                else if (shadowReady)
                {
                    rlActiveTextureSlot(8);
                    glBindTexture(0x0DE1u, shadowDepth);
                    rlActiveTextureSlot(0);
                }
                // A picture sampled before anything is drawn into it this update holds the frame before (the afterimage reads
                // the display frame). It changes once per update, not once per drawn frame: in-between frames fed the
                // afterimage back twice and the flash went white.
                // shortcut: every write into such a frame waits for the next update, also one a later pass of the same update
                // would read; none seen. Split by job if the distance blur's alpha steps through the display frame are drawn.
                static const void *fedUpdate = nullptr;
                const bool firstDrawOfUpdate = fedUpdate != jobs->data();
                bool written[512] = {}, carried[512] = {};
                for (const VuJob &job : *jobs)
                {
                    if (job.sourceFrame >= 0 && !written[job.sourceFrame & 511])
                        carried[job.sourceFrame & 511] = true;
                    written[job.state.frame & 511u] = true;
                }
                if (!lightPass)
                    fedUpdate = jobs->data();
                for (const VuJob &job : *jobs)
                {
                    if (only && *only && !std::strchr(only, job.kind == 'g' ? (job.flat ? 'f' : 'g') : job.kind))
                        continue;
                    if (!lightPass && !firstDrawOfUpdate && carried[job.state.frame & 511u])
                        continue;
                    // The light's pass: the stage and the characters where they write depth (their PRIM has blending on even where they
                    // are solid: with it, no job was taken), not effects or the HUD.
                    if (lightPass && !((job.kind == 's' || job.kind == 'c') && job.state.depthWrite))
                        continue;
                    // GODHAND_ENGINE_CYCLE=1 (study): every 4 seconds another part of the picture, in step with the comparison
                    // screenshots: everything, the stage program's jobs, then each character program's, then ready-made primitives.
                    if (cyclePhase == 1 ? job.kind != 's' : cyclePhase == 2 ? job.image != 0x2CFD7F04D22A4C7Full || job.kind != 'c'
                                        : cyclePhase == 3 ? job.image != 0x4DFEF01657B65F6Aull || job.kind != 'c'
                                        : cyclePhase == 4 ? job.image != kImageHighlight || job.kind != 'c' : cyclePhase == 5 ? job.kind != 'g' : false)
                        continue;
                    // Consecutive jobs with the same matrix, texture and blending (the pieces of one mesh) go to the GPU together.
                    const Pose &pose = poses[static_cast<size_t>(&job - jobs->data())];
                    const Pose *previousPose = previous ? &poses[static_cast<size_t>(previous - jobs->data())] : nullptr;
                    const bool sameState = previous && previous->kind == job.kind && sameSkin(previous->skin.get(), job.skin.get()) &&
                                           sameSkin(previousPose->old ? previousPose->old->skin.get() : nullptr, pose.old ? pose.old->skin.get() : nullptr) &&
                                           previous->texture == job.texture &&
                                           previous->flat == job.flat && previous->sourceFrame == job.sourceFrame &&
                                           previous->sourceTex0 == job.sourceTex0 &&
                                           std::memcmp(&previous->state, &job.state, sizeof(job.state)) == 0 &&
                                           std::memcmp(previousPose->toScreen.data(), pose.toScreen.data(), sizeof(pose.toScreen)) == 0 &&
                                           previous->hasClip == job.hasClip && std::memcmp(previousPose->clip.data(), pose.clip.data(), sizeof(pose.clip)) == 0;
                    if (!sameState)
                    {
                        closeGroup();
                        // The picture this job samples (if any) and the one it is drawn into.
                        const RenderTexture2D *source = job.sourceFrame >= 0 ? &pictureOf(static_cast<uint32_t>(job.sourceFrame)) : nullptr;
                        if (!lightPass && boundFrame != job.state.frame)
                        {
                            bindFrame(job.state.frame);
                            rlViewport(0, 0, targetWidth, targetHeight);
                        }
                        // GS screen coordinates to clip space: the scene's rectangle (its scissor: 512 wide around 2048, 224 lines
                        // in field mode and 448 in the 60 FPS frame mode) fills the picture, and each job is cut to its own scissor.
                        // A fixed 224 drew the 60 FPS picture at twice its height (found by the comparison mode).
                        const engine::DrawState &area = job.state;
                        const bool known = area.right > area.left && area.bottom > area.top;
                        if (known && !lightPass)
                        {
                            const float perPixelX = targetWidth / areaWidth, perPixelY = targetHeight / areaHeight;
                            rlEnableScissorTest();
                            rlScissor(static_cast<int>(std::lround((area.left - pictureArea[0]) * perPixelX)), static_cast<int>(std::lround((pictureArea[3] - area.bottom) * perPixelY)),
                                      static_cast<int>(std::lround((area.right - area.left) * perPixelX)), static_cast<int>(std::lround((area.bottom - area.top) * perPixelY)));
                        }
                        else
                            rlDisableScissorTest();
                        // Where a GS coordinate lands inside a pixel. Measured against the original picture on November 17, 2026
                        // (Stage 2 alley, both halves at 512 x 448): a quarter of a GS pixel left and up gives the lowest error, 1.25
                        // of 255; none gives 3.3, an eighth 2.0, three eighths 1.6, half a pixel right and down 6.0. Why a quarter is
                        // not known yet (the GS samples a pixel at its corner and the GPU at its middle, which alone would be half a
                        // pixel the other way; the game's copy to the display frame and how the original is presented come on top).
                        // A job that samples one of the GS's own pictures is placed as the GS places it (half a pixel right and down:
                        // the GPU's sample in the middle of a pixel then reads what the GS's at the corner does), so a pass over a
                        // picture reads the texels the game means.
                        // GODHAND_ENGINE_PIXEL_OFFSET=<x>,<y> (study): another move, in GS pixels, right and down.
                        // At the PS2's own size (resolution scale 1) it is the GS's placement instead, half a pixel right and down:
                        // measured November 17, 2026 with each half shown pixel for pixel, 2.6 of 255 against 5.3 with none and
                        // 6.4 with the quarter (at twice the size the quarter gives 1.16, none 3.8, an eighth 2.7).
                        static const std::array<float, 2> studyOffset = []
                        {
                            std::array<float, 2> offset{NAN, NAN};
                            if (const char *v = std::getenv("GODHAND_ENGINE_PIXEL_OFFSET"))
                                std::sscanf(v, "%f,%f", &offset[0], &offset[1]);
                            return offset;
                        }();
                        const std::array<float, 2> pixelOffset{
                            !std::isnan(studyOffset[0]) ? studyOffset[0] : static_cast<float>(targetWidth) == areaWidth ? 0.5f : -0.25f,
                            !std::isnan(studyOffset[1]) ? studyOffset[1] : static_cast<float>(targetHeight) == areaHeight ? 0.5f : -0.25f};
                        const float centerX = (pictureArea[0] + pictureArea[2]) * 0.5f - (source ? 0.5f : pixelOffset[0]);
                        const float centerY = (pictureArea[1] + pictureArea[3]) * 0.5f - (source ? 0.5f : pixelOffset[1]);
                        const float halfWidth = areaWidth * 0.5f, halfHeight = areaHeight * 0.5f;
                        const Matrix &m = pose.toScreen;
                        float clip[16];
                        for (int c = 0; c < 4; ++c)
                        {
                            const float x = m[c * 4], y = m[c * 4 + 1], w = m[c * 4 + 3];
                            clip[c * 4] = (x - centerX * w) / halfWidth;
                            clip[c * 4 + 1] = -(y - centerY * w) / halfHeight;
                            clip[c * 4 + 2] = m[c * 4 + 2]; // the GS's Z times w; the vertex shader makes the depth of it
                            clip[c * 4 + 3] = w;
                        }
                        ::Matrix projection;
                        std::memcpy(&projection, clip, sizeof(clip)); // column-major, like sceVu0
                        projection = MatrixTranspose(projection);     // raylib's struct lists rows
                        uniformMatrix(0, shader.locs[SHADER_LOC_MATRIX_MVP], projection);
                        unsigned int textureId = source ? source->texture.id : plain.id;
                        groupTexelAlpha = source ? -1 : 0x80; // one of the GS's own pictures: not known; no texture: the plain texel
                        if (job.texture)
                        {
                            Cached &cached = cache[job.texture->id];
                            if (cached.texture.id == 0u)
                            {
                                const double textureStart = GetTime();
                                engine::DecodedTexture decoded;
                                engine::decode(*job.texture, decoded);
                                // GODHAND_ENGINE_TEX_DUMP=<folder> (study): every texture as decoded, once, as a BMP named by its TEX0
                                // (address, format) and size, to look at what the view textures with.
                                static const char *const dumpFolder = std::getenv("GODHAND_ENGINE_TEX_DUMP");
                                if (dumpFolder && *dumpFolder && decoded.width != 0u && decoded.height != 0u)
                                {
                                    const uint64_t tex0 = job.texture->tex0;
                                    char name[512];
                                    std::snprintf(name, sizeof(name), "%s/tex_%04x_psm%02x_%ux%u_%c_%016llx.bmp", dumpFolder, static_cast<unsigned>(tex0 & 0x3FFFu),
                                                  static_cast<unsigned>((tex0 >> 20) & 0x3Fu), decoded.width, decoded.height, job.kind,
                                                  static_cast<unsigned long long>(job.texture->id));
                                    if (FILE *file = std::fopen(name, "wb"))
                                    {
                                        const uint32_t size = decoded.width * decoded.height * 4u;
                                        uint8_t header[54] = {'B', 'M'};
                                        const auto put = [&](int at, uint32_t value) { std::memcpy(header + at, &value, 4u); };
                                        put(2, 54u + size), put(10, 54u), put(14, 40u), put(18, decoded.width), put(22, 0u - decoded.height); // top-down
                                        header[26] = 1, header[28] = 32;
                                        put(34, size);
                                        std::fwrite(header, 1, sizeof(header), file);
                                        std::vector<uint8_t> bgra(size);
                                        for (uint32_t i = 0; i < size; i += 4u) // alpha doubled for viewing (0x80 = opaque)
                                            bgra[i] = decoded.rgba[i + 2], bgra[i + 1] = decoded.rgba[i + 1], bgra[i + 2] = decoded.rgba[i],
                                            bgra[i + 3] = static_cast<uint8_t>(std::min(255, decoded.rgba[i + 3] * 2));
                                        std::fwrite(bgra.data(), 1, bgra.size(), file);
                                        std::fclose(file);
                                    }
                                }
                                cached.texture = loadTexture(decoded.rgba.data(), static_cast<int>(decoded.width), static_cast<int>(decoded.height));
                                cached.lowestAlpha = job.texture->lowestAlpha;
                                filterTexture(cached);
                                hitchTextures += GetTime() - textureStart, ++hitchNew;
                            }
                            cached.lastUsed = drawn;
                            if (cached.texture.id != 0u)
                                textureId = cached.texture.id, groupTexelAlpha = cached.lowestAlpha;
                        }
                        // ALPHA's equation (A - B) x C + D, for the cases the game uses: source over (A = Cs, B = Cd, D = Cd), add
                        // (B = 0, D = Cd) and subtract (A = 0, B = Cs, D = Cd).
                        // The factor is the pixel's alpha (C = As) or ALPHA's FIX (C = FIX), over 128. The frame's alpha is never
                        // blended: the pixel's own alpha is written where FBMSK lets it.
                        // shortcut: C = Ad (the frame's alpha as the factor) is drawn with the pixel's alpha; no batch seen uses it.
                        float fixedFactor = -1.0f;
                        int multiplyByFactor = 0;
                        if (!job.state.blended)
                            rlDisableColorBlend();
                        else
                        {
                            const uint32_t a = job.state.alpha & 3u, b = (job.state.alpha >> 2) & 3u, c = (job.state.alpha >> 4) & 3u, d = (job.state.alpha >> 6) & 3u;
                            if (c == 2u)
                                fixedFactor = static_cast<float>((job.state.alpha >> 32) & 0xFFu);
                            const int factor = 0x8589, oneMinusFactor = 0x88FB; // GL_SRC1_ALPHA, GL_ONE_MINUS_SRC1_ALPHA
                            // The shader has multiplied the color by the factor already, except in the last form.
                            int sourceBy = 1, frameBy = oneMinusFactor, equation = 0x8006; // (Cs - Cd) x F + Cd, GL_FUNC_ADD
                            multiplyByFactor = 1;
                            if (d == 1u && a == 0u && b == 2u)
                                frameBy = 1; // Cs x F + Cd
                            else if (d == 1u && a == 2u && b == 0u)
                                frameBy = 1, equation = 0x800B; // Cd - Cs x F, GL_FUNC_REVERSE_SUBTRACT
                            else if (d == 0u && a == 1u && b == 2u)
                                frameBy = factor, multiplyByFactor = 0; // Cd x F + Cs
                            rlEnableColorBlend();
                            rlSetBlendFactorsSeparate(sourceBy, frameBy, 1, 0, equation, 0x8006);
                            rlSetBlendMode(RL_BLEND_CUSTOM_SEPARATE);
                        }
                        rlEnableShader(shader.id); // rlSetBlendMode ends rlgl's batch, which leaves no shader in use
                        uniform(fixedFactorLocation, &fixedFactor, SHADER_UNIFORM_FLOAT);
                        uniform(multiplyByFactorLocation, &multiplyByFactor, SHADER_UNIFORM_INT);
                        {
                            const uint32_t test = job.state.test, atst = (test >> 1) & 7u, afail = (test >> 12) & 3u;
                            const bool canFail = (test & 1u) != 0u && atst != 1u && afail != 0u; // tested, not ALWAYS, and a failing pixel still writes
                            secondPass = canFail && atst != 0u ? afail : 0u;
                            const int alphaPart = secondPass != 0u ? 1 : 0;
                            uniform(alphaPartLocation, &alphaPart, SHADER_UNIFORM_INT);
                            writeMasks(job.state, canFail && atst == 0u ? afail : 0u); // NEVER: every pixel fails, one pass
                            if (lightPass) // depth only; the pixels that fail the alpha test are dropped by the shader
                                rlColorMask(false, false, false, false), rlEnableDepthMask(), secondPass = 0u;
                        }
                        {
                            const float fogColor[3] = {(job.state.fogColor & 0xFFu) / 255.0f, ((job.state.fogColor >> 8) & 0xFFu) / 255.0f,
                                                       ((job.state.fogColor >> 16) & 0xFFu) / 255.0f};
                            uniform(fogColorLocation, fogColor, SHADER_UNIFORM_VEC3);
                            const int fogOn = fogTest || job.state.fog ? 1 : 0;
                            uniform(fogOnLocation, &fogOn, SHADER_UNIFORM_INT);
                            const int skinned = job.skin ? 1 : 0;
                            uniform(skinnedLocation, &skinned, SHADER_UNIFORM_INT);
                            if (const SkinData *skin = job.skin.get())
                            {
                                // Between two updates: the bones and the lighting part of the way from the older job's.
                                const SkinData *oldSkin = pose.old ? pose.old->skin.get() : nullptr;
                                const auto mixed = [&](const float *older, const float *newer, float *out, size_t count)
                                {
                                    for (size_t i = 0; i < count; ++i)
                                        out[i] = oldSkin ? older[i] + (newer[i] - older[i]) * part : newer[i];
                                };
                                const void *oldBones = oldSkin ? oldSkin->bones.get() : nullptr;
                                if (skin->bones.get() != sentBones || oldBones != sentOldBones)
                                {
                                    static std::array<float, 48 * 16> bones;
                                    mixed(oldSkin ? oldSkin->bones->data() : nullptr, skin->bones->data(), bones.data(), bones.size());
                                    uniform(bonesLocation, bones.data(), SHADER_UNIFORM_VEC4, 192);
                                    sentBones = skin->bones.get(), sentOldBones = oldBones;
                                }
                                float lightDirection[12], lightColor[12], material[4], ambient[4], shine[4] = {0.0f, 0.0f, 0.0f, skin->shine[3]}, fogAmount;
                                mixed(oldSkin ? oldSkin->lightDirection[0] : nullptr, skin->lightDirection[0], lightDirection, 12u);
                                mixed(oldSkin ? oldSkin->lightColor[0] : nullptr, skin->lightColor[0], lightColor, 12u);
                                mixed(oldSkin ? oldSkin->material : nullptr, skin->material, material, 4u);
                                mixed(oldSkin ? oldSkin->ambient : nullptr, skin->ambient, ambient, 4u);
                                mixed(oldSkin ? oldSkin->shine : nullptr, skin->shine, shine, 3u);
                                mixed(oldSkin ? &oldSkin->fog : nullptr, &skin->fog, &fogAmount, 1u);
                                uniform(lightDirectionsLocation, lightDirection, SHADER_UNIFORM_VEC4, 3);
                                uniform(lightColorsLocation, lightColor, SHADER_UNIFORM_VEC4, 3);
                                uniform(materialColorLocation, material, SHADER_UNIFORM_VEC4);
                                uniform(ambientColorLocation, ambient, SHADER_UNIFORM_VEC4);
                                uniform(shineLocation, shine, SHADER_UNIFORM_VEC4);
                                const float batchFog = fogTest ? 0.0f : job.state.fog ? fogAmount / 255.0f : 1.0f;
                                uniform(batchFogLocation, &batchFog, SHADER_UNIFORM_FLOAT);
                            }
                            // The triangles the programs keep turn clockwise on the GS's screen (y down), which the GPU sees the
                            // other way up; the rest face away and are dropped. Ready-made primitives have no such rule.
                            if (job.kind != 'g' && !lightPass) // the light sees both sides (thin walls cast too)
                            {
                                rlEnableBackfaceCulling();
                                rlSetCullFace(skinCullFront ? RL_CULL_FACE_FRONT : RL_CULL_FACE_BACK);
                            }
                            else
                                rlDisableBackfaceCulling();
                            static uint32_t lastFogColor = ~0u;
                            if (fogTest && job.state.fog && job.state.fogColor != lastFogColor)
                            {
                                lastFogColor = job.state.fogColor;
                                std::fprintf(stderr, "[engine-fog] fog color %06x, shader locations: fog %d, wrap %d, alpha test %d, texture function %d%c", lastFogColor,
                                             fogColorLocation, wrapModesLocation, alphaTestLocation, textureFunctionLocation, 10);
                            }
                            // CLAMP: WMS bits 0-1, WMT 2-3, MINU 4-13, MAXU 14-23, MINV 24-33, MAXV 34-43.
                            const uint64_t clampBits = job.state.clamp;
                            // One of the GS's own pictures is sampled as it is (the picture clamps at its edge).
                            const int wrapModes[2] = {source ? 0 : static_cast<int>(clampBits & 3u), source ? 0 : static_cast<int>((clampBits >> 2) & 3u)};
                            const float wrapRegion[4] = {static_cast<float>((clampBits >> 4) & 0x3FFu), static_cast<float>((clampBits >> 14) & 0x3FFu),
                                                         static_cast<float>((clampBits >> 24) & 0x3FFu), static_cast<float>((clampBits >> 34) & 0x3FFu)};
                            const float textureSize[2] = {job.texture ? static_cast<float>(job.texture->width) : 1.0f,
                                                          job.texture ? static_cast<float>(job.texture->height) : 1.0f};
                            uniform(wrapModesLocation, wrapModes, SHADER_UNIFORM_IVEC2);
                            uniform(wrapRegionLocation, wrapRegion, SHADER_UNIFORM_VEC4);
                            uniform(textureSizeLocation, textureSize, SHADER_UNIFORM_VEC2);
                            const int alphaTest[3] = {static_cast<int>(job.state.test & 1u), static_cast<int>((job.state.test >> 1) & 7u),
                                                      static_cast<int>((job.state.test >> 12) & 3u)};
                            const float alphaRef = static_cast<float>((job.state.test >> 4) & 0xFFu);
                            uniform(alphaTestLocation, alphaTest, SHADER_UNIFORM_IVEC3);
                            uniform(alphaRefLocation, &alphaRef, SHADER_UNIFORM_FLOAT);
                            // Not for a pass over one of the GS's own pictures (the glow's threshold is an alpha test too: it
                            // must stay a hard one), and not in a frame that is not multisampled (any coverage passes there).
                            const int coverage = !lightPass && !source && smooth.count(job.state.frame) != 0u ? samples : 0;
                            const int receive = job.kind == 's' || job.kind == 'c' ? 1 : 0;
                            uniform(shadowReceiveLocation, &receive, SHADER_UNIFORM_INT);
                            uniform(coverageLocation, &coverage, SHADER_UNIFORM_INT);
                            const int hdrOn = hdr ? 1 : 0, linearSource = hdr && source ? 1 : 0;
                            uniform(hdrLocation, &hdrOn, SHADER_UNIFORM_INT);
                            uniform(linearSourceLocation, &linearSource, SHADER_UNIFORM_INT);
                            // TEX0: TCC is bit 34, TFX bits 35-36. An untextured job modulates the plain 0x80 texel, which leaves
                            // the vertex color and alpha.
                            const bool textured = job.texture || source;
                            const uint64_t tex0 = job.texture ? job.texture->tex0 : job.sourceTex0;
                            int textureFunction[2] = {textured ? static_cast<int>((tex0 >> 35) & 3u) : 0, textured ? static_cast<int>((tex0 >> 34) & 1u) : 1};
                            // The highlight program's jobs are drawn with HIGHLIGHT2 (shine added to the color, alpha the texel's), as most
                            // of them are recorded (Gene's armour). Some come recorded as MODULATE, which made their low shine alpha the
                            // transparency: Olivia's skirt was see-through (2026-11-30; PCSX2 draws it solid).
                            // GODHAND_ENGINE_SHINE_TFX=0: as recorded.
                            static const bool shineTfx = [] { const char *v = std::getenv("GODHAND_ENGINE_SHINE_TFX"); return !(v && *v == '0'); }();
                            if (shineTfx && job.kind == 'c' && job.image == kImageHighlight && textureFunction[0] == 0)
                                textureFunction[0] = 3;
                            uniform(textureFunctionLocation, textureFunction, SHADER_UNIFORM_IVEC2);
                            const int useClip = clipOn && job.hasClip ? 1 : 0;
                            uniform(useClipLocation, &useClip, SHADER_UNIFORM_INT);
                            if (useClip)
                            {
                                const Matrix &k = pose.clip; // four columns, as the VU has it; raylib's fields are named the same way
                                ::Matrix clipMatrix;
                                clipMatrix.m0 = k[0], clipMatrix.m1 = k[1], clipMatrix.m2 = k[2], clipMatrix.m3 = k[3];
                                clipMatrix.m4 = k[4], clipMatrix.m5 = k[5], clipMatrix.m6 = k[6], clipMatrix.m7 = k[7];
                                clipMatrix.m8 = k[8], clipMatrix.m9 = k[9], clipMatrix.m10 = k[10], clipMatrix.m11 = k[11];
                                clipMatrix.m12 = k[12], clipMatrix.m13 = k[13], clipMatrix.m14 = k[14], clipMatrix.m15 = k[15];
                                uniformMatrix(1, clipMatrixLocation, clipMatrix);
                            }
                        }
                        // TEST's depth test as the GS has it: ZTST 0 never, 1 always, 2 greater or equal, 3 greater; without ZTE every
                        // pixel passes. A pixel that passes writes its Z unless ZBUF masks it, also under "always".
                        {
                            const uint32_t ztst = ((job.state.test >> 16) & 1u) != 0u ? (job.state.test >> 17) & 3u : 1u;
                            const int depthFrom = job.kind == 'g' ? 1 : 0;
                            const float depthMax = static_cast<float>(job.state.zMax);
                            uniform(depthFromLocation, &depthFrom, SHADER_UNIFORM_INT);
                            uniform(depthMaxLocation, &depthMax, SHADER_UNIFORM_FLOAT);
                            rlEnableDepthTest();
                            glDepthFunc(lightPass ? 0x0201u : ztst == 0u ? 0x0200u : ztst == 1u ? 0x0207u : ztst == 2u ? 0x0206u : 0x0204u); // light: LESS; NEVER, ALWAYS, GEQUAL, GREATER
                        }
                        rlEnableTexture(textureId);
                    }
                    previous = &job;
                    group.push_back(&job);
                }
                closeGroup();
                if (lightPass)
                {
                    // GODHAND_ENGINE_SHADOW_STUDY (study): once a second, how many jobs the light's pass took and the
                    // nearest depth in its picture (1 = nothing was drawn).
                    static double lastRead = 0.0;
                    if (static const bool log = std::getenv("GODHAND_ENGINE_SHADOW_STUDY") != nullptr; log && GetTime() - lastRead >= 1.0)
                    {
                        lastRead = GetTime();
                        std::vector<float> depth(static_cast<size_t>(shadowSize) * shadowSize);
                        glReadPixels(0, 0, shadowSize, shadowSize, 0x1902u, 0x1406u, depth.data()); // DEPTH_COMPONENT, FLOAT
                        const float nearest = *std::min_element(depth.begin(), depth.end());
                        const size_t drawnTexels = static_cast<size_t>(std::count_if(depth.begin(), depth.end(), [](float d) { return d < 1.0f; }));
                        size_t taken = 0u;
                        for (const VuJob &job : *jobs)
                            taken += (job.kind == 's' || job.kind == 'c') && job.state.depthWrite ? 1u : 0u;
                        std::fprintf(stderr, "[engine-shadow] light pass: %zu of %zu jobs, nearest depth %.4f, %zu of %d texels drawn, framebuffer %s%c", taken, jobs->size(),
                                     nearest, drawnTexels, shadowSize * shadowSize, rlFramebufferComplete(shadowFbo) ? "complete" : "INCOMPLETE", 10);
                    }
                    glDisable(0x8037u), glEnable(0x864Fu); // GL_DEPTH_CLAMP again, as the scene is drawn with it
                    rlDisableFramebuffer();
                    boundFrame = ~0u;
                }
            }
            if (shadowReady)
            {
                rlActiveTextureSlot(8);
                glBindTexture(0x0DE1u, 0u);
                rlActiveTextureSlot(0);
            }
            // GODHAND_ENGINE_SHOW_FRAME=<FBP in hex> (study): show that GS frame's picture instead of the scene's (1c8, 1d0, 1d8:
            // the glow's buffers). GODHAND_ENGINE_SHOW_ALPHA=1: the shown picture's alpha instead of its color: gray up to
            // 0x80, red above (what the glow takes).
            static const bool showAlpha = [] { const char *v = std::getenv("GODHAND_ENGINE_SHOW_ALPHA"); return v && *v == '1'; }();
            static const Shader alphaShader = showAlpha ? LoadShaderFromMemory(nullptr,
                "#version 330\n"
                "in vec2 fragTexCoord; uniform sampler2D texture0; out vec4 finalColor;"
                "void main() { float a = texture(texture0, fragTexCoord).a * 255.0; finalColor = a > 128.5 ? vec4(1.0, (a - 128.0) / 127.0, 0.0, 1.0) : vec4(vec3(a / 128.0), 1.0); }") : Shader{};
            static const int showFrame = [] { const char *v = std::getenv("GODHAND_ENGINE_SHOW_FRAME"); return v && *v ? static_cast<int>(std::strtol(v, nullptr, 16)) : -1; }();
            const float ssao = std::clamp(g_viewSsao, 0.0f, 1.0f), outline = std::clamp(g_viewOutline, 0.0f, 1.0f);
            const RenderTexture2D &pictureTarget = pictureOf(showFrame >= 0 ? static_cast<uint32_t>(showFrame) : sceneFrame, ssao > 0.0f || outline > 0.0f);
            const Texture2D picture = pictureTarget.texture;
            rlDisableFramebuffer();
            rlDisableScissorTest();
            rlColorMask(true, true, true, true);
            rlSetCullFace(RL_CULL_FACE_BACK);
            rlDisableBackfaceCulling();
            rlViewport(0, 0, GetRenderWidth(), GetRenderHeight());
            rlEnableDepthMask();
            glDisable(0x864Fu), glDisable(0x3000u), glClearDepth(1.0), glDepthFunc(0x0203u); // as raylib expects: no clamp, LEQUAL
            rlSetBlendMode(RL_BLEND_ALPHA);
            rlSetTexture(0);
            // Textures not drawn for a minute of frames at 120 a second are freed. (It was 600 frames, five seconds at 120:
            // the textures of an effect or a move that comes back now and then were decoded and sent again each time.)
            if (drawn % 600u == 0u)
                for (auto it = cache.begin(); it != cache.end();)
                    if (drawn - it->second.lastUsed > 7200u)
                    {
                        UnloadTexture(it->second.texture);
                        it = cache.erase(it);
                    }
                    else
                        ++it;
            rlEnableColorBlend();
            rlSetShader(rlGetShaderIdDefault(), rlGetShaderLocsDefault());
            rlDisableDepthTest();
            rlSetMatrixProjection(savedProjection);
            rlSetMatrixModelview(savedModelview);
            // The finished picture into its place in the window. Its alpha is the GS's frame alpha, not a transparency.
            rlDisableColorBlend();
            // The post effects ([NativeRenderer] Ssao, Outline, Sharpen, Deband, Bloom, MotionBlur; all off by default), each
            // a pass over the finished picture at its own size, in this order: SSAO, outline, deband, bloom, sharpen, motion
            // blur; FXAA after them, as the picture is laid into the window. They see the whole picture, HUD included.
            Texture2D finished = picture;
            const float sharpen = std::clamp(g_viewSharpen, 0.0f, 1.0f), bloom = std::clamp(g_viewBloom, 0.0f, 1.0f),
                        blur = std::clamp(g_viewMotionBlur, 0.0f, 1.0f), vibrance = std::clamp(g_viewVibrance, 0.0f, 1.0f),
                        vignette = std::clamp(g_viewVignette, 0.0f, 1.0f);
            const bool deband = g_viewDeband && !showAlpha,
                       anyPost = !showAlpha && (hdr || deband || sharpen > 0.0f || bloom > 0.0f || blur > 0.0f || ssao > 0.0f || outline > 0.0f || vibrance > 0.0f || vignette > 0.0f);
            if (anyPost)
            {
                // Two pictures the passes take turns drawing into, two at half size for the bloom, and the last frame's
                // result for the motion blur; made again when the picture's size changes.
                static RenderTexture2D turn[2]{}, half[2]{}, shade[2]{}, history{};
                static int madeWidth = 0, madeHeight = 0;
                static bool historyValid = false;
                if (madeWidth != targetWidth || madeHeight != targetHeight)
                {
                    for (RenderTexture2D *t : {&turn[0], &turn[1], &half[0], &half[1], &shade[0], &shade[1], &history})
                        if (t->id != 0u)
                            UnloadRenderTexture(*t), *t = RenderTexture2D{};
                    for (RenderTexture2D *t : {&turn[0], &turn[1], &history})
                        *t = LoadRenderTexture(targetWidth, targetHeight), SetTextureFilter(t->texture, TEXTURE_FILTER_BILINEAR);
                    // The glow at a quarter of the size (it is blurred anyway: 4 times fewer pixels, twice as wide), the shade at half.
                    for (RenderTexture2D *t : {&half[0], &half[1]})
                        *t = LoadRenderTexture(std::max(1, targetWidth / 4), std::max(1, targetHeight / 4)), SetTextureFilter(t->texture, TEXTURE_FILTER_BILINEAR);
                    for (RenderTexture2D *t : {&shade[0], &shade[1]})
                        *t = LoadRenderTexture(std::max(1, targetWidth / 2), std::max(1, targetHeight / 2)), SetTextureFilter(t->texture, TEXTURE_FILTER_BILINEAR);
                    madeWidth = targetWidth, madeHeight = targetHeight, historyValid = false;
                }
                const auto load = [](const char *body)
                {
                    const std::string source = std::string("#version 330\n"
                                                           "in vec2 fragTexCoord; uniform sampler2D texture0; uniform sampler2D other; uniform vec2 texel;"
                                                           " uniform vec2 direction; uniform float amount; uniform float seed; out vec4 finalColor;\n") + body;
                    return LoadShaderFromMemory(nullptr, source.c_str());
                };
                // The finishing pass: sharpen, deband, shade, glow, vibrance and vignette in one pass over the picture (a pass
                // each before December 2026: with four on, the 120 frames did not hold on the test laptop). Each one costs
                // nothing while it is off. Sharpen: AMD's contrast-adaptive sharpening in its short form (each pixel pushed
                // away from its four neighbours, less where the contrast is strong already, so edges do not ring). Deband:
                // where four samples a little way off lie within 3 of 255 of the pixel, their mean, and a dither of half a
                // step. `mixes`: sharpen, bloom, shade, deband; `look`: vibrance, vignette.
                static const Shader finishShader = load(
                    "uniform sampler2D glow; uniform sampler2D shade; uniform vec4 mixes; uniform vec2 look;"
                    "float noise(vec2 p) { return fract(sin(dot(p, vec2(12.9898, 78.233)) + seed) * 43758.5453); }"
                    "void main() { vec2 uv = fragTexCoord; vec4 c = texture(texture0, uv); vec3 rgb = c.rgb; bool even = false;"
                    " if (mixes.w > 0.5) { float angle = noise(gl_FragCoord.xy) * 6.2831853, reach = 4.0 + noise(gl_FragCoord.yx) * 12.0;"
                    "  vec2 d = vec2(cos(angle), sin(angle)) * texel * reach;"
                    "  vec3 a = texture(texture0, uv + d).rgb, b = texture(texture0, uv - d).rgb, e = texture(texture0, uv + vec2(-d.y, d.x)).rgb, f = texture(texture0, uv + vec2(d.y, -d.x)).rgb;"
                    "  vec3 far = max(max(abs(a - rgb), abs(b - rgb)), max(abs(e - rgb), abs(f - rgb)));"
                    "  even = max(far.r, max(far.g, far.b)) < 3.0 / 255.0; if (even) rgb = (a + b + e + f) * 0.25; }"
                    " if (mixes.x > 0.0 && !even) {"
                    "  vec3 n = texture(texture0, uv + vec2(0.0, -texel.y)).rgb, s = texture(texture0, uv + vec2(0.0, texel.y)).rgb;"
                    "  vec3 e = texture(texture0, uv + vec2(texel.x, 0.0)).rgb, w = texture(texture0, uv + vec2(-texel.x, 0.0)).rgb;"
                    "  vec3 lo = min(rgb, min(min(n, s), min(e, w))), hi = max(rgb, max(max(n, s), max(e, w)));"
                    "  vec3 k = -sqrt(clamp(min(lo, 1.0 - hi) / max(hi, vec3(1e-4)), 0.0, 1.0)) / mix(8.0, 5.0, mixes.x);"
                    "  rgb = clamp((rgb + (n + s + e + w) * k) / (1.0 + 4.0 * k), 0.0, 1.0); }"
                    " if (mixes.z > 0.0) rgb *= 1.0 - mixes.z * 0.6 * texture(shade, uv).r;"
                    " if (mixes.y > 0.0) rgb += texture(glow, uv).rgb * mixes.y * 1.5;"
                    // Vibrance: dull colors gain more than strong ones, so skin and fire do not turn garish.
                    " if (look.x > 0.0) { float hi = max(rgb.r, max(rgb.g, rgb.b)), lo = min(rgb.r, min(rgb.g, rgb.b)), gray = dot(rgb, vec3(0.299, 0.587, 0.114));"
                    "  rgb = mix(vec3(gray), rgb, 1.0 + look.x * 0.6 * (1.0 - clamp(hi - lo, 0.0, 1.0))); }"
                    " if (look.y > 0.0) { vec2 p = uv - 0.5; rgb *= 1.0 - look.y * smoothstep(0.18, 0.62, dot(p, p) * 1.6); }"
                    " if (mixes.w > 0.5) rgb += (noise(gl_FragCoord.xy + 17.0) - 0.5) / 255.0;"
                    " finalColor = vec4(rgb, c.a); }");
                // Bloom: the bright part (light above 0.7, eased in) at a quarter of the size, blurred across and then down (9 taps
                // each), added back in by `amount`.
                static const Shader brightShader = load(
                    "void main() { vec3 c = texture(texture0, fragTexCoord).rgb; float l = max(c.r, max(c.g, c.b));"
                    " float k = clamp((l - 0.7) / 0.3, 0.0, 1.0); finalColor = vec4(c * k * k, 1.0); }");
                static const Shader blurShader = load(
                    "void main() { const float w[5] = float[](0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216);"
                    " vec3 c = texture(texture0, fragTexCoord).rgb * w[0]; vec2 step = direction * texel * 1.5;"
                    " for (int i = 1; i < 5; ++i) c += (texture(texture0, fragTexCoord + step * float(i)).rgb + texture(texture0, fragTexCoord - step * float(i)).rgb) * w[i];"
                    " finalColor = vec4(c, 1.0); }");
                // Motion blur, light: the last frame's result mixed in by up to half (`amount`), so what moves leaves a short
                // trail. Frame to frame, not along each object's own movement.
                static const Shader blendShader = load(
                    "void main() { vec4 c = texture(texture0, fragTexCoord); finalColor = vec4(mix(c.rgb, texture(other, fragTexCoord).rgb, amount * 0.5), c.a); }");
                std::function<void()> finishTextures; // the finishing pass's own textures, bound with its shader
                const auto pass = [&](const Shader &shader, const Texture2D &from, RenderTexture2D &to, float amount, const Texture2D *other,
                                      Vector2 direction = Vector2{0.0f, 0.0f})
                {
                    static float seed = 0.0f;
                    seed = std::fmod(seed + 1.618f, 100.0f);
                    const float texel[2] = {1.0f / from.width, 1.0f / from.height};
                    BeginTextureMode(to);
                    BeginShaderMode(shader);
                    SetShaderValue(shader, GetShaderLocation(shader, "texel"), texel, SHADER_UNIFORM_VEC2);
                    SetShaderValue(shader, GetShaderLocation(shader, "direction"), &direction, SHADER_UNIFORM_VEC2);
                    SetShaderValue(shader, GetShaderLocation(shader, "amount"), &amount, SHADER_UNIFORM_FLOAT);
                    SetShaderValue(shader, GetShaderLocation(shader, "seed"), &seed, SHADER_UNIFORM_FLOAT);
                    if (other)
                        SetShaderValueTexture(shader, GetShaderLocation(shader, "other"), *other);
                    if (finishTextures)
                        finishTextures();
                    // A negative height reads the source as it lies in memory, so a pass leaves the picture the right way up.
                    DrawTexturePro(from, Rectangle{0.0f, 0.0f, static_cast<float>(from.width), -static_cast<float>(from.height)},
                                   Rectangle{0.0f, 0.0f, static_cast<float>(to.texture.width), static_cast<float>(to.texture.height)}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
                    EndShaderMode();
                    EndTextureMode();
                };
                int next = 0;
                const auto step = [&](const Shader &shader, float amount, const Texture2D *other)
                {
                    pass(shader, finished, turn[next], amount, other);
                    finished = turn[next].texture, next ^= 1;
                };
                // SSAO and outline read the frame's depth: the GS's, larger nearer and 0 where nothing was drawn. Its inverse
                // grows with the distance (the game's Z goes as 1 / w), and both compare distances only by ratio, so the
                // game's own scale and offset of Z matter little.
                // SSAO, in screen space from the depth alone, at half size: 8 samples in a disc of 2.5% of the picture's height; a
                // sample nearer than the pixel by 1 to 30% of its distance darkens it. Only what is drawn with depth; the sky
                // is not. Then a 4 x 4 blur that keeps to surfaces at the same distance, which takes the grain out.
                static const Shader ssaoShader = load(
                    "float distanceAt(vec2 uv) { return 1.0 / max(texture(other, uv).r, 1e-6); }"
                    "void main() { float d = texture(other, fragTexCoord).r; if (d <= 0.0) { finalColor = vec4(0.0); return; }"
                    " ivec2 cell = ivec2(gl_FragCoord.xy) & 3; float turn = float((cell.x * 4 + cell.y * 7 + (cell.x ^ cell.y) * 3) & 15) / 16.0 * 6.2831853;"
                    " float z = 1.0 / d, occlusion = 0.0, radius = 0.025 / texel.y;"
                    " for (int i = 0; i < 8; ++i) { float a = float(i) * 2.3999632 + turn, r = radius * (0.15 + (float(i) + 0.5) / 8.0 * 0.85);"
                    "  float nearer = (z - distanceAt(fragTexCoord + vec2(cos(a), sin(a)) * r * texel)) / z;"
                    "  occlusion += clamp((nearer - 0.01) * 20.0, 0.0, 1.0) * (1.0 - smoothstep(0.15, 0.3, nearer)); }"
                    " finalColor = vec4(occlusion / 8.0, 0.0, 0.0, 1.0); }");
                static const Shader ssaoBlurShader = load(
                    "void main() { float z = 1.0 / max(texture(other, fragTexCoord).r, 1e-6), sum = 0.0, weight = 1e-4;"
                    " for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) { vec2 at = fragTexCoord + (vec2(x, y) - 1.5) * texel;"
                    "  float n = 1.0 / max(texture(other, at).r, 1e-6), w = abs(n - z) < z * 0.04 ? 1.0 : 0.0; sum += texture(texture0, at).r * w; weight += w; }"
                    " finalColor = vec4(sum / weight, 0.0, 0.0, 1.0); }");
                // Outline: a dark line where the distance jumps by more than 8% between neighbours (one pixel per 448 lines
                // of the picture apart): the edges of models and of the stage against what is behind them.
                static const Shader outlineShader = load(
                    "float distanceAt(vec2 uv) { return 1.0 / max(texture(other, uv).r, 1e-6); }"
                    "void main() { vec4 c = texture(texture0, fragTexCoord); vec2 o = texel * max(1.0, 1.0 / (texel.y * 448.0));"
                    " float z = distanceAt(fragTexCoord), jump = 0.0;"
                    " for (int i = 0; i < 4; ++i) { vec2 d = i == 0 ? vec2(o.x, 0.0) : i == 1 ? vec2(-o.x, 0.0) : i == 2 ? vec2(0.0, o.y) : vec2(0.0, -o.y);"
                    "  float n = distanceAt(fragTexCoord + d); jump = max(jump, (max(z, n) - min(z, n)) / min(z, n)); }"
                    " finalColor = vec4(mix(c.rgb, vec3(0.0), smoothstep(0.08, 0.2, jump) * amount * 0.85), c.a); }");
                // HDR: the linear light, times Exposure, through the ACES curve (Krzysztof Narkowicz's fit) and back into the
                // screen's gamma: what is past white is eased in instead of cut off. First, so the effects after it get the
                // screen's values they are made for.
                static const Shader tonemapShader = load(
                    "void main() { vec4 c = texture(texture0, fragTexCoord); vec3 x = max(c.rgb, 0.0) * amount;"
                    " vec3 mapped = clamp(x * (2.51 * x + 0.03) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);"
                    " finalColor = vec4(pow(mapped, vec3(1.0 / 2.2)), c.a); }");
                if (hdr)
                    step(tonemapShader, g_viewExposure, nullptr);
                if (ssao > 0.0f)
                {
                    pass(ssaoShader, finished, shade[0], 0.0f, &pictureTarget.depth);
                    pass(ssaoBlurShader, shade[0].texture, shade[1], 0.0f, &pictureTarget.depth);
                }
                if (outline > 0.0f)
                    step(outlineShader, outline, &pictureTarget.depth);
                if (bloom > 0.0f)
                {
                    pass(brightShader, finished, half[0], 0.0f, nullptr);
                    pass(blurShader, half[0].texture, half[1], 0.0f, nullptr, Vector2{1.0f, 0.0f});
                    pass(blurShader, half[1].texture, half[0], 0.0f, nullptr, Vector2{0.0f, 1.0f});
                }
                if (deband || sharpen > 0.0f || bloom > 0.0f || ssao > 0.0f || vibrance > 0.0f || vignette > 0.0f)
                {
                    static const int mixesAt = GetShaderLocation(finishShader, "mixes"), lookAt = GetShaderLocation(finishShader, "look"),
                                     glowAt = GetShaderLocation(finishShader, "glow"), shadeAt = GetShaderLocation(finishShader, "shade");
                    const float mixes[4] = {sharpen, bloom, ssao, deband ? 1.0f : 0.0f}, look[2] = {vibrance, vignette};
                    SetShaderValue(finishShader, mixesAt, mixes, SHADER_UNIFORM_VEC4);
                    SetShaderValue(finishShader, lookAt, look, SHADER_UNIFORM_VEC2);
                    finishTextures = [&] {
                        if (bloom > 0.0f)
                            SetShaderValueTexture(finishShader, glowAt, half[0].texture);
                        if (ssao > 0.0f)
                            SetShaderValueTexture(finishShader, shadeAt, shade[1].texture);
                    };
                    step(finishShader, 1.0f, nullptr);
                    finishTextures = nullptr;
                }
                if (blur > 0.0f)
                {
                    step(blendShader, historyValid ? blur : 0.0f, &history.texture);
                    pass(blendShader, finished, history, 0.0f, nullptr), historyValid = true; // kept for the next frame
                }
                else
                    historyValid = false;
                rlDisableColorBlend();
            }
            // FXAA (Timothy Lottes' filter in its short form): where the picture has an edge, the pixel is mixed along it.
            static Shader fxaaShader{};
            static int fxaaTexelLocation = -1;
            const bool fxaa = g_viewFxaa && !showAlpha;
            if (fxaa)
            {
                if (fxaaShader.id == 0u)
                {
                    fxaaShader = LoadShaderFromMemory(nullptr,
                        "#version 330\n"
                        "in vec2 fragTexCoord; uniform sampler2D texture0; uniform vec2 texel; out vec4 finalColor;"
                        "void main() { vec2 uv = fragTexCoord; vec3 luma = vec3(0.299, 0.587, 0.114);"
                        " float nw = dot(texture(texture0, uv + vec2(-1.0, -1.0) * texel).rgb, luma), ne = dot(texture(texture0, uv + vec2(1.0, -1.0) * texel).rgb, luma);"
                        " float sw = dot(texture(texture0, uv + vec2(-1.0, 1.0) * texel).rgb, luma), se = dot(texture(texture0, uv + vec2(1.0, 1.0) * texel).rgb, luma);"
                        " float m = dot(texture(texture0, uv).rgb, luma);"
                        " float lowest = min(m, min(min(nw, ne), min(sw, se))), highest = max(m, max(max(nw, ne), max(sw, se)));"
                        " vec2 dir = vec2(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));"
                        " float reduce = max((nw + ne + sw + se) * 0.03125, 0.0078125);"
                        " dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), vec2(-8.0), vec2(8.0)) * texel;"
                        " vec3 a = 0.5 * (texture(texture0, uv + dir * (1.0 / 3.0 - 0.5)).rgb + texture(texture0, uv + dir * (2.0 / 3.0 - 0.5)).rgb);"
                        " vec3 b = a * 0.5 + 0.25 * (texture(texture0, uv - dir * 0.5).rgb + texture(texture0, uv + dir * 0.5).rgb);"
                        " float lb = dot(b, luma); finalColor = vec4(lb < lowest || lb > highest ? a : b, 1.0); }");
                    fxaaTexelLocation = GetShaderLocation(fxaaShader, "texel");
                }
                const float texel[2] = {1.0f / targetWidth, 1.0f / targetHeight};
                SetShaderValue(fxaaShader, fxaaTexelLocation, texel, SHADER_UNIFORM_VEC2);
                BeginShaderMode(fxaaShader);
            }
            if (showAlpha)
                BeginShaderMode(alphaShader);
            DrawTexturePro(finished, Rectangle{0.0f, 0.0f, static_cast<float>(targetWidth), -static_cast<float>(targetHeight)},
                           Rectangle{pictureLeft, (windowHeight - pictureHeight) * 0.5f, pictureWidth, pictureHeight}, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            if (showAlpha || fxaa)
                EndShaderMode();
            rlDrawRenderBatchActive();
            rlEnableColorBlend();
            // GODHAND_LOADING_SPLASH (default 1): while the game's "Now Loading" screen runs (cNowLoading: its task sets
            // 0x3C2554 when it starts and clears it when the load ends) the owner's logo, splash.png beside the program, is
            // shown on black in its place, fading in and out over a quarter of a second. 0: the game's own loading screen.
            {
                static const bool loadingSplash = [] { const char *v = std::getenv("GODHAND_LOADING_SPLASH"); return !(v && *v == '0'); }();
                static Texture2D logo{};
                static bool logoTried = false;
                static float shown = 0.0f; // 0..1, the cover's opacity
                const bool loading = loadingSplash && g_rdram && g_rdram[0x3C2554u] != 0u;
                if (loading && !logoTried)
                {
                    logoTried = true;
                    const std::string file = std::string(GetApplicationDirectory()) + "splash.png";
                    if (FileExists(file.c_str()))
                    {
                        logo = LoadTexture(file.c_str());
                        GenTextureMipmaps(&logo);
                        SetTextureFilter(logo, TEXTURE_FILTER_TRILINEAR);
                    }
                }
                static double lastTime = GetTime();
                const double nowTime = GetTime();
                const float step = static_cast<float>(std::min(0.1, nowTime - lastTime)) * 4.0f; // a quarter of a second
                lastTime = nowTime;
                // The game still draws its loading screen a moment after the flag clears: the cover stays 0.5 s more.
                static double loadingSeen = -10.0;
                if (loading)
                    loadingSeen = nowTime;
                const bool cover = loading || (loadingSplash && nowTime - loadingSeen < 0.5);
                shown = cover ? std::min(1.0f, shown + step) : std::max(0.0f, shown - step);
                if (shown > 0.0f && logo.id != 0u)
                {
                    // The black is there at once (the game's loading screen must not show through); the logo fades.
                    DrawRectangle(0, 0, static_cast<int>(windowWidth), static_cast<int>(windowHeight), Fade(BLACK, cover ? 1.0f : shown));
                    const float scale = std::min(windowWidth * 0.6f / logo.width, windowHeight * 0.6f / logo.height);
                    const float w = logo.width * scale, h = logo.height * scale;
                    DrawTexturePro(logo, Rectangle{0.0f, 0.0f, static_cast<float>(logo.width), static_cast<float>(logo.height)},
                                   Rectangle{(windowWidth - w) * 0.5f, (windowHeight - h) * 0.5f, w, h}, Vector2{0.0f, 0.0f}, 0.0f, Fade(WHITE, shown));
                    rlDrawRenderBatchActive();
                }
            }
            // GODHAND_ENGINE_SHOW_FPS=1: the view's own numbers in the corner, once a second: the frames it drew and how
            // many of the game's updates they showed.
            static const bool showFps = [] { const char *v = std::getenv("GODHAND_ENGINE_SHOW_FPS"); return v && *v == '1'; }();
            if (showFps)
            {
                static double since = GetTime(), lastFrame = GetTime(), longest = 0.0;
                static uint32_t frames = 0u, updates = 0u;
                static const void *lastJobs = nullptr;
                static char text[64] = "";
                ++frames, updates += jobs.get() != lastJobs ? 1u : 0u, lastJobs = jobs.get();
                const double now = GetTime();
                // A frame that ends over 20 ms after the one before: what it spent, and what was left outside this view
                // (the wait for the screen, the window's own work).
                if (now - lastFrame > 0.020 && lastFrame > 0.0)
                    std::fprintf(stderr, "[engine-hitch] %.1f s: a frame %.1f ms after the one before; this view %.1f ms of it: matching %.1f, vertex buffers %.1f, "
                                         "%u new textures %.1f; %zu jobs%c",
                                 now, (now - lastFrame) * 1e3, (now - viewStart) * 1e3, hitchMatch * 1e3, hitchExpand * 1e3, hitchNew, hitchTextures * 1e3, jobs->size(), 10);
                longest = std::max(longest, now - lastFrame), lastFrame = now;
                if (now - since >= 1.0)
                {
                    std::snprintf(text, sizeof(text), "%.0f frames/s from %.0f updates/s", frames / (now - since), updates / (now - since));
                    // The log line (Start-Engine-View.cmd keeps it in engine-view.log) also says what a dip was: the longest
                    // frame, and the updates drawn as they are, without frames in between (cuts, or a picture that jumped).
                    uint32_t packFiles = 0u, packAsked = 0u, packLoaded = 0u;
                    engine::pack::counts(packFiles, packAsked, packLoaded);
                    std::fprintf(stderr, "[engine-fps] %.1f s: %s, longest frame %.1f ms, %u updates not in between, %zu jobs, picture %d x %d, MSAA %d with %.1f resolves a frame, pack: %u files, %u textures asked, %u loaded%c", now, text,
                                 longest * 1e3, fpsCuts, jobs->size(), targetWidth, targetHeight, samples, static_cast<double>(statResolves) / frames, packFiles, packAsked, packLoaded, 10);
                    statResolves = 0u;
                    since = now, frames = updates = fpsCuts = 0u, longest = 0.0;
                }
                DrawText(text, 12, 12, 20, YELLOW);
                rlDrawRenderBatchActive();
            }
            // GODHAND_ENGINE_FRAME_DUMP=<folder>:<from second>[:<frames>] (study, off by default): that many frames in a row, as
            // drawn, kept in memory and then written as f_###.png with frames.txt (each frame's update and how far between).
            {
                static const auto dumpSpec = [] {
                    struct Spec { std::string folder; double from = -1.0; int count = 0; } s;
                    if (const char *v = std::getenv("GODHAND_ENGINE_FRAME_DUMP"); v && *v)
                    {
                        std::string text = v;
                        const size_t last = text.rfind(':'), first = last == std::string::npos || last < 3 ? std::string::npos : text.rfind(':', last - 1);
                        if (first != std::string::npos && first > 2)
                            s.folder = text.substr(0, first), s.from = std::atof(text.c_str() + first + 1), s.count = std::atoi(text.c_str() + last + 1);
                        else if (last != std::string::npos && last > 2)
                            s.folder = text.substr(0, last), s.from = std::atof(text.c_str() + last + 1), s.count = 180;
                    }
                    return s;
                }();
                static std::vector<::Image> dumped;
                static std::string notes;
                static bool written = false;
                if (dumpSpec.count > 0 && !written && GetTime() >= dumpSpec.from)
                {
                    static const void *lastUpdate = nullptr;
                    char line[128];
                    size_t stage = 0u, chars = 0u, prims = 0u;
                    for (const VuJob &j : *jobs)
                        (j.kind == 's' ? stage : j.kind == 'c' ? chars : prims) += 1u;
                    std::snprintf(line, sizeof(line), "%03zu update %s part %.3f jobs %zu stage %zu characters %zu other %zu\n", dumped.size(),
                                  jobs.get() != lastUpdate ? "new " : "same", part, jobs->size(), stage, chars, prims);
                    lastUpdate = jobs.get();
                    notes += line;
                    dumped.push_back(LoadImageFromTexture(finished));
                    if (static_cast<int>(dumped.size()) >= dumpSpec.count)
                    {
                        written = true;
                        std::filesystem::create_directories(dumpSpec.folder);
                        for (size_t i = 0; i < dumped.size(); ++i)
                        {
                            ImageFlipVertical(&dumped[i]);
                            char name[32];
                            std::snprintf(name, sizeof(name), "/f_%03zu.png", i);
                            ExportImage(dumped[i], (dumpSpec.folder + name).c_str());
                            UnloadImage(dumped[i]);
                        }
                        dumped.clear();
                        if (FILE *f = std::fopen((dumpSpec.folder + "/frames.txt").c_str(), "w"))
                            std::fputs(notes.c_str(), f), std::fclose(f);
                        std::fprintf(stderr, "[engine] frame dump written to %s%c", dumpSpec.folder.c_str(), 10);
                    }
                }
            }
            hitchMatch = hitchExpand = hitchTextures = 0.0, hitchNew = 0u;
            if (timing && between) // how long the GPU takes over the frame, which the draw calls above do not wait for
            {
                const Stopwatch finishing(g_nsFinish);
                glFinish();
            }
        }

        void modelTransCaptured(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            finishIfNewFrame();
            const uint32_t address = GPR_U32(ctx, 4);
            Model model;
            model.address = address;
            const uint32_t count = std::min<uint32_t>(rdram[(address + 0x2B4u) & 0x01FFFFFFu], kMaxParts);
            std::vector<uint32_t> partAddresses;
            for (uint32_t part = word(address + 0x144u), i = 0u; part != 0u && i < count; part = word(part + 0x144u), ++i)
            {
                partAddresses.push_back(part);
                model.parts.push_back(matrixAt(part + g_partMatrix));
                if (g_dump)
                {
                    std::array<float, 9> probe{};
                    for (uint32_t k = 0; k < 3u; ++k)
                    {
                        const Matrix m = matrixAt(part + k * 0x40u);
                        probe[k * 3u] = m[12], probe[k * 3u + 1u] = m[13], probe[k * 3u + 2u] = m[14];
                    }
                    model.probes.push_back(probe);
                }
            }
            for (const uint32_t part : partAddresses)
            {
                const uint32_t parent = word(part + 0x148u);
                const auto it = std::find(partAddresses.begin(), partAddresses.end(), parent);
                model.parents.push_back(it == partAddresses.end() ? -1 : static_cast<int>(it - partAddresses.begin()));
            }
            g_building.models.push_back(std::move(model));
            g_modelTrans(rdram, ctx, runtime);
        }

        // The picture in GS drawing coordinates, centered on 2048 (GODHAND_ENGINE_GS_SIZE=<w>,<h>).
        float g_gsWidth = 512.0f, g_gsHeight = 224.0f; // one field; shown at twice the height

        // How the overlay draws: through raylib (built-in GS) or through pcsx2gs.dll's ImGui (PCSX2's GS). Colors RGBA, R low byte.
        struct Painter
        {
            void (*line)(float x0, float y0, float x1, float y1, uint32_t rgba, float thickness);
            void (*circle)(float x, float y, float radius, uint32_t rgba);
        };
        constexpr uint32_t kYellow = 0xFF00FFFFu, kGreen = 0xFF30E030u, kRed = 0xFF3030F0u;

        Color raylibColor(uint32_t rgba)
        {
            return Color{static_cast<unsigned char>(rgba), static_cast<unsigned char>(rgba >> 8), static_cast<unsigned char>(rgba >> 16),
                         static_cast<unsigned char>(rgba >> 24)};
        }

        // Bones as lines over the game picture (x, y, width, height in window pixels), to check the capture against the
        // game's own drawing.
        void drawBones(const Painter &paint, float x, float y, float width, float height)
        {
            Scene scene;
            {
                std::lock_guard<std::mutex> lock(g_doneMutex);
                scene = g_done;
            }
            // GODHAND_ENGINE_OVERLAY_BOTH=1 draws both vertical directions (green: y as is, red: flipped) to settle which is right.
            static const bool both = [] { const char *v = std::getenv("GODHAND_ENGINE_OVERLAY_BOTH"); return v && *v == '1'; }();
            for (int pass = 0; pass < (both ? 2 : 1); ++pass)
            {
                const bool flip = both ? pass == 1 : g_flipY;
                const uint32_t line = flip ? kRed : kGreen;
                const auto toWindow = [&](const Matrix &part, float &wx, float &wy)
                {
                    float sx, sy;
                    if (!toScreen(scene, part[12], part[13], part[14], sx, sy, flip))
                        return false;
                    wx = x + (sx - (2048.0f - g_gsWidth * 0.5f)) / g_gsWidth * width;
                    wy = y + (sy - (2048.0f - g_gsHeight * 0.5f)) / g_gsHeight * height;
                    return true;
                };
                for (const Model &model : scene.models)
                    for (size_t i = 0; i < model.parts.size(); ++i)
                    {
                        float ax, ay, px, py;
                        if (!toWindow(model.parts[i], ax, ay))
                            continue;
                        paint.circle(ax, ay, 3.0f, kYellow);
                        if (model.parents[i] >= 0 && toWindow(model.parts[static_cast<size_t>(model.parents[i])], px, py))
                            paint.line(px, py, ax, ay, line, 2.0f);
                    }
            }
        }

        void drawBonesRaylib(float x, float y, float width, float height)
        {
            static const Painter paint{
                [](float x0, float y0, float x1, float y1, uint32_t rgba, float thickness)
                { DrawLineEx(Vector2{x0, y0}, Vector2{x1, y1}, thickness, raylibColor(rgba)); },
                [](float cx, float cy, float radius, uint32_t rgba) { DrawCircleV(Vector2{cx, cy}, radius, raylibColor(rgba)); }};
            drawBones(paint, x, y, width, height);
        }

        // PCSX2's GS fills the window keeping the picture's aspect (centered).
        void drawBonesPcsx2(const Pcsx2GsDraw *draw, void *)
        {
            const Painter paint{draw->line, draw->circle};
            const float aspect = ps2_host_display::aspect();
            float width = draw->width, height = draw->width / aspect;
            if (height > draw->height)
            {
                height = draw->height;
                width = draw->height * aspect;
            }
            drawBones(paint, (draw->width - width) * 0.5f, (draw->height - height) * 0.5f, width, height);
        }
    }

    namespace
    {
        // The view's settings that are read every frame: at the start from the environment, later from the in-game menu.
        constexpr const char *kViewVariables[] = {
            "GODHAND_ENGINE_SCALE", "GODHAND_ENGINE_MSAA", "GODHAND_ENGINE_FXAA", "GODHAND_ENGINE_SHARPEN", "GODHAND_ENGINE_BLOOM",
            "GODHAND_ENGINE_MOTION_BLUR", "GODHAND_ENGINE_SHADOWS", "GODHAND_ENGINE_SHADOW_SIZE", "GODHAND_ENGINE_HDR", "GODHAND_ENGINE_EXPOSURE",
            "GODHAND_ENGINE_SSAO", "GODHAND_ENGINE_OUTLINE", "GODHAND_ENGINE_VIBRANCE", "GODHAND_ENGINE_VIGNETTE", "GODHAND_ENGINE_DEBAND",
            "GODHAND_ENGINE_MIPMAPS", "GODHAND_ENGINE_ANISO"};
    }

    bool setViewOption(const std::string &variable, const std::string &value)
    {
        const float number = static_cast<float>(std::atof(value.c_str()));
        const int whole = std::atoi(value.c_str());
        const struct { const char *name; float *into; } strengths[] = {
            {"GODHAND_ENGINE_SHARPEN", &g_viewSharpen}, {"GODHAND_ENGINE_BLOOM", &g_viewBloom}, {"GODHAND_ENGINE_MOTION_BLUR", &g_viewMotionBlur},
            {"GODHAND_ENGINE_SHADOWS", &g_viewShadows}, {"GODHAND_ENGINE_SSAO", &g_viewSsao}, {"GODHAND_ENGINE_OUTLINE", &g_viewOutline},
            {"GODHAND_ENGINE_VIBRANCE", &g_viewVibrance}, {"GODHAND_ENGINE_VIGNETTE", &g_viewVignette}};
        for (const auto &strength : strengths)
            if (variable == strength.name)
            {
                *strength.into = std::clamp(number, 0.0f, 1.0f);
                return true;
            }
        if (variable == "GODHAND_ENGINE_SCALE")
            g_viewScale = number > 0.0f ? std::clamp(number, 0.25f, 16.0f) : 0.0f;
        else if (variable == "GODHAND_ENGINE_MSAA")
            g_viewMsaa = whole;
        else if (variable == "GODHAND_ENGINE_FXAA")
            g_viewFxaa = whole == 1;
        else if (variable == "GODHAND_ENGINE_SHADOW_SIZE")
            g_viewShadowSize = whole > 0 ? whole : 2048;
        else if (variable == "GODHAND_ENGINE_HDR")
            g_viewHdr = whole == 1;
        else if (variable == "GODHAND_ENGINE_EXPOSURE")
            g_viewExposure = number > 0.0f ? number : 1.0f;
        else if (variable == "GODHAND_ENGINE_DEBAND")
            g_viewDeband = whole == 1;
        else if (variable == "GODHAND_ENGINE_MIPMAPS")
            g_viewMipmaps = whole;
        else if (variable == "GODHAND_ENGINE_ANISO")
            g_viewAniso = std::max(1, whole);
        else
            return false;
        return true;
    }

    void installEngineCapture(PS2Runtime &runtime)
    {
        const char *on = std::getenv("GODHAND_ENGINE_CAPTURE");
        if (!on || *on != '1')
            return;
        g_rdram = runtime.memory().getRDRAM();
        g_modelTrans = runtime.lookupFunction(kModelTrans);
        if (!g_modelTrans)
        {
            GH_WARN(Game, "engine capture: cModel_Trans not found");
            return;
        }
        FunctionHooks::instance().replace(kModelTrans, "engine_capture", &modelTransCaptured, ReplacementStatus::Native, "engine");
        // GODHAND_ENGINE_DUMP=<file>[:<every n updates>]: the captured scene as text.
        if (const char *dump = std::getenv("GODHAND_ENGINE_DUMP"); dump && *dump)
        {
            std::string path = dump;
            if (const size_t colon = path.rfind(':'); colon != std::string::npos && colon > 1u)
            {
                g_dumpEvery = std::max(1, std::atoi(path.c_str() + colon + 1));
                path.resize(colon);
            }
            g_dump = std::fopen(path.c_str(), "w");
        }
        if (const char *offset = std::getenv("GODHAND_ENGINE_PART_MATRIX"); offset && *offset)
            g_partMatrix = static_cast<uint32_t>(std::strtoul(offset, nullptr, 16)) & 0xF0u;
        if (const char *left = std::getenv("GODHAND_ENGINE_GS_SIZE"); left && *left)
            std::sscanf(left, "%f,%f", &g_gsWidth, &g_gsHeight);
        const char *vuObj = std::getenv("GODHAND_ENGINE_VU_OBJ");
        const char *view = std::getenv("GODHAND_ENGINE_VIEW");
        g_vuExport = vuObj && *vuObj;
        g_vuLive = view && *view == '1';
        if (g_vuExport || g_vuLive)
        {
            ps2x::asyncvif::setStampProvider([] { return word(kFrameCounter); });
            ps2x::gifobserver::set(&observeGifTimed);
            // GODHAND_ENGINE_SCREEN=1: also draw the ready-made GS primitives (HUD, effects). Off by default: frame clears and
            // passes that sample off-screen buffers still end up covering the picture (docs/ENGINE.md).
            if (const char *screen = std::getenv("GODHAND_ENGINE_SCREEN"); g_vuLive && !(screen && *screen == '0'))
                engine::setScreenSink(&screenBatch);
            // The reader runs right before each VU1 run (ps2x::vu1hooks), where the program's identity is known.
            if (const char *stats = std::getenv("GODHAND_ENGINE_VERTEX_STATS"); stats && (*stats == '1' || *stats == '2'))
                g_vertexStats = true;
            ps2x::vu1hooks::Hooks hooks;
            hooks.before = &beforeVu1Run;
            hooks.after = &checkAgainstVu1;
            ps2x::vu1hooks::set(hooks);
        }
        if (g_vuLive)
        {
            // GODHAND_ENGINE_FPS=<n>: the view draws n frames a second, in between the game's updates (drawEngineView). The
            // window then no longer waits for a new field before each frame.
            if (const char *rate = std::getenv("GODHAND_ENGINE_FPS"); rate && std::atoi(rate) > 0)
            {
                g_viewFps = std::atoi(rate);
#ifdef _WIN32
                _putenv_s("PS2X_PRESENT_SYNC", "0");
#endif
            }
            for (const char *variable : kViewVariables)
                if (const char *value = std::getenv(variable); value && *value)
                    setViewOption(variable, value);
            // Replacement textures: on unless GODHAND_ENGINE_TEXTURES=0. The folder is GODHAND_ENGINE_TEXTURE_DIR; without
            // one, the pack the original renderer is set to (PS2X_PCSX2_TEXTURE_DIR with PS2X_PCSX2_TEXTURES=1), else
            // `textures` beside the program.
            if (const char *textures = std::getenv("GODHAND_ENGINE_TEXTURES"); !(textures && *textures == '0'))
            {
                const char *folder = std::getenv("GODHAND_ENGINE_TEXTURE_DIR");
                const char *original = std::getenv("PS2X_PCSX2_TEXTURES");
                if (!(folder && *folder) && original && *original == '1')
                    folder = std::getenv("PS2X_PCSX2_TEXTURE_DIR");
                g_viewTextures = true;
                engine::wantPackNames(true);
                // Mods' texture packs (GODHAND_MODS_TEXTURES, the launcher's Mods page: folders separated by ';', the
                // first the highest) come before the main folder.
                std::string folders = folder && *folder ? folder : "textures";
                if (const char *mods = std::getenv("GODHAND_MODS_TEXTURES"); mods && *mods)
                    folders = std::string(mods) + ";" + folders;
                // The owner's menu art (the title row's words, BOSS RUSH in the GALLERY place) first, as the original
                // renderer has it (gs_pcsx2_backend.cpp): without it the row shows the texture's own GALLERY.
                engine::pack::start("menu_textures;" + folders);
            }
            ps2_host_display::setHostView(&drawEngineView);
            // GODHAND_ENGINE_COMPARE=1: original picture left, this view right (docs/ENGINE.md, stage 0).
            if (const char *compare = std::getenv("GODHAND_ENGINE_COMPARE"); compare && *compare == '1')
                ps2_host_display::setHostViewSplit(true);
        }
        // GODHAND_ENGINE_OVERLAY=0 captures without drawing the bones.
        if (const char *overlay = std::getenv("GODHAND_ENGINE_OVERLAY"); !overlay || *overlay != '0')
        {
            ps2_host_display::setPictureOverlay(&drawBonesRaylib);
            GSPcsx2Backend::SetOverlay(reinterpret_cast<void *>(&drawBonesPcsx2), nullptr);
        }
        GH_INFO(Game, "engine capture on");
    }
}
