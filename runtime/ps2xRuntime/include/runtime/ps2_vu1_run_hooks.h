#pragma once

#include <cstdint>
#include <vector>

// Hooks around every VU1 program run, for a game port that knows its VU1 programs (God Hand: src/godhand/vu1_cull.cpp).
// Nothing is called unless a port sets them.
namespace ps2x::vu1hooks
{
    enum class Action
    {
        Run,          // as without the hooks
        RunAndReport, // run, then call `after` with the GIF packets the run kicked (they still go to the GS)
        // Do not run: the port draws this job itself and nothing else needs the run. The VU1 state stays as it is (also
        // the address a later continue resumes at), so only for runs whose results nothing later reads.
        Skip,
    };

    struct Hooks
    {
        // Before each start (MSCAL: isStart) or continue (MSCNT) of a VU1 program, on the thread that runs VU1.
        // vuCode / vuData are VU1's micro and data memory; codeGeneration changes whenever the micro memory is written.
        Action (*before)(const uint8_t *vuCode, uint32_t codeSize, uint64_t codeGeneration, const uint8_t *vuData, uint32_t pc,
                         uint32_t top, bool isStart) = nullptr;
        void (*after)(const std::vector<std::vector<uint8_t>> &packets) = nullptr;
    };

    // Before the game starts.
    void set(const Hooks &hooks);
}
