// App state gates feature: TOL_APP_UNLOCK / TOL_APP_FORCE_STATE / TOL_APP_SET_READY /
// TOL_APP_INIT_OK diagnostics. See app_state_gates.h for the guest chain and switches.
//
// The feature is one small class: each opt-in wrapper keeps its previous guest body and log
// counters as members, and captureless thunks forward guest callbacks to the instance.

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
        constexpr uint32_t kAppPendingOffset = 0x44u;

        class AppStateGatesFeature
        {
        public:
            static AppStateGatesFeature &instance()
            {
                static AppStateGatesFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime)
            {
                installAppUnlock(runtime);
                installAppFrameState(runtime);
                installAppInitOk(runtime);
            }

        private:
            PS2Runtime::RecompiledFunction appStatePrev_ = nullptr;
            PS2Runtime::RecompiledFunction appFramePrev_ = nullptr;
            PS2Runtime::RecompiledFunction appInitPrev_ = nullptr;
            uint32_t registeredLogs_ = 0u;
            uint32_t promotedLogs_ = 0u;
            uint32_t readyLogs_ = 0u;
            uint32_t initForcedLogs_ = 0u;

            // ---- TOL_APP_UNLOCK=1 ---------------------------------------------------------------
            // Force FUN_00259AD8 (the global app transition state getter) to return 0.
            void onAppStateGetter(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                if (appStatePrev_ != nullptr)
                    appStatePrev_(rdram, ctx, runtime);
                SET_GPR_U32(ctx, 2, 0u);
            }

            void installAppUnlock(PS2Runtime &runtime)
            {
                if (!tol::env::present("TOL_APP_UNLOCK"))
                    return;
                PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kAppStateGetterPc);
                if (prev == nullptr)
                {
                    std::fprintf(stderr, "[appunlock] 0x%08X missing from the function table\n", kAppStateGetterPc);
                    return;
                }
                appStatePrev_ = prev;
                runtime.replaceFunction(kAppStateGetterPc,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                            instance().onAppStateGetter(rdram, ctx, rt);
                                        });
                std::fprintf(stderr, "[appunlock] 0x%08X forced to 0 (TOL_APP_UNLOCK)\n", kAppStateGetterPc);
            }

            // ---- TOL_APP_FORCE_STATE=1 / TOL_APP_SET_READY=1 ------------------------------------
            // At FUN_00268570: register the live app and promote app state 1 -> 2, optionally mark the
            // stream ready (`app+0x9B4` 0 -> 1).
            void registerAppIfMissing(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx, uint32_t app)
            {
                if (runtime.Load32(rdram, ctx, kRegisteredAppAddr) != 0u)
                    return;
                runtime.Store32(rdram, ctx, kRegisteredAppAddr, app);
                if (++registeredLogs_ <= 8u)
                    std::fprintf(stderr, "[appstate] registered app=0x%08X at 0x3BB28C\n", app);
            }

            void promoteAppStateToRunning(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx, uint32_t app)
            {
                if (runtime.Load32(rdram, ctx, app + kAppStateOffset) != 1u)
                    return;
                runtime.Store32(rdram, ctx, app + kAppStateOffset, 2u);
                if (++promotedLogs_ <= 8u)
                    std::fprintf(stderr, "[appstate] app=0x%08X state 1 -> 2 (pending=%u)\n", app,
                                 runtime.Load32(rdram, ctx, app + kAppPendingOffset));
            }

            void markAppReady(PS2Runtime &runtime, uint8_t *rdram, R5900Context *ctx, uint32_t app)
            {
                if (runtime.Load32(rdram, ctx, app + kAppReadyOffset) != 0u)
                    return;
                runtime.Store32(rdram, ctx, app + kAppReadyOffset, 1u);
                if (++readyLogs_ <= 8u)
                    std::fprintf(stderr, "[appstate] app=0x%08X +0x9B4 0 -> 1\n", app);
            }

            void onAppFrameState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t app = GPR_U32(ctx, 4);
                if (app >= 0x00100000u && app + 0x4Cu < PS2_RAM_SIZE)
                {
                    registerAppIfMissing(*runtime, rdram, ctx, app);
                    promoteAppStateToRunning(*runtime, rdram, ctx, app);
                    if (tol::env::present("TOL_APP_SET_READY"))
                        markAppReady(*runtime, rdram, ctx, app);
                }
                if (appFramePrev_ != nullptr)
                    appFramePrev_(rdram, ctx, runtime);
            }

            void installAppFrameState(PS2Runtime &runtime)
            {
                if (!tol::env::present("TOL_APP_FORCE_STATE"))
                    return;
                PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kAppFramePc);
                if (prev == nullptr)
                {
                    std::fprintf(stderr, "[appstate] 0x%08X missing from the function table\n", kAppFramePc);
                    return;
                }
                appFramePrev_ = prev;
                runtime.replaceFunction(kAppFramePc, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    instance().onAppFrameState(rdram, ctx, rt);
                });
                std::fprintf(stderr, "[appstate] 0x%08X state-1 promotion installed\n", kAppFramePc);
            }

            // ---- TOL_APP_INIT_OK=1 --------------------------------------------------------------
            // Force FUN_00269958 (app create's method-3 init dispatch) to report success.
            void onAppInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                if (appInitPrev_ != nullptr)
                    appInitPrev_(rdram, ctx, runtime);
                if (++initForcedLogs_ <= 8u)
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
                    std::fprintf(stderr, "[appinit] 0x%08X missing from the function table\n", kAppInitPc);
                    return;
                }
                appInitPrev_ = prev;
                runtime.replaceFunction(kAppInitPc, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    instance().onAppInit(rdram, ctx, rt);
                });
                std::fprintf(stderr, "[appinit] 0x%08X success-forcing installed\n", kAppInitPc);
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        AppStateGatesFeature::instance().install(runtime);
    }
} // namespace tol::features::appStateGates
