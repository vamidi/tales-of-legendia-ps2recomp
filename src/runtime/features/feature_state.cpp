// Definitions for the shared feature state declared in feature_state.h.
// See that header for the meaning and writer/reader of each entry.

#include "feature_state.h"

#include "runtime/tol_env.h"

namespace tol::state
{
    PS2Runtime *runtimeInstance = nullptr;
    uint8_t *rdramBase = nullptr;

    std::atomic<bool> hostMovieRequested{false};
    std::atomic<bool> hostMovieActive{false};
    std::atomic<bool> hostMovieEnded{false};
    std::atomic<bool> hostMovieCleared{false};

    std::atomic<bool> movieLoaderBuilt{false};
    std::atomic<uint32_t> movieSceneManager{0u};
    std::atomic<bool> titleChainQueued{false};
    std::atomic<bool> movieShowQueued{false};
    std::atomic<bool> movieShowRan{false};
    uint32_t movieObj = 0u;

    std::atomic<uint32_t> loaderStateAddr{0u};
    std::atomic<int32_t> busySleeperTid{0};

    uint32_t frameTicks = 0u;

    bool titlePhaseActive()
    {
        // TOL_TITLE_AFTER_EOF=1: wait for the real EOF instead of the 2-second early release so the
        // title chain never overlaps the still-presented host film.
        if (tol::env::present("TOL_TITLE_AFTER_EOF"))
            return hostMovieCleared.load(std::memory_order_relaxed);
        return hostMovieEnded.load(std::memory_order_relaxed);
    }
} // namespace tol::state
