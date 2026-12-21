#pragma once

// Shared state for the per-game feature modules under src/runtime/features/.
//
// Why this file exists
// --------------------
// tol_overrides.cpp grew as one 16k-line translation unit: the boot logos, the opening movie, the
// title screen, the SIF/file/DVCI services and hundreds of opt-in probes all shared local `static`
// variables in one anonymous namespace. Splitting a feature into its own .cpp means those shared
// values need one documented home. Only values that are genuinely used by more than one module
// live here; everything else stays local to its feature.
//
// Each value is documented with: who writes it, who reads it, and what guest address/meaning it
// represents. All "atomic" flags are relaxed because they are hints/counters shared with the host
// movie worker thread, not synchronisation primitives for guest memory.

#include <atomic>
#include <cstdint>

class PS2Runtime;
struct R5900Context;

namespace tol::state
{
    // -------------------------------------------------------------------------------------------------
    // Runtime / RDRAM pointers
    // -------------------------------------------------------------------------------------------------
    // Set once at tol::installOverrides() so the per-VBlank pump and the host-movie worker have the
    // live runtime without waiting for the first guest service call. gTolRdramBase is the guest's
    // 32 MB RDRAM backing buffer (PS2Memory::getRDRAM()); guest code is never dereferenced directly.
    extern PS2Runtime *runtimeInstance;
    extern uint8_t *rdramBase;

    // -------------------------------------------------------------------------------------------------
    // Opening movie / movie-stage lifecycle
    // -------------------------------------------------------------------------------------------------
    // Set when the guest opens "MOVIE.MBS" through the ioman file service (TOL_HOST_MOVIE_EARLY=1
    // uses it as the trigger). The default host-movie path waits for movieLoaderBuilt instead.
    extern std::atomic<bool> hostMovieRequested;
    // True while host-side decoded frames are being presented in place of the guest GS image.
    // The runtime's present loop reads this through g_tolHostMovieActiveFn.
    extern std::atomic<bool> hostMovieActive;
    // True once the host decoder has reached the end of the film (or its 2-second early release).
    // Used by the title-screen probes / TOL_TITLE_* gates to decide the film phase is over.
    extern std::atomic<bool> hostMovieEnded;
    // True only after the host decoder actually cleared (real EOF). TOL_TITLE_AFTER_EOF=1 uses this
    // stricter condition instead of hostMovieEnded.
    extern std::atomic<bool> hostMovieCleared;

    // Set by the movie-loader build wrapper (tol_overrides.cpp, loaderBuildProbe) when guest object
    // 0x0063D890 has been given the movie-phase vtable 0x003D47D0 by FUN_00206000.
    // This is the "the logo cards are over, the opening movie starts" marker: the port's host
    // movie worker waits for it before showing the film, and movieLoopProbe redirects the fallback
    // wait node (0x2055B0) to the reference update (0x206310) only after it is set.
    extern std::atomic<bool> movieLoaderBuilt;

    // Scene manager pointer (movie-stage object +0x14) captured by movieUpdateGuard while the stage
    // object is alive. The title-chain starter (FUN_003353C0) needs it after the film.
    extern std::atomic<uint32_t> movieSceneManager;

    // TOL_TITLE_CHAIN: makes sure FUN_003353C0 is queued at most once.
    extern std::atomic<bool> titleChainQueued;

    // TOL_MOVIE_SHOW_FIX: queue the movie-stage node's show/start callback (vtable+8, FUN_002062A0)
    // via a real scheduler invocation once. movieShowQueued guards the enqueue,
    // movieShowRan records that the invocation actually ran.
    extern std::atomic<bool> movieShowQueued;
    extern std::atomic<bool> movieShowRan;

    // The movie object (0x00B64A40 in the reference): last valid a0 passed to FUN_00268570, or the
    // known object resolved by moviePumpBootstrap. Read by the movie probes and the pump.
    extern uint32_t movieObj;

    // -------------------------------------------------------------------------------------------------
    // Loader / scheduler bookkeeping shared with the title and card features
    // -------------------------------------------------------------------------------------------------
    // The boot loader's "TTL LOOP" state word: captured from FUN_00204690's own argument
    // (loader+0x14) by loaderLoopProbe. TOL_CARD_INIT_FIX logs it and TOL_BOOT_DONE clears it.
    extern std::atomic<uint32_t> loaderStateAddr;

    // Thread parked in the unit-start's frame task (0x19A1A0 sets 0x39431C=1 then SleepThread) and
    // woken each VBlank by TOL_TITLE_WAKE. Shared so the yield probe can report it as well.
    extern std::atomic<int32_t> busySleeperTid;

    // Shared timeline counter: increments once per frame-tick probe call (TOL_TRACE_XFER) and is shown
    // by the DVCI poll and boot-transfer diagnostics. Touched only on the guest thread.
    extern uint32_t frameTicks;

    // True while the post-film title phase is allowed to start. TOL_TITLE_AFTER_EOF=1 waits for the
    // host decoder's real EOF (hostMovieCleared); otherwise the 2-second early release
    // (hostMovieEnded) is enough. Used by the title chain, the card/title probes and the runtime.
    bool titlePhaseActive();

    // -------------------------------------------------------------------------------------------------
    // Guest frame-start hooks
    // -------------------------------------------------------------------------------------------------
    // A feature that needs to act once per guest frame registers a callback here instead of putting
    // feature-specific switches and guest addresses into the shared frame-start wrapper. Hooks run in
    // registration order on the guest EE thread, after the frame-start body and before the I/O pump.
    using GuestFrameStartHook = void (*)(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);

    // Registers a hook. Returns false when the fixed table is full.
    bool addGuestFrameStartHook(GuestFrameStartHook hook);

    // Invokes every registered hook in registration order.
    void runGuestFrameStartHooks(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);

    // Hooks invoked from the GS interrupt wrapper (guest function 0x00166490). Used by features that must
    // act on the hardware interrupt path independently of the frame-start tick.
    using GuestInterruptHook = void (*)(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
    bool addGuestInterruptHook(GuestInterruptHook hook);
    void runGuestInterruptHooks(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx);
}
