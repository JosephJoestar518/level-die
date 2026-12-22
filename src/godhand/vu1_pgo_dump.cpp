// Only in the training build of -DGODHAND_VU1_PGO=generate. Writes the VU1 code's profile counters from a thread after
// GODHAND_PGO_DUMP_SECONDS (default 150), because the normal write at exit can be lost to the PCSX2 shutdown abort.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

extern "C" int __llvm_profile_write_file(void);

namespace
{
    const bool g_dumpStarted = []
    {
        std::thread([]
                    {
                        const char *value = std::getenv("GODHAND_PGO_DUMP_SECONDS");
                        std::this_thread::sleep_for(std::chrono::seconds(value && *value ? std::atoi(value) : 150));
                        std::fprintf(stderr, "[vu1-pgo] wrote the profile: %d\n", __llvm_profile_write_file());
                    })
            .detach();
        return true;
    }();
}
