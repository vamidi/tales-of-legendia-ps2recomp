// Return-address repairs for the film-end / title-menu and service-pump paths.
// See return_repair.h for the failure class and each repaired entry point.

#include "return_repair.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/tol_env.h"

#include <array>
#include <cstdint>
#include <cstdio>

namespace tol::features::returnRepair
{
    namespace
    {
        constexpr uint32_t kMovieRetEpiloguePc = 0x001A36A0u;
        constexpr uint32_t kMovieRetEntryPc = 0x001A35F0u;
        constexpr uint32_t kMovieRetReturnPc = 0x001A152Cu;

        constexpr uint32_t kCriPump260EntryPc = 0x00198270u;
        constexpr uint32_t kCriPump280EntryPc = 0x00198290u;
        constexpr uint32_t kCriPump210EntryPc = 0x00198228u;

        constexpr size_t kShallowSiteCount = 2u;
        constexpr uint32_t kShallowFrameSize = 0x30u;
        constexpr uint32_t kShallowWrapSpan = 0x200u;
        constexpr size_t kShadowReturnSlots = 16u;

        // Wraps every instruction row the dense recompiler emitted for one guest function, so a
        // thread resumed at a continuation row (not just the entry row) records/repairs its return.
        class ReturnRepairFeature
        {
        public:
            static ReturnRepairFeature &instance()
            {
                static ReturnRepairFeature feature;
                return feature;
            }

            void install(PS2Runtime &runtime)
            {
                installMovieReturnRepair(runtime);
                installCriPumpEpilogueRepair(runtime);
                installShallowDestructorReturnRepair(runtime);
            }

        private:
            struct ShallowReturnSite
            {
                uint32_t entryPc = 0u;
                PS2Runtime::RecompiledFunction entryPrev = nullptr;
            };

            struct ShadowReturn
            {
                int32_t tid = 0;
                int32_t site = 0;
                uint32_t entrySp = 0u;
                uint32_t ra = 0u;
                bool used = false;
            };

            // ---- film-end epilogue (FUN_001A35F0) ------------------------------------------------
            PS2Runtime::RecompiledFunction movieEpiloguePrev_;
            PS2Runtime::RecompiledFunction movieEntryPrev_;
            uint32_t movieRepairs_ = 0u;

            void onMovieEpilogue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                if (movieEpiloguePrev_ != nullptr)
                    movieEpiloguePrev_(rdram, ctx, runtime);
                // Only the main EE thread owns the shallow frame at 0x1FFFF30; the same interior
                // slot is dispatched by the CRI worker threads too, whose continuation is not
                // 0x1A152C.
                if (runtime->eeScheduler().currentThreadId() != 1)
                    return;
                if (!isDispatchablePc(*runtime, ctx->pc))
                {
                    if (++movieRepairs_ <= 12u)
                        std::fprintf(stderr, "[movieret] epilogue returned to 0x%08X -> 0x%08X (#%u)\n",
                                     ctx->pc, kMovieRetReturnPc, movieRepairs_);
                    ctx->pc = kMovieRetReturnPc;
                    SET_GPR_U32(ctx, 31, kMovieRetReturnPc);
                }
            }

            void onMovieEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t entryRa = GPR_U32(ctx, 31);
                if (movieEntryPrev_ != nullptr)
                    movieEntryPrev_(rdram, ctx, runtime);
                if (runtime->eeScheduler().currentThreadId() != 1)
                    return;
                if (isDispatchablePc(*runtime, ctx->pc))
                    return;
                const uint32_t target =
                    (entryRa >= 0x00100000u && runtime->hasFunction(entryRa)) ? entryRa : kMovieRetReturnPc;
                if (++movieRepairs_ <= 12u)
                    std::fprintf(stderr, "[movieret] entry returned to 0x%08X -> 0x%08X (#%u)\n", ctx->pc,
                                 target, movieRepairs_);
                ctx->pc = target;
                SET_GPR_U32(ctx, 31, target);
            }


            void installMovieReturnRepair(PS2Runtime &runtime)
            {
                PS2Runtime::RecompiledFunction epilogue = runtime.lookupFunction(kMovieRetEpiloguePc);
                if (epilogue == nullptr)
                    return;
                movieEpiloguePrev_ = epilogue;
                runtime.replaceFunction(kMovieRetEpiloguePc,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                            instance().onMovieEpilogue(rdram, ctx, rt);
                                        });
                // Also cover a normal entry at the prologue (0x1A35F0): then the epilogue runs
                // inline and never reaches the epilogue wrapper above, but the same clobbered slot
                // still produces a bad pc. Capture the entry $ra.
                if (PS2Runtime::RecompiledFunction entry = runtime.lookupFunction(kMovieRetEntryPc))
                {
                    movieEntryPrev_ = entry;
                    runtime.replaceFunction(kMovieRetEntryPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onMovieEntry(rdram, ctx, rt);
                                            });
                }
                std::fprintf(stderr, "[movieret] return fix installed on 0x%08X\n", kMovieRetEpiloguePc);
            }

            // ---- CRI/DVD service pump epilogues --------------------------------------------------
            uint32_t criPumpRepairs_ = 0u;

            void repairCriPumpEpilogue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                                       uint32_t returnPc, const char *tag)
            {
                const uint32_t sp = GPR_U32(ctx, 29);
                const bool spOk = sp >= 0x00100000u && sp + 4u < PS2_RAM_SIZE;
                uint32_t slot = spOk ? runtime->Load32(rdram, ctx, sp) : 0u;
                const bool plausible = slot >= 0x00100000u && runtime->hasFunction(slot);
                if (!plausible)
                {
                    if (spOk)
                        runtime->Store32(rdram, ctx, sp, returnPc);
                    slot = returnPc;
                    ++criPumpRepairs_;
                    if (tol::env::present("TOL_TRACE_CRIFIX") && criPumpRepairs_ <= 16u)
                        std::fprintf(stderr, "[crifix] %s sp=0x%08X slot -> 0x%08X (#%u)\n", tag, sp, returnPc,
                                     criPumpRepairs_);
                }
                SET_GPR_U32(ctx, 31, slot);
                SET_GPR_U32(ctx, 2, 0u);
                SET_GPR_U32(ctx, 29, sp + 0x10u);
                ctx->pc = slot;
            }

            void installCriPumpEpilogueRepair(PS2Runtime &runtime)
            {
                if (runtime.lookupFunction(kCriPump260EntryPc) != nullptr)
                    runtime.replaceFunction(kCriPump260EntryPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().repairCriPumpEpilogue(rdram, ctx, rt, 0x00198240u,
                                                                                 "0x198270");
                                            });
                if (runtime.lookupFunction(kCriPump280EntryPc) != nullptr)
                    runtime.replaceFunction(kCriPump280EntryPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().repairCriPumpEpilogue(rdram, ctx, rt, 0x00198248u,
                                                                                 "0x198290");
                                            });
                if (runtime.lookupFunction(kCriPump210EntryPc) != nullptr)
                    runtime.replaceFunction(kCriPump210EntryPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().repairCriPumpEpilogue(rdram, ctx, rt, 0x00198250u,
                                                                                 "0x198228");
                                            });
            }

            // ---- shallow destructor return shadow ------------------------------------------------
            ShadowReturn shadowReturns_[kShadowReturnSlots];
            ShallowReturnSite shallowSites_[kShallowSiteCount];

            static bool isDispatchablePc(PS2Runtime &runtime, uint32_t pc)
            {
                return pc >= 0x00100000u && pc < 0x00400000u && runtime.hasFunction(pc);
            }

            void shadowReturnPush(size_t site, int32_t tid, uint32_t entrySp, uint32_t ra)
            {
                for (ShadowReturn &slot : shadowReturns_)
                {
                    if (!slot.used)
                    {
                        slot = {tid, static_cast<int32_t>(site), entrySp, ra, true};
                        return;
                    }
                }
            }

            uint32_t shadowReturnPeek(size_t site, int32_t tid, uint32_t frameSp, bool &found,
                                      uint32_t *entrySpOut)
            {
                for (const ShadowReturn &slot : shadowReturns_)
                {
                    if (!slot.used || slot.tid != tid || slot.site != static_cast<int32_t>(site))
                        continue;
                    // Called from a continuation row while the function's own frame is allocated:
                    // frameSp = entrySp - 0x30 (both functions have a 0x30-byte frame).
                    if (frameSp + kShallowFrameSize == slot.entrySp)
                    {
                        found = true;
                        if (entrySpOut != nullptr)
                            *entrySpOut = slot.entrySp;
                        return slot.ra;
                    }
                }
                found = false;
                return 0u;
            }

            void shadowReturnConsume(size_t site, int32_t tid, uint32_t entrySp)
            {
                for (ShadowReturn &slot : shadowReturns_)
                {
                    if (slot.used && slot.tid == tid && slot.site == static_cast<int32_t>(site) &&
                        slot.entrySp == entrySp)
                    {
                        slot.used = false;
                        return;
                    }
                }
            }

            void onShallowEntry(size_t siteIndex, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                ShallowReturnSite &site = shallowSites_[siteIndex];
                const int32_t tid = static_cast<int32_t>(runtime->eeScheduler().currentThreadId());
                const uint32_t entrySp = GPR_U32(ctx, 29);
                const uint32_t entryRa = GPR_U32(ctx, 31);
                shadowReturnPush(siteIndex, tid, entrySp, entryRa);
                if (site.entryPrev != nullptr)
                    site.entryPrev(rdram, ctx, runtime);
                const uint32_t spAfter = GPR_U32(ctx, 29);
                const bool completed = (spAfter == entrySp);
                if (completed && !isDispatchablePc(*runtime, ctx->pc) && isDispatchablePc(*runtime, entryRa))
                {
                    ctx->pc = entryRa;
                    SET_GPR_U32(ctx, 31, entryRa);
                }
                if (completed)
                    shadowReturnConsume(siteIndex, tid, spAfter);
            }

            void onShallowResume(size_t siteIndex, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                ShallowReturnSite &site = shallowSites_[siteIndex];
                const int32_t tid = static_cast<int32_t>(runtime->eeScheduler().currentThreadId());
                const uint32_t spBefore = GPR_U32(ctx, 29);
                bool found = false;
                uint32_t entrySp = 0u;
                const uint32_t saved = shadowReturnPeek(siteIndex, tid, spBefore, found, &entrySp);
                if (site.entryPrev != nullptr)
                    site.entryPrev(rdram, ctx, runtime);
                const uint32_t spAfter = GPR_U32(ctx, 29);
                const bool completed = found && (spAfter == entrySp);
                if (completed && !isDispatchablePc(*runtime, ctx->pc) && isDispatchablePc(*runtime, saved))
                {
                    ctx->pc = saved;
                    SET_GPR_U32(ctx, 31, saved);
                }
                if (completed)
                    shadowReturnConsume(siteIndex, tid, spAfter);
            }

            void installShallowDestructorReturnRepair(PS2Runtime &runtime)
            {
                const uint32_t entries[kShallowSiteCount] = {0x00206080u, 0x003350F0u};
                for (size_t siteIndex = 0u; siteIndex < kShallowSiteCount; ++siteIndex)
                {
                    ShallowReturnSite &site = shallowSites_[siteIndex];
                    site.entryPc = entries[siteIndex];
                    PS2Runtime::RecompiledFunction original = runtime.lookupFunction(entries[siteIndex]);
                    if (original == nullptr)
                        continue;
                    site.entryPrev = original;
                    for (uint32_t addr = entries[siteIndex]; addr < entries[siteIndex] + kShallowWrapSpan;
                         addr += 4u)
                    {
                        if (runtime.lookupFunction(addr) != original)
                            break;
                        if (siteIndex == 0u && addr == entries[siteIndex])
                            runtime.replaceFunction(addr, &shallowEntryThunk0);
                        else if (siteIndex == 0u)
                            runtime.replaceFunction(addr, &shallowResumeThunk0);
                        else if (addr == entries[siteIndex])
                            runtime.replaceFunction(addr, &shallowEntryThunk1);
                        else
                            runtime.replaceFunction(addr, &shallowResumeThunk1);
                    }
                }
            }

            static void shallowEntryThunk0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                instance().onShallowEntry(0u, rdram, ctx, runtime);
            }
            static void shallowResumeThunk0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                instance().onShallowResume(0u, rdram, ctx, runtime);
            }
            static void shallowEntryThunk1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                instance().onShallowEntry(1u, rdram, ctx, runtime);
            }
            static void shallowResumeThunk1(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                instance().onShallowResume(1u, rdram, ctx, runtime);
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        ReturnRepairFeature::instance().install(runtime);
    }
} // namespace tol::features::returnRepair
