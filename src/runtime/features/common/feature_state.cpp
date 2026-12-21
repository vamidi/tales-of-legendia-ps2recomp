// Definitions for the shared feature state declared in feature_state.h.
// See that header for the meaning and writer/reader of each entry.

#include "feature_state.h"

#include "runtime/tol_env.h"

namespace
{
    // Small fixed-capacity list: registration happens once at install time, while invocation runs on
    // every guest frame and must stay allocation-free.
    constexpr size_t kMaxFeatureHooks = 8u;

    template <typename Hook>
    struct HookTable
    {
        Hook hooks[kMaxFeatureHooks] = {};
        size_t count = 0u;
    };

    HookTable<tol::state::GuestFrameStartHook> gGuestFrameStartHooks;
    HookTable<tol::state::GuestInterruptHook> gGuestInterruptHooks;
} // namespace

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

    bool addGuestFrameStartHook(GuestFrameStartHook hook)
    {
        if (hook == nullptr || gGuestFrameStartHooks.count >= kMaxFeatureHooks)
            return false;
        gGuestFrameStartHooks.hooks[gGuestFrameStartHooks.count++] = hook;
        return true;
    }

    void runGuestFrameStartHooks(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        for (size_t i = 0u; i < gGuestFrameStartHooks.count; ++i)
            gGuestFrameStartHooks.hooks[i](runtime, rdram, ctx);
    }

    bool addGuestInterruptHook(GuestInterruptHook hook)
    {
        if (hook == nullptr || gGuestInterruptHooks.count >= kMaxFeatureHooks)
            return false;
        gGuestInterruptHooks.hooks[gGuestInterruptHooks.count++] = hook;
        return true;
    }

    void runGuestInterruptHooks(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        for (size_t i = 0u; i < gGuestInterruptHooks.count; ++i)
            gGuestInterruptHooks.hooks[i](runtime, rdram, ctx);
    }
} // namespace tol::state
