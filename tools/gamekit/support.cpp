// The few things a compiler expects from a C library, and game.dll's one export.
#define LD_GAME_KIT
#include "ps2_runtime.h"
#include "ps2_vu1_impl.inl"

const LdHost *g_host = nullptr;
extern const LdGame g_game;

void registerVu1CompiledProgram(uint64_t image, VU1InterpreterAccess::CompiledProgram program)
{
    g_host->vu1Register(image, reinterpret_cast<const void *>(program));
}

extern "C"
{
    int _fltused = 0;

#pragma function(memcpy, memset, memmove)
    void *memcpy(void *to, const void *from, size_t n)
    {
        void *start = to;
        __asm__ volatile("rep movsb" : "+D"(to), "+S"(from), "+c"(n) : : "memory");
        return start;
    }
    void *memset(void *to, int v, size_t n)
    {
        void *start = to;
        __asm__ volatile("rep stosb" : "+D"(to), "+c"(n) : "a"(v) : "memory");
        return start;
    }

    // Touches each page of a large stack frame in turn, as Windows asks; the size is in rax and every register is kept.
    __attribute__((naked)) void __chkstk()
    {
        __asm__("pushq %rcx\n pushq %rax\n cmpq $0x1000, %rax\n leaq 24(%rsp), %rcx\n jb 2f\n"
                "1: subq $0x1000, %rcx\n testq %rcx, (%rcx)\n subq $0x1000, %rax\n cmpq $0x1000, %rax\n ja 1b\n"
                "2: subq %rax, %rcx\n testq %rcx, (%rcx)\n popq %rax\n popq %rcx\n retq");
    }

    __declspec(dllexport) const LdGame *ld_game(const LdHost *host)
    {
        if (host->abi != LD_GAME_ABI || host->contextSize != sizeof(R5900Context) ||
            host->vu1Size != sizeof(VU1Interpreter) || host->vu1ContextSize != sizeof(Vu1FastCtx))
            return nullptr;
        g_host = host;
        return &g_game;
    }
}
