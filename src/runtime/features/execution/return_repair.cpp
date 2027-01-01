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

extern void (*g_tolMissingDispatchHook)(int32_t tid, uint32_t pc, uint32_t ra, uint32_t sp, uint32_t inGuestCall,
                                        uint32_t invocations);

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

        constexpr size_t kShallowSiteCount = 15u;
        constexpr uint32_t kShallowFrameSize = 0x30u;
        constexpr uint32_t kShallowWrapSpan = 0x200u;
        constexpr size_t kShadowReturnSlots = 32u;

        constexpr size_t kShallowAliasCount = 3u;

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
                installShallowReturnRepair(runtime);
                g_tolMissingDispatchHook = &ReturnRepairFeature::onMissingDispatch;
            }

            static void onMissingDispatch(int32_t tid, uint32_t pc, uint32_t ra, uint32_t sp,
                                          uint32_t inGuestCall, uint32_t invocations)
            {
                static const bool traceShadow = tol::env::present("TOL_TRACE_SHADOW");
                if (!traceShadow)
                    return;
                std::fprintf(stderr,
                             "[shadowmiss] tid=%d pc=0x%08X ra=0x%08X sp=0x%08X inCall=%u inv=%u shadows:\n",
                             tid, pc, ra, sp, inGuestCall, invocations);
                for (const ShadowReturn &slot : instance().shadowReturns_)
                {
                    if (slot.used)
                        std::fprintf(stderr, "[shadowmiss]   site=%d tid=%d entrySp=0x%08X ra=0x%08X seq=%u\n",
                                     slot.site, slot.tid, slot.entrySp, slot.ra, slot.seq);
                }
            }

        private:
            struct ShallowReturnSite
            {
                uint32_t entryPc = 0u;
                uint32_t frameSize = 0x30u;
                PS2Runtime::RecompiledFunction entryPrev = nullptr;
            };

            // Alternate entry points that tail-call a tracked function through a direct C++ call
            // (thunks emitted for 0x1EE600/0x1EE810 and the 0x1981E8 wrapper). The dense recompiler
            // calls the target body directly there, bypassing the target's function-table entry, so
            // the alias entry pushes the same site's shadow record before invoking its own body.
            struct ShallowAlias
            {
                size_t siteIndex = 0u;
                PS2Runtime::RecompiledFunction prev = nullptr;
            };
            ShallowAlias shallowAliases_[kShallowAliasCount];

            struct ShadowReturn
            {
                int32_t tid = 0;
                int32_t site = 0;
                uint32_t entrySp = 0u;
                uint32_t ra = 0u;
                uint32_t seq = 0u;
                bool used = false;
                // Callee-saved GPRs at entry. A shallow frame suspended at the top of the stack can
                // have its saved $s0..$s7 slots overwritten as well as $ra; restoring these on
                // completion keeps the caller's object pointers intact.
                __m128i sRegs[8]{};
            };

            // ---- film-end epilogue (FUN_001A35F0) ------------------------------------------------
            PS2Runtime::RecompiledFunction movieEpiloguePrev_;
            PS2Runtime::RecompiledFunction movieEntryPrev_;
            uint32_t movieRepairs_ = 0u;

            static constexpr int32_t kMovieShadowSite = 13;

            void onMovieEpilogue(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const int32_t tid = static_cast<int32_t>(runtime->eeScheduler().currentThreadId());
                const uint32_t frameSp = GPR_U32(ctx, 29);
                bool shadowFound = false;
                uint32_t entrySp = 0u;
                __m128i savedS[8]{};
                const uint32_t savedRa = shadowReturnPeek(
                    static_cast<size_t>(kMovieShadowSite), tid, frameSp, shadowFound, &entrySp, savedS);
                if (shadowFound && frameSp >= 0x00100000u && frameSp + 16u <= PS2_RAM_SIZE) {
                    const uint32_t savedS0Lo = static_cast<uint32_t>(_mm_extract_epi32(savedS[0], 0));
                    const uint32_t slotS0 = runtime->Load32(rdram, ctx, frameSp);
                    const uint32_t slotRa = runtime->Load32(rdram, ctx, frameSp + 8u);
                    const uint32_t liveS0 = GPR_U32(ctx, 16);
                    if (slotS0 != savedS0Lo || slotRa != savedRa || liveS0 != savedS0Lo) {
                        if (++movieRepairs_ <= 12u)
                            std::fprintf(stderr,
                                         "[movieret] frame repair 0x%08X: s0=0x%08X->0x%08X liveS0=0x%08X ra=0x%08X->0x%08X (#%u)\n",
                                         frameSp, slotS0, savedS0Lo, liveS0, slotRa, savedRa, movieRepairs_);
                    }
                    // Restore caller callee-saved registers before the epilogue passes live $s0 to
                    // FUN_001A34D8; a recycled frame slot or callee restore can otherwise hand it the
                    // wrong stream/event object and silently drop the field-load transition.
                    for (size_t i = 0u; i < 8u; ++i)
                        ctx->r[16u + i] = savedS[i];
                    const uint64_t savedS0 =
                        static_cast<uint64_t>(savedS0Lo) |
                        (static_cast<uint64_t>(static_cast<uint32_t>(_mm_extract_epi32(savedS[0], 1)))
                         << 32);
                    if (slotS0 != savedS0Lo)
                        runtime->Store64(rdram, ctx, frameSp, savedS0);
                    if (slotRa != savedRa)
                        runtime->Store64(rdram, ctx, frameSp + 8u, static_cast<uint64_t>(savedRa));
                }
                if (movieEpiloguePrev_ != nullptr)
                    movieEpiloguePrev_(rdram, ctx, runtime);
                // The dispatcher's frame sits in the shared top-of-stack slots, so a nested call can
                // overwrite its saved $ra and caller $s0. Restore both from the entry shadow before the
                // caller's stream-event loop continues with a damaged table pointer.
                if (shadowFound && GPR_U32(ctx, 29) == entrySp) {
                    const uint32_t target =
                        isDispatchablePc(*runtime, savedRa) ? savedRa : kMovieRetReturnPc;
                    if (!isDispatchablePc(*runtime, ctx->pc)) {
                        if (++movieRepairs_ <= 12u)
                            std::fprintf(stderr,
                                         "[movieret] epilogue restored 0x%08X -> 0x%08X (#%u)\n",
                                         ctx->pc, target, movieRepairs_);
                    }
                    ctx->pc = target;
                    SET_GPR_U32(ctx, 31, target);
                    for (size_t i = 0u; i < 8u; ++i)
                        ctx->r[16u + i] = savedS[i];
                    shadowReturnConsume(static_cast<size_t>(kMovieShadowSite), tid, entrySp);
                }
                if (tid != 1)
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
                const int32_t tid = static_cast<int32_t>(runtime->eeScheduler().currentThreadId());
                const uint32_t entrySp = GPR_U32(ctx, 29);
                const uint32_t entryRa = GPR_U32(ctx, 31);
                shadowReturnPush(static_cast<size_t>(kMovieShadowSite), tid, entrySp, entryRa, ctx);
                if (movieEntryPrev_ != nullptr)
                    movieEntryPrev_(rdram, ctx, runtime);
                if (tid != 1)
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

            // ---- shallow-frame return shadow ------------------------------------------------
            // Functions entered at the top of the main stack whose saved $ra can be clobbered by
            // deeper frames at the same address before their epilogue runs:
            //   FUN_00206080 / FUN_003350F0: film-end movie-loader and GUI destructors.
            //   FUN_001AD2E8: New Game transition event-table sweep (0x1AD358 epilogue, frame 0x30).
            ShadowReturn shadowReturns_[kShadowReturnSlots];
            ShallowReturnSite shallowSites_[kShallowSiteCount];

            static bool isDispatchablePc(PS2Runtime &runtime, uint32_t pc)
            {
                return pc >= 0x00100000u && pc < 0x00400000u && runtime.hasFunction(pc);
            }

            // RPC callbacks are queued with $ra=0 as their completion sentinel, so a saved return of 0
            // is valid for a shallow callback frame and must be restored like a guest continuation.
            static bool isRestorableReturn(PS2Runtime &runtime, uint32_t pc)
            {
                return pc == 0u || isDispatchablePc(runtime, pc);
            }

            static bool ret4TraceEnabled()
            {
                static const bool enabled = tol::env::present("TOL_TRACE_RET4");
                return enabled;
            }

            static bool traceEnabled()
            {
                static const bool enabled = tol::env::present("TOL_TRACE_RETREPAIR");
                return enabled;
            }

            uint32_t shadowSeq_ = 0u;

            void shadowReturnPush(size_t site, int32_t tid, uint32_t entrySp, uint32_t ra,
                                  const R5900Context *ctx)
            {
                ShadowReturn *freeSlot = nullptr;
                ShadowReturn *oldest = nullptr;
                for (ShadowReturn &slot : shadowReturns_)
                {
                    if (!slot.used)
                    {
                        freeSlot = &slot;
                        break;
                    }
                    if (oldest == nullptr || slot.seq < oldest->seq)
                        oldest = &slot;
                }
                // A stale record (an invocation that never completed through this wrapper) must not
                // starve new entries; recycle the oldest record when the table is full.
                ShadowReturn &target = freeSlot != nullptr ? *freeSlot : *oldest;
                if (freeSlot == nullptr)
                    std::fprintf(stderr, "[retrepair] shadow table full; recycling site=%d tid=%d\n",
                                 target.site, target.tid);
                target.tid = tid;
                target.site = static_cast<int32_t>(site);
                target.entrySp = entrySp;
                target.ra = ra;
                target.seq = ++shadowSeq_;
                target.used = true;
                for (size_t i = 0u; i < 8u; ++i)
                    target.sRegs[i] = ctx->r[16u + i];
            }

            uint32_t shadowReturnPeek(size_t site, int32_t tid, uint32_t frameSp, bool &found,
                                      uint32_t *entrySpOut, __m128i *sOut)
            {
                const uint32_t frameSize = shallowSites_[site].frameSize;
                const ShadowReturn *best = nullptr;
                for (const ShadowReturn &slot : shadowReturns_)
                {
                    if (!slot.used || slot.tid != tid || slot.site != static_cast<int32_t>(site))
                        continue;
                    // Called from a continuation row while the function's own frame is allocated:
                    // frameSp = entrySp - frameSize.
                    if (frameSp + frameSize == slot.entrySp &&
                        (best == nullptr || slot.seq > best->seq))
                    {
                        best = &slot;
                    }
                }
                if (best != nullptr)
                {
                    found = true;
                    if (entrySpOut != nullptr)
                        *entrySpOut = best->entrySp;
                    if (sOut != nullptr)
                    {
                        for (size_t i = 0u; i < 8u; ++i)
                            sOut[i] = best->sRegs[i];
                    }
                    return best->ra;
                }
                found = false;
                return 0u;
            }

            void shadowReturnConsume(size_t site, int32_t tid, uint32_t entrySp)
            {
                ShadowReturn *best = nullptr;
                for (ShadowReturn &slot : shadowReturns_)
                {
                    if (!slot.used || slot.tid != tid || slot.site != static_cast<int32_t>(site) ||
                        slot.entrySp != entrySp)
                        continue;
                    if (best == nullptr || slot.seq > best->seq)
                        best = &slot;
                }
                if (best != nullptr)
                    best->used = false;
            }

            void runShallowEntry(size_t siteIndex, PS2Runtime::RecompiledFunction prev, uint8_t *rdram,
                                 R5900Context *ctx, PS2Runtime *runtime)
            {
                const int32_t tid = static_cast<int32_t>(runtime->eeScheduler().currentThreadId());
                const uint32_t entrySp = GPR_U32(ctx, 29);
                const uint32_t entryRa = GPR_U32(ctx, 31);
                if (siteIndex == 4u && ret4TraceEnabled())
                {
                    static uint32_t sEntries = 0u;
                    if (++sEntries <= 200u)
                        std::fprintf(stderr, "[ret4] enter tid=%d pc=0x%08X sp=0x%08X ra=0x%08X\n", tid, ctx->pc,
                                     entrySp, entryRa);
                }
                static const bool traceShadow = tol::env::present("TOL_TRACE_SHADOW");
                if (siteIndex == 14u && traceShadow)
                {
                    static uint32_t sSite14Enter = 0u;
                    if (++sSite14Enter <= 20u)
                        std::fprintf(stderr, "[shadow14] enter tid=%d sp=0x%08X ra=0x%08X\n", tid, entrySp,
                                     entryRa);
                }
                __m128i entryS[8]{};
                for (size_t i = 0u; i < 8u; ++i)
                    entryS[i] = ctx->r[16u + i];
                shadowReturnPush(siteIndex, tid, entrySp, entryRa, ctx);
                if (prev != nullptr)
                    prev(rdram, ctx, runtime);
                const uint32_t spAfter = GPR_U32(ctx, 29);
                const bool completed = (spAfter == entrySp);
                if (completed)
                {
                    bool repaired = false;
                    const uint32_t raNow = GPR_U32(ctx, 31);
                    if (!isDispatchablePc(*runtime, ctx->pc) && isRestorableReturn(*runtime, entryRa))
                    {
                        if (ctx->pc != entryRa)
                        {
                            ctx->pc = entryRa;
                            SET_GPR_U32(ctx, 31, entryRa);
                            repaired = true;
                        }
                        else if (raNow != entryRa)
                        {
                            SET_GPR_U32(ctx, 31, entryRa);
                            repaired = true;
                        }
                    }
                    else if (!isDispatchablePc(*runtime, raNow) && isRestorableReturn(*runtime, entryRa) &&
                             raNow != entryRa)
                    {
                        // Tail-jump epilogue: pc is the jump target, but the restored $ra is the
                        // clobbered slot value that the callee would return through.
                        SET_GPR_U32(ctx, 31, entryRa);
                        repaired = true;
                    }
                    if (repaired || traceEnabled())
                    {
                        static uint32_t sLogs = 0u;
                        if (siteIndex >= 4u || repaired || ++sLogs <= 120u)
                            std::fprintf(stderr,
                                         "[retrepair] site=%zu tid=%d entry sp=0x%08X ra=0x%08X -> pc=0x%08X "
                                         "ra=0x%08X sp=0x%08X repaired=%d\n",
                                         siteIndex, tid, entrySp, entryRa, ctx->pc, GPR_U32(ctx, 31), spAfter,
                                         repaired ? 1 : 0);
                    }
                    static const bool traceShadow = tol::env::present("TOL_TRACE_SHADOW");
                    if (siteIndex == 14u && traceShadow)
                    {
                        static uint32_t sSite14Done = 0u;
                        if (++sSite14Done <= 20u)
                            std::fprintf(stderr,
                                         "[shadow14] entry-done tid=%d sp=0x%08X pc=0x%08X ra=0x%08X repaired=%d\n",
                                         tid, spAfter, ctx->pc, GPR_U32(ctx, 31), repaired ? 1 : 0);
                    }
                    if (!repaired && !isDispatchablePc(*runtime, ctx->pc) && ctx->pc != 0u &&
                        traceShadow)
                    {
                        static uint32_t sUnrepaired = 0u;
                        if (++sUnrepaired <= 40u)
                            std::fprintf(stderr,
                                         "[shadowmiss] entry site=%zu tid=%d entry sp=0x%08X entryRa=0x%08X "
                                         "pc=0x%08X ra=0x%08X spAfter=0x%08X not repaired\n",
                                         siteIndex, tid, entrySp, entryRa, ctx->pc, GPR_U32(ctx, 31), spAfter);
                    }
                    {
                        bool changed = false;
                        for (size_t i = 0u; i < 8u; ++i)
                        {
                            if (GPR_U32(ctx, static_cast<int>(16u + i)) !=
                                static_cast<uint32_t>(_mm_extract_epi32(entryS[i], 0)))
                                changed = true;
                        }
                        if (changed)
                        {
                            static uint32_t sRegRepairs = 0u;
                            if (++sRegRepairs <= 24u)
                                std::fprintf(stderr,
                                             "[retrepair] site=%zu tid=%d S-register restore (entry sp=0x%08X "
                                             "s0=0x%08X -> 0x%08X)\n",
                                             siteIndex, tid, entrySp, GPR_U32(ctx, 16),
                                             static_cast<uint32_t>(_mm_extract_epi32(entryS[0], 0)));
                        }
                        for (size_t i = 0u; i < 8u; ++i)
                            ctx->r[16u + i] = entryS[i];
                    }
                }
                if (completed)
                    shadowReturnConsume(siteIndex, tid, spAfter);
            }

            void onShallowEntry(size_t siteIndex, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                runShallowEntry(siteIndex, shallowSites_[siteIndex].entryPrev, rdram, ctx, runtime);
            }

            void onShallowAlias(size_t aliasIndex, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                ShallowAlias &alias = shallowAliases_[aliasIndex];
                static const bool sTrace = tol::env::present("TOL_TRACE_ALIAS");
                if (sTrace)
                {
                    static uint32_t sLogs = 0u;
                    if (++sLogs <= 60u)
                        std::fprintf(stderr,
                                     "[retrepair] alias idx=%zu site=%zu enter tid=%d sp=0x%08X ra=0x%08X\n",
                                     aliasIndex, alias.siteIndex,
                                     static_cast<int>(runtime->eeScheduler().currentThreadId()), GPR_U32(ctx, 29),
                                     GPR_U32(ctx, 31));
                }
                runShallowEntry(alias.siteIndex, alias.prev, rdram, ctx, runtime);
            }

            void onShallowResume(size_t siteIndex, uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                ShallowReturnSite &site = shallowSites_[siteIndex];
                const int32_t tid = static_cast<int32_t>(runtime->eeScheduler().currentThreadId());
                const uint32_t spBefore = GPR_U32(ctx, 29);
                const uint32_t pcBefore = ctx->pc;
                const uint32_t raBefore = GPR_U32(ctx, 31);
                bool found = false;
                uint32_t entrySp = 0u;
                __m128i savedS[8]{};
                const uint32_t saved = shadowReturnPeek(siteIndex, tid, spBefore, found, &entrySp, savedS);
                if (siteIndex == 4u && ret4TraceEnabled())
                {
                    static uint32_t sResumes = 0u;
                    if (++sResumes <= 300u)
                        std::fprintf(stderr,
                                     "[ret4] resume tid=%d pc=0x%08X sp=0x%08X ra=0x%08X found=%d entrySp=0x%08X "
                                     "saved=0x%08X\n",
                                     tid, pcBefore, spBefore, raBefore, static_cast<int>(found), entrySp, saved);
                }
                if (site.entryPrev != nullptr)
                    site.entryPrev(rdram, ctx, runtime);
                const uint32_t spAfter = GPR_U32(ctx, 29);
                const bool completed = found && (spAfter == entrySp);
                if (siteIndex == 4u && ret4TraceEnabled())
                {
                    static uint32_t sAfter = 0u;
                    if (++sAfter <= 300u)
                        std::fprintf(stderr,
                                     "[ret4] after  tid=%d pc=0x%08X sp=0x%08X ra=0x%08X completed=%d\n", tid,
                                     ctx->pc, spAfter, GPR_U32(ctx, 31), static_cast<int>(completed));
                }
                if (completed)
                {
                    bool repaired = false;
                    const uint32_t raNow = GPR_U32(ctx, 31);
                    if (!isDispatchablePc(*runtime, ctx->pc) && isRestorableReturn(*runtime, saved))
                    {
                        if (ctx->pc != saved)
                        {
                            ctx->pc = saved;
                            SET_GPR_U32(ctx, 31, saved);
                            repaired = true;
                        }
                        else if (raNow != saved)
                        {
                            SET_GPR_U32(ctx, 31, saved);
                            repaired = true;
                        }
                    }
                    else if (!isDispatchablePc(*runtime, raNow) && isRestorableReturn(*runtime, saved) &&
                             raNow != saved)
                    {
                        SET_GPR_U32(ctx, 31, saved);
                        repaired = true;
                    }
                }
                static const bool traceShadow = tol::env::present("TOL_TRACE_SHADOW");
                if (!completed && !found && !isDispatchablePc(*runtime, ctx->pc) &&
                    traceShadow)
                {
                    static uint32_t sNoShadow = 0u;
                    if (++sNoShadow <= 40u)
                        std::fprintf(stderr,
                                     "[shadowmiss] resume site=%zu tid=%d no-shadow pcBefore=0x%08X "
                                     "spBefore=0x%08X -> pc=0x%08X ra=0x%08X spAfter=0x%08X\n",
                                     siteIndex, tid, pcBefore, spBefore, ctx->pc, GPR_U32(ctx, 31), spAfter);
                }
                if (completed)
                {
                    if (siteIndex == 14u && traceShadow)
                    {
                        static uint32_t sSite14Resume = 0u;
                        if (++sSite14Resume <= 20u)
                            std::fprintf(stderr,
                                         "[shadow14] resume-done tid=%d sp=0x%08X pc=0x%08X ra=0x%08X saved=0x%08X\n",
                                         tid, spAfter, ctx->pc, GPR_U32(ctx, 31), saved);
                    }
                    {
                        bool changed = false;
                        for (size_t i = 0u; i < 8u; ++i)
                        {
                            if (GPR_U32(ctx, static_cast<int>(16u + i)) !=
                                static_cast<uint32_t>(_mm_extract_epi32(savedS[i], 0)))
                                changed = true;
                        }
                        if (changed)
                        {
                            static uint32_t sRegResumeRepairs = 0u;
                            if (++sRegResumeRepairs <= 24u)
                                std::fprintf(stderr,
                                             "[retrepair] site=%zu (resume) tid=%d S-register restore (entry "
                                             "sp=0x%08X s0=0x%08X -> 0x%08X)\n",
                                             siteIndex, tid, entrySp, GPR_U32(ctx, 16),
                                             static_cast<uint32_t>(_mm_extract_epi32(savedS[0], 0)));
                        }
                        for (size_t i = 0u; i < 8u; ++i)
                            ctx->r[16u + i] = savedS[i];
                    }
                    shadowReturnConsume(siteIndex, tid, spAfter);
                }
            }

            template <size_t SiteIndex>
            static void shallowEntryThunk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                instance().onShallowEntry(SiteIndex, rdram, ctx, runtime);
            }

            template <size_t SiteIndex>
            static void shallowResumeThunk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                instance().onShallowResume(SiteIndex, rdram, ctx, runtime);
            }

            template <size_t AliasIndex>
            static void shallowAliasThunk(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                instance().onShallowAlias(AliasIndex, rdram, ctx, runtime);
            }

            template <size_t AliasIndex>
            void installShallowAlias(PS2Runtime &runtime, uint32_t aliasPc, size_t siteIndex)
            {
                ShallowAlias &alias = shallowAliases_[AliasIndex];
                alias.siteIndex = siteIndex;
                PS2Runtime::RecompiledFunction original = runtime.lookupFunction(aliasPc);
                if (original == nullptr)
                {
                    std::fprintf(stderr, "[retrepair] alias 0x%08X NOT installed (no function)\n", aliasPc);
                    return;
                }
                alias.prev = original;
                runtime.replaceFunction(aliasPc, &shallowAliasThunk<AliasIndex>);
                std::fprintf(stderr, "[retrepair] alias site=%zu on 0x%08X installed (orig=%p)\n", siteIndex, aliasPc,
                             reinterpret_cast<void *>(original));
            }

            template <size_t SiteIndex>
            void installShallowSite(PS2Runtime &runtime, uint32_t entryPc, uint32_t frameSize,
                                    uint32_t wrapEndPc = 0u)
            {
                ShallowReturnSite &site = shallowSites_[SiteIndex];
                site.entryPc = entryPc;
                site.frameSize = frameSize;
                PS2Runtime::RecompiledFunction original = runtime.lookupFunction(entryPc);
                if (original == nullptr)
                    return;
                site.entryPrev = original;
                const uint32_t wrapEnd = wrapEndPc != 0u ? wrapEndPc : entryPc + kShallowWrapSpan;
                for (uint32_t addr = entryPc; addr < wrapEnd; addr += 4u)
                {
                    if (runtime.lookupFunction(addr) != original)
                        break;
                    runtime.replaceFunction(addr, addr == entryPc ? &shallowEntryThunk<SiteIndex>
                                                                  : &shallowResumeThunk<SiteIndex>);
                }
            }

            void installShallowReturnRepair(PS2Runtime &runtime)
            {
                installShallowSite<0>(runtime, 0x00206080u, 0x30u);
                installShallowSite<1>(runtime, 0x003350F0u, 0x30u);
                installShallowSite<2>(runtime, 0x001AD2E8u, 0x30u);
                installShallowSite<3>(runtime, 0x0019B978u, 0x10u);
                installShallowSite<4>(runtime, 0x002151B8u, 0x10u);
                // Stream/CRI per-frame dispatchers whose saved $ra lives at the shared top-of-stack
                // slot 0x1FFFF30 when called from the main service loop:
                //   FUN_001A1498 (frame 0x30, saved $ra at sp+0x20) -> calls 0x19BCA0/0x19B978 and
                //     walks the 16-entry stream event table (0x393240).
                //   FUN_001A9A08 (frame 0x20, saved $ra at sp+0x10) -> walks the 32-entry callback table
                //     (0x499F00), including the CD/DVD device tick 0x1AD2E8.
                //   FUN_0019BCA0 (frame 0x20) -> calls 0x19B978 per entry; tracked as an inner frame for
                //     the path where 0x1A1498 is not the one clobbered.
                installShallowSite<5>(runtime, 0x001A1498u, 0x30u);
                installShallowSite<6>(runtime, 0x001A9A08u, 0x20u);
                installShallowSite<7>(runtime, 0x0019BCA0u, 0x20u);
                // SIF RPC wrapper frames (parameter block on the stack, saved $ra at 0x1FFFF30)
                // entered at the top of the main stack from field-script command handlers:
                //   FUN_00215C98: cmd 0x11 wrapper (frame 0x30).
                //   FUN_00216A10: cmd 0x2A wrapper (frame 0x40).
                // Both block in WaitSema while the RPC completion callback signals, so the shared
                // 0x1FFFF30 slot is overwritten before the epilogue reloads $ra.
                installShallowSite<8>(runtime, 0x00215C98u, 0x30u);
                installShallowSite<9>(runtime, 0x00216A10u, 0x40u);
                // Field scene-tree update (frame 0x20 each):
                //   FUN_001640C0 (vtable+0x14) invokes a node's +0x18 handler, +0x1C child walker,
                //     and +0x20 handler using $s0 as the node pointer.
                //   FUN_00164140 (vtable+0x1C) walks children; its saved $s0 lives at the shared
                //     0x1FFFF30 slot and is overwritten to 1 while suspended, so the caller resumes
                //     with $s0 == 1 and faults on the next vtable load.
                installShallowSite<10>(runtime, 0x001640C0u, 0x20u);
                installShallowSite<11>(runtime, 0x00164140u, 0x20u);
                // CRI/ADXF stream tick (frame 0x20, saved $ra at 0x1FFFF38): called at the top
                // of the main stack from the field loader; its $ra slot is overwritten to 0xB91
                // while the stream waits for a device read.
                installShallowSite<12>(runtime, 0x001972E0u, 0x20u);
                // Top-of-stack service/tick task (frame 0x30): its saved $ra lives at the shared
                // 0x01FFFF30 slot while it blocks in the SIF RPC helpers (0x1EE600/0x1EE810); the
                // movie/stream dispatcher (site 13) and other top-level frames overwrite it, so the
                // epilogue at 0x168A88 reloaded ra=1 and retired the main thread (pc=ra=1 sp=0x1FFFF40).
                installShallowSite<14>(runtime, 0x001689C0u, 0x30u);
                // Stream event-table mode dispatcher (frame 0x10): its frame shares the top-of-stack
                // slots with nested calls. Its entry/epilogue wrapper records and restores the caller's
                // $ra and callee-saved $s0..$s7 instead of wrapping interior continuation rows.
                shallowSites_[static_cast<size_t>(kMovieShadowSite)].entryPc = 0x001A35F0u;
                shallowSites_[static_cast<size_t>(kMovieShadowSite)].frameSize = 0x10u;
                // Direct-call aliases: dense thunks and the 0x1981E8 wrapper tail-call the tracked
                // function from C++, bypassing its function-table entry. Push the same site shadow
                // at the alias entry so interior resumes still have the saved return and S-registers.
                installShallowAlias<0>(runtime, 0x001EE600u, 8u);  // thunk -> FUN_00215C98
                installShallowAlias<1>(runtime, 0x001EE810u, 9u);  // thunk -> FUN_00216A10
                installShallowAlias<2>(runtime, 0x001981E8u, 5u);  // tail-call -> FUN_001A1498
            }
        };
    } // namespace

    void install(PS2Runtime &runtime)
    {
        ReturnRepairFeature::instance().install(runtime);
    }
} // namespace tol::features::returnRepair
