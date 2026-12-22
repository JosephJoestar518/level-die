// Level Die without game code in it (GODHAND_GAME_DLL): the player's own game code comes from game.dll, which the setup
// makes on their PC from their disc (tools/gamekit). This fills the tables the generated code fills in a full build.
#include "godhand/game_library.h"

#include "godhand/module_registry.h"
#include "ps2_vu1_impl.inl"
#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "../../tools/gamekit/include/game_abi.h"

#define NOMINMAX
#include <windows.h>
#include <stdexcept>

namespace
{
    constexpr uint32_t kBase = 0x100000u, kEnd = 0x3fdd44u, kSlots = (kEnd - kBase) / 4u; // the disc's program: SLUS-21503
}

extern const uint32_t g_ps2RecompiledFunctionTableBase = kBase;
extern const uint32_t g_ps2RecompiledFunctionTableEnd = kEnd;
extern const uint32_t g_ps2RecompiledFunctionTableSlotCount = kSlots;
PS2Runtime::RecompiledFunction g_ps2RecompiledFunctionTable[kSlots] = {};

namespace
{
    const LdGame *g_game = nullptr;

    const LdHost kHost = {
        LD_GAME_ABI, sizeof(R5900Context),
        [](PS2Runtime *r, uint8_t *m, R5900Context *c, uint32_t target, uint32_t source, uint32_t next, uint32_t kind, const char *name)
        { return r->dispatchGuestBranch(m, c, target, source, next, static_cast<PS2Runtime::GuestBranchKind>(kind), name); },
        [](PS2Runtime *r, uint32_t cycles) { return r->eeCheckpointDue(cycles); },
        [](PS2Runtime *r, uint8_t *m, R5900Context *c) { r->handleBreak(m, c); },
        [](PS2Runtime *r, uint8_t *m, R5900Context *c, uint32_t id) { return r->handleSyscall(m, c, id); },
        [](PS2Runtime *r, R5900Context *c, uint32_t what) { r->SignalException(c, static_cast<PS2Exception>(what)); },
        [](PS2Runtime *r, R5900Context *c) { r->clearLLBit(c); },
        [](const char *name, uint8_t *m, R5900Context *c, PS2Runtime *r) { ps2_stubs::TODO_NAMED(name, m, c, r); },
        [](PS2Runtime *r, uint8_t *m, R5900Context *c, uint32_t a, uint32_t bytes) -> uint64_t
        {
            switch (bytes)
            {
            case 1u: return r->Load8(m, c, a);
            case 2u: return r->Load16(m, c, a);
            case 4u: return r->Load32(m, c, a);
            default: return r->Load64(m, c, a);
            }
        },
        [](PS2Runtime *r, uint8_t *m, R5900Context *c, uint32_t a, uint64_t v, uint32_t bytes)
        {
            switch (bytes)
            {
            case 1u: return r->Store8(m, c, a, static_cast<uint8_t>(v));
            case 2u: return r->Store16(m, c, a, static_cast<uint16_t>(v));
            case 4u: return r->Store32(m, c, a, static_cast<uint32_t>(v));
            default: return r->Store64(m, c, a, v);
            }
        },
        [](PS2Runtime *r, uint8_t *m, R5900Context *c, uint32_t a, void *into)
        { _mm_storeu_si128(static_cast<__m128i *>(into), ps2xLoad128(r, m, c, a)); },
        [](PS2Runtime *r, uint8_t *m, R5900Context *c, uint32_t a, const void *from)
        { r->Store128(m, c, a, _mm_loadu_si128(static_cast<const __m128i *>(from))); },
        sizeof(VU1Interpreter), sizeof(Vu1FastCtx),
        [](void *vu, uint64_t cycles) { VU1InterpreterAccess::xgkickAdvance(*static_cast<VU1Interpreter *>(vu), cycles); },
        [](void *vu, uint64_t cycles) { return VU1InterpreterAccess::xgkickRun(*static_cast<VU1Interpreter *>(vu), cycles); },
        [](void *vu, void *context, uint64_t cycle, int32_t address)
        { VU1InterpreterAccess::xgkickStart(*static_cast<VU1Interpreter *>(vu), *static_cast<Vu1FastCtx *>(context), cycle, address); },
        [](void *vu, void *context, uint64_t cycle, uint32_t lower, uint32_t upper)
        { VU1InterpreterAccess::genericLower(*static_cast<VU1Interpreter *>(vu), *static_cast<Vu1FastCtx *>(context), cycle, lower, upper); },
        [](void *vu, const void *args, const void *table, uint32_t entries)
        {
            return static_cast<uint8_t>(VU1InterpreterAccess::runFast(*static_cast<VU1Interpreter *>(vu), *static_cast<const Vu1RunArgs *>(args),
                                                                    static_cast<const VU1InterpreterAccess::FastBlock *>(table), entries));
        },
        [](uint64_t image, const void *program)
        { registerVu1CompiledProgram(image, reinterpret_cast<VU1InterpreterAccess::CompiledProgram>(const_cast<void *>(program))); },
        [](const char *text) { throw std::runtime_error(text); },
    };
}

namespace godhand
{
    bool loadGameLibrary(const std::filesystem::path &folder)
    {
        const HMODULE library = LoadLibraryW((folder / L"game.dll").c_str());
        const auto entry = library ? reinterpret_cast<LdGameEntry>(GetProcAddress(library, "ld_game")) : nullptr;
        const LdGame *game = entry ? entry(&kHost) : nullptr;
        if (!game || game->abi != LD_GAME_ABI || game->contextSize != sizeof(R5900Context) || game->tableBase != kBase || game->tableSlots != kSlots)
            return false;
        for (uint32_t i = 0; i < game->runCount; ++i)
        {
            const LdRun &run = game->runs[i];
            if (run.first > kSlots || run.count > kSlots - run.first)
                return false;
            for (uint32_t slot = run.first; slot < run.first + run.count; ++slot)
                g_ps2RecompiledFunctionTable[slot] = run.function;
        }
        g_game = game;
        return true;
    }

    const ModulePack *const *modulePacks(size_t &count)
    {
        count = g_game ? static_cast<size_t>(g_game->moduleCount) : 0u;
        return g_game ? reinterpret_cast<const ModulePack *const *>(g_game->modules) : nullptr;
    }
}

void registerGeneratedVu1Programs()
{
    if (g_game)
        g_game->registerVu1();
}
