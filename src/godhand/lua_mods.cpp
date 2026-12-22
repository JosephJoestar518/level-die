// Script mods: Lua 5.4 in a sandbox (lua_mods.h). The scripts run on the EE thread at each field, from the patch
// system's frame hook, so they see the game's memory as the patches do, between two of its frames.
#include "godhand/lua_mods.h"
#include "godhand/log.h"
#include "runtime/ps2_display_options.h"
#include "runtime/ps2_pnach.h"

#if GODHAND_HAS_LUA
#include "lua.hpp"
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <type_traits>

namespace godhand::lua
{
    std::string joinScripts(const std::vector<Script> &scripts)
    {
        std::string text;
        for (const Script &script : scripts)
            text += (text.empty() ? "" : ";") + script.mod + "|" + script.file;
        return text;
    }

    std::vector<Script> splitScripts(const std::string &text)
    {
        std::vector<Script> scripts;
        for (size_t at = 0u; at < text.size();)
        {
            const size_t end = std::min(text.find(';', at), text.size());
            const std::string entry = text.substr(at, end - at);
            if (const size_t bar = entry.find('|'); bar != std::string::npos && bar > 0u && bar + 1u < entry.size())
                scripts.push_back({entry.substr(0u, bar), entry.substr(bar + 1u)});
            at = end + 1u;
        }
        return scripts;
    }

#if !GODHAND_HAS_LUA
    // Built without Lua (no _deps/lua-src): script mods are off; the Mods tab says so.
    void install(PS2Runtime &) { GH_INFO(Game, "lua scripting not built in (no Lua source when this was built)"); }
    bool enabled() { return false; }
    void setScripts(const std::vector<Script> &) {}
    std::vector<std::string> log(const std::string &) { return {}; }
#else
    namespace
    {
        constexpr size_t kMemoryLimit = 16u << 20; // bytes per script
        constexpr int kStepLimit = 1'000'000;      // Lua VM instructions per call (a few milliseconds)
        constexpr int kHookEvery = 1000;           // the step count is checked every this many instructions
        constexpr uint32_t kRamSize = 32u << 20;   // the PS2's main memory
        constexpr size_t kScriptLimit = 1u << 20;  // the largest .lua file read
        constexpr size_t kLogLines = 50u;

        struct Running
        {
            Script script;
            lua_State *state = nullptr;
            size_t memory = 0u;
            int steps = 0;
            int onFrame = LUA_NOREF;
            bool failed = false;
        };

        bool g_enabled = false;
        uint8_t *g_rdram = nullptr;
        int g_fieldsPerSecond = 60;
        std::mutex g_mutex; // the pending list and the logs (any thread)
        std::vector<Script> g_pending;
        bool g_hasPending = false;
        std::map<std::string, std::vector<std::string>> g_logs;
        std::vector<std::unique_ptr<Running>> g_running; // EE thread only
        uint64_t g_field = 0u;
        int g_messageFields = 0; // fields until a script's message at the top is cleared

        void addLog(const std::string &mod, std::string line)
        {
            GH_INFO(Game, "lua " << mod << ": " << line);
            std::lock_guard<std::mutex> lock(g_mutex);
            std::vector<std::string> &lines = g_logs[mod];
            lines.push_back(std::move(line));
            if (lines.size() > kLogLines)
                lines.erase(lines.begin());
        }

        Running &self(lua_State *state)
        {
            void *user = nullptr;
            lua_getallocf(state, &user);
            return *static_cast<Running *>(user);
        }

        // Every allocation of a script's state, held to kMemoryLimit (Lua turns a refused one into "not enough memory").
        void *allocate(void *user, void *block, size_t oldSize, size_t newSize)
        {
            Running &run = *static_cast<Running *>(user);
            const size_t old = block ? oldSize : 0u; // without a block, oldSize is the kind of object
            if (newSize == 0u)
            {
                run.memory -= old;
                std::free(block);
                return nullptr;
            }
            if (run.memory - old + newSize > kMemoryLimit)
                return nullptr;
            void *moved = std::realloc(block, newSize);
            if (moved)
                run.memory = run.memory - old + newSize;
            return moved;
        }

        void countSteps(lua_State *state, lua_Debug *)
        {
            Running &run = self(state);
            run.steps += kHookEvery;
            if (run.steps > kStepLimit)
                luaL_error(state, "it ran too long in one go (more than %d steps)", kStepLimit);
        }

        // A guest address from the script: main memory (0x00000000) or one of its views the game uses (uncached
        // 0x20000000, uncached accelerated 0x30000000, KSEG0 0x80000000, KSEG1 0xA0000000), inside its 32 MB and aligned
        // to the size. Anything else is an error, not a fold onto memory.
        uint32_t guestAddress(lua_State *state, int argument, uint32_t size)
        {
            const lua_Integer value = luaL_checkinteger(state, argument);
            const uint32_t segment = static_cast<uint32_t>(value) & 0xF0000000u;
            const uint32_t address = static_cast<uint32_t>(value) & 0x0FFFFFFFu;
            const bool view = segment == 0u || segment == 0x20000000u || segment == 0x30000000u || segment == 0x80000000u ||
                              segment == 0xA0000000u;
            if (value < 0 || value > 0xFFFFFFFFll || !view || address > kRamSize - size || (address & (size - 1u)) != 0u)
            {
                char why[96]; // lua_pushfstring has no %X
                std::snprintf(why, sizeof(why), "address 0x%08llX is outside the game's memory or not aligned to %u bytes",
                              static_cast<unsigned long long>(value), static_cast<unsigned>(size));
                luaL_error(state, "%s", why);
            }
            return address;
        }

        template <typename T>
        int readGuest(lua_State *state)
        {
            T value;
            std::memcpy(&value, g_rdram + guestAddress(state, 1, sizeof(T)), sizeof(T));
            if constexpr (std::is_floating_point_v<T>)
                lua_pushnumber(state, value);
            else
                lua_pushinteger(state, static_cast<lua_Integer>(value));
            return 1;
        }

        template <typename T>
        int writeGuest(lua_State *state)
        {
            const uint32_t address = guestAddress(state, 1, sizeof(T));
            T value;
            if constexpr (std::is_floating_point_v<T>)
                value = static_cast<T>(luaL_checknumber(state, 2));
            else
                value = static_cast<T>(static_cast<uint64_t>(luaL_checkinteger(state, 2)));
            std::memcpy(g_rdram + address, &value, sizeof(T));
            return 0;
        }

        // game.log(...) and print(...): the values as tostring shows them, a space between, into the mod's log.
        int logLine(lua_State *state)
        {
            std::string line;
            for (int i = 1, count = lua_gettop(state); i <= count; ++i)
            {
                size_t length = 0u;
                const char *text = luaL_tolstring(state, i, &length);
                line += (i > 1 ? " " : "") + std::string(text, length);
                lua_pop(state, 1);
            }
            addLog(self(state).script.mod, line);
            return 0;
        }

        // game.on_frame(function(field) ... end): called at every field from now on (one function per script).
        int onFrame(lua_State *state)
        {
            luaL_checktype(state, 1, LUA_TFUNCTION);
            Running &run = self(state);
            luaL_unref(state, LUA_REGISTRYINDEX, run.onFrame);
            lua_pushvalue(state, 1);
            run.onFrame = luaL_ref(state, LUA_REGISTRYINDEX);
            return 0;
        }

        int field(lua_State *state)
        {
            lua_pushinteger(state, static_cast<lua_Integer>(g_field));
            return 1;
        }

        int fieldsPerSecond(lua_State *state)
        {
            lua_pushinteger(state, g_fieldsPerSecond);
            return 1;
        }

        // game.message(text [, seconds = 3]): the line at the top of the screen.
        int message(lua_State *state)
        {
            const char *text = luaL_checkstring(state, 1);
            const lua_Number seconds = luaL_optnumber(state, 2, 3.0);
            ps2_host_display::setOverlayNote(text);
            g_messageFields = std::max(1, static_cast<int>(seconds * g_fieldsPerSecond));
            return 0;
        }

        bool call(Running &run, int arguments)
        {
            run.steps = 0;
            if (lua_pcall(run.state, arguments, 0, 0) == LUA_OK)
                return true;
            const char *why = lua_tostring(run.state, -1);
            addLog(run.script.mod, "Stopped: " + std::string(why ? why : "an error"));
            lua_pop(run.state, 1);
            run.failed = true;
            return false;
        }

        std::string fileName(const Script &script)
        {
            return std::filesystem::path(script.file).filename().string();
        }

        void stop(Running &run)
        {
            if (run.state)
                lua_close(run.state);
            run.state = nullptr;
            addLog(run.script.mod, "Turned off " + fileName(run.script) + ".");
        }

        std::unique_ptr<Running> start(const Script &script)
        {
            auto run = std::make_unique<Running>();
            run->script = script;
            const std::string name = fileName(script);
            std::ifstream input(std::filesystem::path(script.file), std::ios::binary);
            std::stringstream buffer;
            buffer << input.rdbuf();
            const std::string source = buffer.str();
            if (!input || source.size() > kScriptLimit)
            {
                addLog(script.mod, "Could not read " + name + (source.size() > kScriptLimit ? " (over 1 MB)." : "."));
                run->failed = true;
                return run;
            }
            lua_State *state = lua_newstate(&allocate, run.get());
            if (!state)
            {
                addLog(script.mod, "Could not start Lua for " + name + ".");
                run->failed = true;
                return run;
            }
            run->state = state;
            static const luaL_Reg kLibraries[] = {{LUA_GNAME, luaopen_base},      {LUA_TABLIBNAME, luaopen_table},
                                                  {LUA_STRLIBNAME, luaopen_string}, {LUA_MATHLIBNAME, luaopen_math},
                                                  {LUA_UTF8LIBNAME, luaopen_utf8},  {LUA_COLIBNAME, luaopen_coroutine}};
            for (const luaL_Reg &library : kLibraries)
            {
                luaL_requiref(state, library.name, library.func, 1);
                lua_pop(state, 1);
            }
            // The sandbox: nothing that reads files or loads code other than the script itself (bytecode can break Lua).
            for (const char *global : {"dofile", "loadfile", "load", "collectgarbage"})
            {
                lua_pushnil(state);
                lua_setglobal(state, global);
            }
            lua_getglobal(state, LUA_STRLIBNAME);
            lua_pushnil(state);
            lua_setfield(state, -2, "dump");
            lua_pop(state, 1);
            lua_pushcfunction(state, &logLine);
            lua_setglobal(state, "print");
            static const luaL_Reg kGame[] = {{"log", &logLine},
                                             {"on_frame", &onFrame},
                                             {"field", &field},
                                             {"fields_per_second", &fieldsPerSecond},
                                             {"message", &message},
                                             {"read8", &readGuest<uint8_t>},
                                             {"read16", &readGuest<uint16_t>},
                                             {"read32", &readGuest<uint32_t>},
                                             {"readf", &readGuest<float>},
                                             {"write8", &writeGuest<uint8_t>},
                                             {"write16", &writeGuest<uint16_t>},
                                             {"write32", &writeGuest<uint32_t>},
                                             {"writef", &writeGuest<float>},
                                             {nullptr, nullptr}};
            luaL_newlib(state, kGame);
            lua_pushinteger(state, 1);
            lua_setfield(state, -2, "api"); // the mod format (mod.json "api")
            lua_setglobal(state, "game");
            lua_sethook(state, &countSteps, LUA_MASKCOUNT, kHookEvery);
            addLog(script.mod, "Started " + name + ".");
            if (luaL_loadbufferx(state, source.data(), source.size(), ("@" + name).c_str(), "t") != LUA_OK)
            {
                const char *why = lua_tostring(state, -1);
                addLog(script.mod, "Stopped: " + std::string(why ? why : "it could not be read"));
                lua_pop(state, 1);
                run->failed = true;
                return run;
            }
            call(*run, 0);
            return run;
        }

        // Starts and stops scripts to match the list (EE thread).
        void apply(const std::vector<Script> &wanted)
        {
            std::vector<std::unique_ptr<Running>> next;
            for (const Script &script : wanted)
            {
                const auto it = std::find_if(g_running.begin(), g_running.end(), [&](const auto &run) { return run && run->script == script; });
                if (it != g_running.end())
                    next.push_back(std::move(*it));
                else
                    next.push_back(start(script));
            }
            for (auto &run : g_running)
                if (run)
                    stop(*run);
            g_running = std::move(next);
        }

        void frame()
        {
            ++g_field;
            if (g_messageFields > 0 && --g_messageFields == 0)
                ps2_host_display::setOverlayNote("");
            std::vector<Script> wanted;
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if ((changed = g_hasPending))
                {
                    wanted = g_pending;
                    g_hasPending = false;
                }
            }
            if (changed)
                apply(wanted);
            for (auto &run : g_running)
                if (run->state && !run->failed && run->onFrame != LUA_NOREF)
                {
                    lua_rawgeti(run->state, LUA_REGISTRYINDEX, run->onFrame);
                    lua_pushinteger(run->state, static_cast<lua_Integer>(g_field));
                    call(*run, 1);
                }
        }
    }

    bool enabled()
    {
        return g_enabled;
    }

    void setScripts(const std::vector<Script> &scripts)
    {
        if (!g_enabled)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_pending = scripts;
        g_hasPending = true;
    }

    std::vector<std::string> log(const std::string &mod)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        const auto it = g_logs.find(mod);
        return it != g_logs.end() ? it->second : std::vector<std::string>{};
    }

    void install(PS2Runtime &runtime)
    {
        if (const char *off = std::getenv("GODHAND_LUA"); off && *off == '0')
            return;
        g_rdram = runtime.memory().getRDRAM();
        if (!g_rdram)
            return;
        const char *fps = std::getenv("GODHAND_FPS");
        g_fieldsPerSecond = fps && std::atoi(fps) == 120 ? 120 : 60;
        g_enabled = true;
        if (const char *list = std::getenv("GODHAND_MODS_LUA"); list && *list)
            setScripts(splitScripts(list));
        ps2x::pnach::addFrameHook(&frame);
        GH_INFO(Game, "lua scripting on (" << LUA_RELEASE << ")");
    }
#endif
}
