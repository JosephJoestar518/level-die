#include "godhand/engine_texture_pack.h"

#include "raylib.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>

// The loader thread's own OpenGL context, sharing textures with the view's (opengl32; no Windows headers here).
extern "C" {
__declspec(dllimport) void *__stdcall wglGetCurrentDC(void);
__declspec(dllimport) void *__stdcall wglGetCurrentContext(void);
__declspec(dllimport) int __stdcall wglMakeCurrent(void *dc, void *context);
__declspec(dllimport) void *__stdcall wglGetProcAddress(const char *name);
__declspec(dllimport) void __stdcall glGenTextures(int count, unsigned int *names);
__declspec(dllimport) void __stdcall glDeleteTextures(int count, const unsigned int *names);
__declspec(dllimport) void __stdcall glBindTexture(unsigned int target, unsigned int name);
__declspec(dllimport) void __stdcall glPixelStorei(unsigned int name, int value);
__declspec(dllimport) void __stdcall glTexParameteri(unsigned int target, unsigned int name, int value);
__declspec(dllimport) void __stdcall glTexImage2D(unsigned int target, int level, int format, int width, int height, int border, unsigned int dataFormat,
                                                  unsigned int type, const void *texels);
__declspec(dllimport) void __stdcall glTexSubImage2D(unsigned int target, int level, int x, int y, int width, int height, unsigned int dataFormat, unsigned int type,
                                                     const void *texels);
__declspec(dllimport) void __stdcall glFlush(void);
}

namespace godhand::engine::pack
{
    namespace
    {
        using CreateContext = void *(__stdcall *)(void *, void *, const int *);
        using TexStorage = void(__stdcall *)(unsigned int, int, unsigned int, int, int);
        using FenceSync = void *(__stdcall *)(unsigned int, unsigned int);
        using ClientWaitSync = unsigned int(__stdcall *)(void *, unsigned int, uint64_t);
        using DeleteSync = void(__stdcall *)(void *);
        FenceSync g_fenceSync = nullptr;
        ClientWaitSync g_clientWaitSync = nullptr;
        DeleteSync g_deleteSync = nullptr;
        std::string g_folder;
        bool g_threadStarted = false;
        using Key = std::tuple<uint64_t, uint64_t, uint32_t>; // texel hash, palette hash (0 = any), bits
        struct File
        {
            std::filesystem::path path;
            std::filesystem::file_time_type changed;
        };

        std::mutex g_mutex;
        std::condition_variable g_wake;
        std::map<Key, File> g_files;
        std::map<Key, std::set<uint64_t>> g_wanted; // by the file's key: the textures (TextureRef::id) asked for
        std::map<uint64_t, int> g_lowestAlpha;       // by TextureRef::id: the lowest alpha of the game's own texture
        std::deque<std::pair<Key, uint64_t>> g_queue;
        std::deque<Loaded> g_done;
        std::atomic<uint32_t> g_fileCount{0}, g_asked{0}, g_loaded{0};
        bool g_started = false;

        // PCSX2's names: <texel hash>-<palette hash>-<bits> or <texel hash>-<bits>, in hex. Bit 14 of the bits was used
        // by old versions and is ignored, as PCSX2 does. Names with a region (-r...) are not handled.
        bool parseName(const std::string &stem, Key &key)
        {
            unsigned long long a = 0u, b = 0u;
            unsigned int bits = 0u;
            char rest = 0;
            if (std::sscanf(stem.c_str(), "%llx-%llx-%x%c", &a, &b, &bits, &rest) == 3)
                return key = Key{a, b, bits & ~0x4000u}, true;
            if (std::sscanf(stem.c_str(), "%llx-%x%c", &a, &bits, &rest) == 2)
                return key = Key{a, 0u, bits & ~0x4000u}, true;
            return false;
        }

        // The file for a texture: its own palette's first, then one that names no palette.
        const Key *fileKey(const Key &key)
        {
            if (const auto it = g_files.find(key); it != g_files.end())
                return &it->first;
            if (const auto it = g_files.find(Key{std::get<0>(key), 0u, std::get<2>(key)}); it != g_files.end())
                return &it->first;
            return nullptr;
        }

        bool readFile(const std::filesystem::path &path, int &width, int &height, std::vector<uint8_t> &rgba)
        {
            std::string extension = path.extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (extension == ".png")
            {
                Image image = LoadImage(path.string().c_str());
                if (!image.data)
                    return false;
                ImageFormat(&image, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8);
                width = image.width, height = image.height;
                rgba.assign(static_cast<uint8_t *>(image.data), static_cast<uint8_t *>(image.data) + static_cast<size_t>(width) * height * 4u);
                UnloadImage(image);
                for (size_t i = 0; i < rgba.size(); i += 4u)
                    std::swap(rgba[i], rgba[i + 2u]);
                return true;
            }
            // DDS: 4 bytes "DDS ", a 124-byte header, then the texels.
            // shortcut: only 32 bits a texel without compression (what the owner's pack is); add DXT and BC7 when a pack needs them.
            std::ifstream file(path, std::ios::binary);
            uint8_t header[128];
            if (!file.read(reinterpret_cast<char *>(header), sizeof(header)) || std::memcmp(header, "DDS ", 4u) != 0)
                return false;
            const auto at = [&](size_t offset) { uint32_t v; std::memcpy(&v, header + offset, 4u); return v; };
            const uint32_t h = at(12u), w = at(16u), formatFlags = at(80u), bits = at(88u), redMask = at(92u), alphaMask = at(104u);
            if ((formatFlags & 0x40u) == 0u || bits != 32u || w == 0u || h == 0u || w > 8192u || h > 8192u)
                return false;
            rgba.resize(static_cast<size_t>(w) * h * 4u);
            if (!file.read(reinterpret_cast<char *>(rgba.data()), static_cast<std::streamsize>(rgba.size())))
                return false;
            for (size_t i = 0; i < rgba.size(); i += 4u)
            {
                if (redMask != 0x00FF0000u) // stored red first
                    std::swap(rgba[i], rgba[i + 2u]);
                if (alphaMask == 0u)
                    rgba[i + 3u] = 0x80u;
            }
            width = static_cast<int>(w), height = static_cast<int>(h);
            return true;
        }

        // `folders`: one or more folders separated by ';', the first the highest (a mod's pack over the main one). They
        // are looked through from the last, so a file in an earlier one takes the place of the same name in a later one.
        void scan(const std::string &folders)
        {
            std::map<Key, File> found;
            std::vector<std::string> list;
            for (size_t from = 0u; from <= folders.size();)
            {
                const size_t to = std::min(folders.find(';', from), folders.size());
                if (to > from)
                    list.push_back(folders.substr(from, to - from));
                from = to + 1u;
            }
            for (auto folder = list.rbegin(); folder != list.rend(); ++folder)
            {
                std::error_code error;
                for (std::filesystem::recursive_directory_iterator it(*folder, std::filesystem::directory_options::skip_permission_denied, error), end;
                     !error && it != end; it.increment(error))
                {
                    Key key;
                    if (it->is_regular_file(error) && parseName(it->path().stem().string(), key))
                        found[key] = File{it->path(), it->last_write_time(error)};
                }
            }
            std::lock_guard<std::mutex> lock(g_mutex);
            // A file that is new or changed since the last look: load it for the textures already asked for.
            for (const auto &[key, file] : found)
            {
                const auto before = g_files.find(key);
                if (before != g_files.end() && before->second.changed == file.changed)
                    continue;
                for (const auto &[wantedKey, ids] : g_wanted)
                    if (std::get<0>(wantedKey) == std::get<0>(key) && std::get<2>(wantedKey) == std::get<2>(key) &&
                        (std::get<1>(key) == 0u || std::get<1>(key) == std::get<1>(wantedKey)))
                        for (const uint64_t id : ids)
                            g_queue.emplace_back(wantedKey, id);
            }
            g_files = std::move(found);
            g_fileCount = static_cast<uint32_t>(g_files.size());
        }

        // Sends a loaded texture to the graphics card from this thread's context: a texture of all its levels and a fence
        // the view waits on (without waiting: it checks) before it draws with it. Sent from the view's own thread, any
        // texture call could hold the frame 2 to 24 ms, whatever its size (November 18, 2026; 24 to 68 long frames in 21
        // seconds of a fight). False when the texture could not be made: the view then sends it itself.
        bool sendTexture(Loaded &loaded)
        {
            static const TexStorage texStorage = reinterpret_cast<TexStorage>(wglGetProcAddress("glTexStorage2D"));
            if (!texStorage || !g_fenceSync || !g_clientWaitSync || !g_deleteSync)
                return false;
            unsigned int id = 0u;
            glGenTextures(1, &id);
            if (id == 0u)
                return false;
            glBindTexture(0x0DE1u, id);                           // GL_TEXTURE_2D
            glTexParameteri(0x0DE1u, 0x813Du, loaded.count - 1);  // GL_TEXTURE_MAX_LEVEL
            texStorage(0x0DE1u, loaded.count, 0x8058u, loaded.width, loaded.height); // GL_RGBA8
            glPixelStorei(0x0CF5u, 1);                            // GL_UNPACK_ALIGNMENT
            const uint8_t *level = loaded.levels.data();
            for (int i = 0, w = loaded.width, h = loaded.height; i < loaded.count; ++i, w = std::max(1, w / 2), h = std::max(1, h / 2))
                glTexSubImage2D(0x0DE1u, i, 0, 0, w, h, 0x80E1u, 0x8367u, level), level += static_cast<size_t>(w) * h * 4u; // BGRA
            glTexParameteri(0x0DE1u, 0x2801u, 0x2601), glTexParameteri(0x0DE1u, 0x2800u, 0x2601); // bilinear, as the view's own
            glBindTexture(0x0DE1u, 0u);
            loaded.fence = g_fenceSync(0x9117u, 0u); // GL_SYNC_GPU_COMMANDS_COMPLETE
            glFlush();                               // so the fence is reached without the view waiting on it
            if (!loaded.fence)
                return glDeleteTextures(1, &id), false;
            loaded.texture = id;
            loaded.levels = {};
            // One texture at a time on the card: this thread waits (up to 100 ms) until the card has it before the next.
            // Sent back to back, the copies kept the card busy and frames waited 21 to 26 ms for the screen.
            g_clientWaitSync(loaded.fence, 0x1u, 100000000ull); // GL_SYNC_FLUSH_COMMANDS_BIT
            return true;
        }

        void run(std::string folder, void *dc, void *context)
        {
            const bool sending = context && wglMakeCurrent(dc, context);
            if (context && !sending)
                std::fprintf(stderr, "[engine-pack] the loader's own graphics context could not be used: textures are sent by the view\n");
            auto lastScan = std::chrono::steady_clock::time_point{};
            for (;;)
            {
                if (std::chrono::steady_clock::now() - lastScan >= std::chrono::seconds(2))
                    scan(folder), lastScan = std::chrono::steady_clock::now();
                std::pair<Key, uint64_t> next;
                std::filesystem::path path;
                {
                    std::unique_lock<std::mutex> lock(g_mutex);
                    if (g_queue.empty())
                    {
                        g_wake.wait_for(lock, std::chrono::seconds(2));
                        continue;
                    }
                    next = g_queue.front();
                    g_queue.pop_front();
                    const Key *key = fileKey(next.first);
                    if (!key)
                        continue;
                    path = g_files[*key].path;
                }
                Loaded loaded;
                std::vector<uint8_t> rgba;
                if (!readFile(path, loaded.width, loaded.height, rgba))
                {
                    std::fprintf(stderr, "[engine-pack] cannot read %s (32-bit DDS and PNG are handled)\n", path.string().c_str());
                    continue;
                }
                loaded.id = next.second;
                // Never more see-through than the game's own texture. An upscaled pack's alpha is not exact: 7% of the
                // texels of the owner's pack are 127 or 126 where the game's are 128, and the stage's "alpha above 0x7F"
                // test dropped their depth, so what was behind showed through as dots. PCSX2 does not show it because it
                // turns the test off when the game's texture cannot fail it (GSRendererHW, from the texture's alpha range).
                int floor = 0;
                {
                    std::lock_guard<std::mutex> lock(g_mutex);
                    if (const auto it = g_lowestAlpha.find(loaded.id); it != g_lowestAlpha.end())
                        floor = it->second;
                }
                for (size_t i = 3; i < rgba.size(); i += 4u)
                    rgba[i] = static_cast<uint8_t>(std::max<int>(rgba[i], floor)), loaded.lowestAlpha = std::min<int>(loaded.lowestAlpha, rgba[i]);
                loaded.count = buildLevels(rgba.data(), loaded.width, loaded.height, loaded.levels);
                // GODHAND_ENGINE_PACK_LOG=1: a line for each file loaded.
                static const bool log = [] { const char *v = std::getenv("GODHAND_ENGINE_PACK_LOG"); return v && *v == '1'; }();
                if (log)
                    std::fprintf(stderr, "[engine-pack] loaded %s (%d x %d)\n", path.string().c_str(), loaded.width, loaded.height);
                if (sending)
                    sendTexture(loaded);
                ++g_loaded;
                std::lock_guard<std::mutex> lock(g_mutex);
                g_done.push_back(std::move(loaded));
            }
        }
    }

    int buildLevels(const uint8_t *rgba, int width, int height, std::vector<uint8_t> &out)
    {
        out.assign(rgba, rgba + static_cast<size_t>(width) * height * 4u);
        int count = 1;
        size_t from = 0u;
        for (int w = width, h = height; w > 1 || h > 1; ++count)
        {
            const int nw = std::max(1, w / 2), nh = std::max(1, h / 2);
            const size_t to = out.size();
            out.resize(to + static_cast<size_t>(nw) * nh * 4u);
            for (int y = 0; y < nh; ++y)
                for (int x = 0; x < nw; ++x)
                {
                    uint32_t sum[4] = {}, plain[3] = {};
                    for (int k = 0; k < 4; ++k)
                    {
                        const uint8_t *t = &out[from + (static_cast<size_t>(std::min(2 * y + (k >> 1), h - 1)) * w + std::min(2 * x + (k & 1), w - 1)) * 4u];
                        for (int c = 0; c < 3; ++c)
                            sum[c] += t[c] * t[3], plain[c] += t[c];
                        sum[3] += t[3];
                    }
                    uint8_t *texel = &out[to + (static_cast<size_t>(y) * nw + x) * 4u];
                    for (int c = 0; c < 3; ++c)
                        texel[c] = static_cast<uint8_t>(sum[3] != 0u ? (sum[c] + sum[3] / 2u) / sum[3] : (plain[c] + 2u) / 4u);
                    texel[3] = static_cast<uint8_t>((sum[3] + 2u) / 4u);
                }
            from = to, w = nw, h = nh;
        }
        return count;
    }

    void start(const std::string &folder)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_started || folder.empty())
            return;
        g_started = true;
        g_folder = folder;
    }

    void request(const TextureRef &ref)
    {
        if (!ref.packNamed)
            return;
        const Key key{ref.packHash, ref.packPalette, ref.packBits};
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_started)
            return;
        ++g_asked;
        g_wanted[key].insert(ref.id);
        g_lowestAlpha[ref.id] = ref.lowestAlpha;
        if (fileKey(key))
            g_queue.emplace_back(key, ref.id), g_wake.notify_one();
    }

    bool take(Loaded &out)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        // The thread starts here, on the view's thread with its context current: its own context is made to share the
        // view's textures (wglCreateContextAttribsARB with the view's as the one to share with, OpenGL 3.3 core as raylib's).
        if (g_started && !g_threadStarted)
        {
            g_threadStarted = true;
            void *const dc = wglGetCurrentDC(), *const view = wglGetCurrentContext();
            const CreateContext create = reinterpret_cast<CreateContext>(wglGetProcAddress("wglCreateContextAttribsARB"));
            g_fenceSync = reinterpret_cast<FenceSync>(wglGetProcAddress("glFenceSync"));
            g_clientWaitSync = reinterpret_cast<ClientWaitSync>(wglGetProcAddress("glClientWaitSync"));
            g_deleteSync = reinterpret_cast<DeleteSync>(wglGetProcAddress("glDeleteSync"));
            const int core[] = {0x2091, 3, 0x2092, 3, 0x9126, 0x1, 0}; // major, minor, profile: core
            const int any[] = {0x2091, 3, 0x2092, 3, 0};
            void *context = create && dc && view ? create(dc, view, core) : nullptr;
            if (!context && create && dc && view)
                context = create(dc, view, any);
            std::thread(run, g_folder, dc, context).detach();
        }
        if (g_done.empty())
            return false;
        // A texture the thread sent is drawn once the card has it all; until then the game's own is.
        if (void *const fence = g_done.front().fence)
        {
            const unsigned int state = g_clientWaitSync(fence, 0u, 0u);
            if (state == 0x911Bu) // GL_TIMEOUT_EXPIRED: not yet
                return false;
            g_deleteSync(fence);
            g_done.front().fence = nullptr;
            if (state == 0x911Du) // GL_WAIT_FAILED
            {
                glDeleteTextures(1, &g_done.front().texture);
                g_done.pop_front();
                return false;
            }
        }
        out = std::move(g_done.front());
        g_done.pop_front();
        return true;
    }

    void counts(uint32_t &files, uint32_t &asked, uint32_t &loaded)
    {
        files = g_fileCount, asked = g_asked, loaded = g_loaded;
    }
}
