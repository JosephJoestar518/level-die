// Stand-in for the program's ps2_runtime.h while game code is compiled on a player's PC: the processor's registers, and
// the runtime as the few calls the generated code makes, through game_abi.h.
#pragma once
#include "game_abi.h"
#include <immintrin.h>
#include <cstdint>
#include <cstring>
#include <cmath>

#define PS2_FORCEINLINE inline __attribute__((always_inline))
#include "ps2_memory_map.inl"
#include "ps2_address.inl"
#include "r5900_context.inl"

enum PS2Exception
{
    EXCEPTION_TLB_REFILL = 0x02, EXCEPTION_ADDRESS_ERROR_LOAD = 0x04, EXCEPTION_ADDRESS_ERROR_STORE = 0x05, EXCEPTION_SYSCALL = 0x08,
    EXCEPTION_BREAKPOINT = 0x09, EXCEPTION_RESERVED_INSTRUCTION = 0x0A, EXCEPTION_INTEGER_OVERFLOW = 0x0C, EXCEPTION_TRAP = 0x0D,
};

extern const LdHost *g_host;

inline uint32_t getRegU32(const R5900Context *ctx, int reg)
{
    // Check if reg is valid (0-31)
    if (reg < 0 || reg > 31)
        return 0;
    if (reg == 0)
        return 0;
    return static_cast<uint32_t>(_mm_extract_epi32(ctx->r[reg], 0));
}

inline void ps2TraceGuestWrite(uint8_t *, uint32_t, uint32_t, uint64_t, uint64_t, const char *, const R5900Context *) {}

class PS2Runtime
{
public:
    using RecompiledFunction = LdFunction;
    enum class GuestBranchKind { DirectJump, DirectCall, IndirectJump, IndirectCall, Return };

    bool dispatchGuestBranch(uint8_t *m, R5900Context *c, uint32_t t, uint32_t s, uint32_t f, GuestBranchKind k, const char *n)
    { return g_host->branch(this, m, c, t, s, f, static_cast<uint32_t>(k), n); }
    bool eeCheckpointDue(uint32_t cycles = 32u) { return g_host->checkpointDue(this, cycles); }
    void handleBreak(uint8_t *m, R5900Context *c) { g_host->breakpoint(this, m, c); }
    bool handleSyscall(uint8_t *m, R5900Context *c, uint32_t id) { return g_host->syscall(this, m, c, id); }
    void SignalException(R5900Context *c, PS2Exception e) { g_host->exception(this, c, e); }
    void clearLLBit(R5900Context *c) { g_host->clearLink(this, c); }
    uint8_t Load8(uint8_t *m, R5900Context *c, uint32_t a) { return static_cast<uint8_t>(g_host->load(this, m, c, a, 1u)); }
    uint16_t Load16(uint8_t *m, R5900Context *c, uint32_t a) { return static_cast<uint16_t>(g_host->load(this, m, c, a, 2u)); }
    uint32_t Load32(uint8_t *m, R5900Context *c, uint32_t a) { return static_cast<uint32_t>(g_host->load(this, m, c, a, 4u)); }
    uint64_t Load64(uint8_t *m, R5900Context *c, uint32_t a) { return g_host->load(this, m, c, a, 8u); }
    void Store8(uint8_t *m, R5900Context *c, uint32_t a, uint8_t v) { g_host->store(this, m, c, a, v, 1u); }
    void Store16(uint8_t *m, R5900Context *c, uint32_t a, uint16_t v) { g_host->store(this, m, c, a, v, 2u); }
    void Store32(uint8_t *m, R5900Context *c, uint32_t a, uint32_t v) { g_host->store(this, m, c, a, v, 4u); }
    void Store64(uint8_t *m, R5900Context *c, uint32_t a, uint64_t v) { g_host->store(this, m, c, a, v, 8u); }
    void Store128(uint8_t *m, R5900Context *c, uint32_t a, __m128i v) { g_host->store128(this, m, c, a, &v); }
    static PS2_FORCEINLINE bool isSpecialAddress(uint32_t a) { return Ps2IsSpecialAddress(a); }
};

inline __m128i ps2xLoad128(PS2Runtime *r, uint8_t *m, R5900Context *c, uint32_t a)
{
    __m128i v;
    g_host->load128(r, m, c, a, &v);
    return v;
}
