// App state gates feature: TOL_APP_UNLOCK / TOL_APP_FORCE_STATE / TOL_APP_SET_READY /
// TOL_APP_INIT_OK diagnostics. See app_state_gates.h for the guest chain and switches.

#include "app_state_gates.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/tol_env.h"

#include <cstdio>

namespace tol::features::appStateGates
{
    namespace
    {
        constexpr uint32_t kAppStateGetterPc = 0x00259AD8u;
        constexpr uint32_t kAppFramePc = 0x00268570u;
        constexpr uint32_t kAppInitPc = 0x00269958u;

        constexpr uint32_t kRegisteredAppAddr = 0x003BB28Cu;
        constexpr uint32_t kAppStateOffset = 0x48u;
        constexpr uint32_t kAppReadyOffset = 0x9B4u;

        // ---------------------------------------------------------------------------------------------
        // TOL_APP_UNLOCK=1
        // ---------------------------------------------------------------------------------------------
        // Force FUN_00259AD8 (the global app transition state getter) to return 0.
        PS2Runtime::RecompiledFunction gAppStatePrev = nullptr;

        void appStateUnlockProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (gAppStatePrev != nullptr)
                gAppStatePrev(rdram, ctx, runtime);
            SET_GPR_U32(ctx, 2, 0u);
        }

        void installAppUnlock(PS2Runtime &runtime)
        {
            if (!tol::env::present("TOL_APP_UNLOCK"))
                return;
            PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kAppStateGetterPc);
            if (prev == nullptr)
            {
                std::fprintf(stderr, "[appunlock] 0x00259AD8 missing from the function table\n");
                return;
            }
            gAppStatePrev = prev;
            runtime.replaceFunction(kAppStateGetterPc, &appStateUnlockProbe);
            std::fprintf(stderr, "[appunlock] 0x00259AD8 forced to 0 (TOL_APP_UNLOCK)\n");
        }

        // ---------------------------------------------------------------------------------------------
        // TOL_APP_FORCE_STATE=1 / TOL_APP_SET_READY=1
        // ---------------------------------------------------------------------------------------------
        // At FUN_00268570: register the live app and promote app state 1 -> 2, optionally mark the
        // stream ready (`app+0x9B4` 0 -> 1).
        PS2Runtime::RecompiledFunction gAppFramePrev = nullptr;

        void registerAppIfMissing(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t app)
        {
            if (runtime->Load32(rdram, ctx, kRegisteredAppAddr) != 0u)
                return;
            runtime->Store32(rdram, ctx, kRegisteredAppAddr, app);
            static uint32_t sRegistered = 0u;
            if (++sRegistered <= 8u)
                std::fprintf(stderr, "[appstate] registered app=0x%08X at 0x3BB28C\n", app);
        }

        void promoteAppStateToRunning(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t app)
        {
            if (runtime->Load32(rdram, ctx, app + kAppStateOffset) != 1u)
                return;
            runtime->Store32(rdram, ctx, app + kAppStateOffset, 2u);
            static uint32_t sForced = 0u;
            if (++sForced <= 8u)
                std::fprintf(stderr, "[appstate] app=0x%08X state 1 -> 2 (pending=%u)\n", app,
                             runtime->Load32(rdram, ctx, app + 0x44u));
        }

        void markAppReady(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t app)
        {
            if (runtime->Load32(rdram, ctx, app + kAppReadyOffset) != 0u)
                return;
            runtime->Store32(rdram, ctx, app + kAppReadyOffset, 1u);
            static uint32_t sReady = 0u;
            if (++sReady <= 8u)
                std::fprintf(stderr, "[appstate] app=0x%08X +0x9B4 0 -> 1\n", app);
        }

        void appFrameStateProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            const uint32_t app = GPR_U32(ctx, 4);
            if (app >= 0x00100000u && app + 0x4Cu < PS2_RAM_SIZE)
            {
                registerAppIfMissing(runtime, rdram, ctx, app);
                promoteAppStateToRunning(runtime, rdram, ctx, app);
                if (tol::env::present("TOL_APP_SET_READY"))
                    markAppReady(runtime, rdram, ctx, app);
            }
            if (gAppFramePrev != nullptr)
                gAppFramePrev(rdram, ctx, runtime);
        }

        void installAppFrameState(PS2Runtime &runtime)
        {
            if (!tol::env::present("TOL_APP_FORCE_STATE"))
                return;
            PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kAppFramePc);
            if (prev == nullptr)
            {
                std::fprintf(stderr, "[appstate] 0x00268570 missing from the function table\n");
                return;
            }
            gAppFramePrev = prev;
            runtime.replaceFunction(kAppFramePc, &appFrameStateProbe);
            std::fprintf(stderr, "[appstate] 0x00268570 state-1 promotion installed\n");
        }

        // ---------------------------------------------------------------------------------------------
        // TOL_APP_INIT_OK=1
        // ---------------------------------------------------------------------------------------------
        // Force FUN_00269958 (app create's method-3 init dispatch) to report success.
        PS2Runtime::RecompiledFunction gAppInitPrev = nullptr;

        void appInitProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (gAppInitPrev != nullptr)
                gAppInitPrev(rdram, ctx, runtime);
            static uint32_t sForced = 0u;
            if (++sForced <= 8u)
                std::fprintf(stderr, "[appinit] 0x269958 forced success (was v0=0x%08X)\n", GPR_U32(ctx, 2));
            SET_GPR_U32(ctx, 2, 0u);
        }

        void installAppInitOk(PS2Runtime &runtime)
        {
            if (!tol::env::present("TOL_APP_INIT_OK"))
                return;
            PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kAppInitPc);
            if (prev == nullptr)
            {
                std::fprintf(stderr, "[appinit] 0x00269958 missing from the function table\n");
                return;
            }
            gAppInitPrev = prev;
            runtime.replaceFunction(kAppInitPc, &appInitProbe);
            std::fprintf(stderr, "[appinit] 0x00269958 success-forcing installed\n");
        }
    } // namespace

    void install(PS2Runtime &runtime)
    {
        installAppUnlock(runtime);
        installAppFrameState(runtime);
        installAppInitOk(runtime);
    }
} // namespace tol::features::appStateGates
