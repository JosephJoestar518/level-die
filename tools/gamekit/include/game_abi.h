// The line between the program (Level Die.exe, no game code in it) and the player's own game code (game.dll, made on
// their PC from their disc). Plain C types only, so the two sides can come from different compilers.
#pragma once
#include <stdint.h>

struct R5900Context;
class PS2Runtime;

#define LD_GAME_ABI 1u

typedef void (*LdFunction)(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime);

// What the game code calls in the program.
struct LdHost
{
    uint32_t abi, contextSize;
    bool (*branch)(PS2Runtime *, uint8_t *rdram, R5900Context *, uint32_t target, uint32_t source, uint32_t fallthrough, uint32_t kind, const char *name);
    bool (*checkpointDue)(PS2Runtime *, uint32_t cycles);
    void (*breakpoint)(PS2Runtime *, uint8_t *rdram, R5900Context *);
    bool (*syscall)(PS2Runtime *, uint8_t *rdram, R5900Context *, uint32_t id);
    void (*exception)(PS2Runtime *, R5900Context *, uint32_t what);
    void (*clearLink)(PS2Runtime *, R5900Context *);
    void (*unimplemented)(const char *name, uint8_t *rdram, R5900Context *, PS2Runtime *);
    uint64_t (*load)(PS2Runtime *, uint8_t *rdram, R5900Context *, uint32_t address, uint32_t bytes);
    void (*store)(PS2Runtime *, uint8_t *rdram, R5900Context *, uint32_t address, uint64_t value, uint32_t bytes);
    void (*load128)(PS2Runtime *, uint8_t *rdram, R5900Context *, uint32_t address, void *into);
    void (*store128)(PS2Runtime *, uint8_t *rdram, R5900Context *, uint32_t address, const void *from);
    // The 3D unit (runtime/ps2xRuntime/src/lib/vu/ps2_vu1_impl.inl): its state is shared, these stay in the program.
    uint32_t vu1Size, vu1ContextSize;
    void (*vu1KickAdvance)(void *vu, uint64_t cycles);
    uint64_t (*vu1KickRun)(void *vu, uint64_t cycles);
    void (*vu1KickStart)(void *vu, void *context, uint64_t cycle, int32_t address);
    void (*vu1Lower)(void *vu, void *context, uint64_t cycle, uint32_t lower, uint32_t upper);
    uint8_t (*vu1Run)(void *vu, const void *args, const void *table, uint32_t entries);
    void (*vu1Register)(uint64_t image, const void *program);
    void (*fail)(const char *text); // throws std::runtime_error
};

// Table slots first .. first + count - 1 (guest address tableBase + 4 * slot) all enter this function.
struct LdRun
{
    uint32_t first, count;
    LdFunction function;
};

// What the game code gives the program.
struct LdGame
{
    uint32_t abi, contextSize;
    uint32_t tableBase, tableEnd, tableSlots;
    uint32_t runCount;
    const LdRun *runs;
    const void *const *modules; // godhand::ModulePack, one per room or menu file of the disc
    uint64_t moduleCount;
    void (*registerVu1)(); // names every compiled 3D program to the host's vu1Register
};

typedef const LdGame *(*LdGameEntry)(const LdHost *host); // exported by game.dll as "ld_game"
