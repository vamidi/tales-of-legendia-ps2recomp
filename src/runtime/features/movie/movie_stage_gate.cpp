// Movie-stage completion gate (FUN_00206210).
// See movie_stage_gate.h for the stage, the host-film sync and the environment switches.

#include "movie_stage_gate.h"

#include "intro_movie.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/features/common/feature_state.h"
#include "runtime/tol_env.h"

#include <atomic>
#include <cstdint>
#include <cstdio>

namespace tol::features::movieStageGate
{
    namespace
    {
        constexpr uint32_t kMovieStageDonePc = 0x00206210u;
        constexpr uint32_t kMovieStageObject = 0x0063D890u;
        constexpr uint32_t kSceneManagerOffset = 0x14u;
        constexpr uint32_t kManagerSub4Offset = 0x04u;
        constexpr uint32_t kManagerPhaseOffset = 0x70u;
        constexpr uint32_t kManagerSubPhaseOffset = 0x74u;
        constexpr uint32_t kManagerResultOffset = 0x78u;
        constexpr uint32_t kManagerModeOffset = 0x5Cu;
        constexpr uint32_t kManagerSize = 0x80u;

        class MovieStageGateFeature
        {
        public:
            static MovieStageGateFeature &instance()
            {
                static MovieStageGateFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime)
            {
                if (runtime.lookupFunction(kMovieStageDonePc) == nullptr)
                    return;
                previous_ = runtime.lookupFunction(kMovieStageDonePc);
                runtime.replaceFunction(kMovieStageDonePc, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                    instance().onStageDone(rdram, ctx, rt);
                });
            }

        private:
            PS2Runtime::RecompiledFunction previous_ = nullptr;
            bool stageTraceEnabled_ = false;
            bool stageKept_ = false;
            bool hostPlayback_ = false;
            bool syncHost_ = false;
            uint32_t stageCalls_ = 0u;
            uint32_t otherCalls_ = 0u;
            uint32_t keepLogs_ = 0u;
            bool loggedHostEnd_ = false;

            bool isReadable(uint32_t address, uint32_t size) const
            {
                return address >= 0x00100000u && address + size < PS2_RAM_SIZE;
            }

            void logStageTrace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime, uint32_t a0)
            {
                stageTraceEnabled_ = tol::env::present("TOL_TRACE_MOVIE_DONE");
                if (!stageTraceEnabled_)
                    return;
                if (a0 == kMovieStageObject)
                {
                    if (++stageCalls_ <= 16u || (stageCalls_ % 200u) == 0u)
                    {
                        const uint32_t mgr = isReadable(a0, kSceneManagerOffset + 4u)
                                                 ? runtime->Load32(rdram, ctx, a0 + kSceneManagerOffset)
                                                 : 0u;
                        const bool mgrOk = mgr >= 0x00100000u && mgr + kManagerSize < PS2_RAM_SIZE;
                        std::fprintf(stderr,
                                     "[moviedone] stage #%u a0=0x%08X v0=%u mgr=0x%08X sub4=0x%08X "
                                     "+70=%u +74=%u +78=%u +5C=%u\n",
                                     stageCalls_, a0, GPR_U32(ctx, 2), mgr,
                                     mgrOk ? runtime->Load32(rdram, ctx, mgr + kManagerSub4Offset) : 0u,
                                     mgrOk ? runtime->Load32(rdram, ctx, mgr + kManagerPhaseOffset) : 0u,
                                     mgrOk ? runtime->Load32(rdram, ctx, mgr + kManagerSubPhaseOffset) : 0u,
                                     mgrOk ? runtime->Load32(rdram, ctx, mgr + kManagerResultOffset) : 0u,
                                     mgrOk ? runtime->Load32(rdram, ctx, mgr + kManagerModeOffset) : 0u);
                    }
                }
                else if (++otherCalls_ <= 4u)
                {
                    std::fprintf(stderr, "[moviedone] other #%u a0=0x%08X v0=%u ra=0x%08X\n", otherCalls_, a0,
                                 GPR_U32(ctx, 2), GPR_U32(ctx, 31));
                }
            }

            void onStageDone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t a0 = GPR_U32(ctx, 4);
                const bool stageCall = a0 == kMovieStageObject;
                if (previous_ != nullptr)
                    previous_(rdram, ctx, runtime);

                logStageTrace(rdram, ctx, runtime, a0);

                // TOL_MOVIE_STAGE_KEEP=1: never report the movie stage done (diagnostic).
                stageKept_ = tol::env::present("TOL_MOVIE_STAGE_KEEP");
                if (stageKept_)
                {
                    if (keepLogs_++ < 8u)
                        std::fprintf(stderr, "[moviestage] keep: done=%u -> 0\n", GPR_U32(ctx, 2));
                    SET_GPR_U32(ctx, 2, 0u);
                }

                hostPlayback_ = tol::features::introMovie::hostPlaybackEnabled();
                syncHost_ = (hostPlayback_ && !tol::env::present("TOL_NO_MOVIE_SYNC_HOST")) ||
                            tol::env::present("TOL_MOVIE_SYNC_HOST");
                if (!syncHost_ || !stageCall)
                    return;

                const bool end = tol::state::hostMovieCleared.load(std::memory_order_relaxed);
                if (!end)
                {
                    if (GPR_U32(ctx, 2) != 0u)
                        SET_GPR_U32(ctx, 2, 0u);
                    return;
                }
                SET_GPR_U32(ctx, 2, 1u);
                if (!loggedHostEnd_)
                {
                    loggedHostEnd_ = true;
                    std::fprintf(stderr, "[moviestage] sync-host: host film ended -> stage done=1\n");
                }
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        MovieStageGateFeature::instance().install(runtime);
    }
} // namespace tol::features::movieStageGate
