// In-game title menu feature: title chain, PRESS START pad refresh, per-VBlank wake and probes.
// See title_screen.h for the game stage, guest addresses, memory layouts and environment switches.

#include "title_screen.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/features/common/feature_state.h"
#include "runtime/ps2_pad_host.h"
#include "runtime/tol_env.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// Defined in ps2_runtime.cpp: per-VBlank pump invoked by the runtime every guest VSync.
extern void (*g_tolPerVBlankFn)();

namespace tol::features::titleScreen
{
    using namespace tol::state;

    namespace
    {
        constexpr uint32_t kMovieStageObject = 0x0063D890u;
        constexpr uint32_t kTitleMenuEntity = 0x0063F970u;
        constexpr uint32_t kSvc6Pc = 0x00259500u;
        constexpr uint32_t kSuspendIfActivePc = 0x00199268u;
        constexpr uint32_t kStreamServicePc = 0x00259780u;
        constexpr uint32_t kStreamEntryPc = 0x00259848u;
        constexpr uint32_t kStreamWorkPc = 0x002598E8u;
        constexpr uint32_t kObj684C0Pc = 0x002684C0u;
        constexpr uint32_t kObj570Pc = 0x00268570u;
        constexpr uint32_t kEntityDrawPc = 0x001EC150u;
        constexpr uint32_t kSpriteBuilderPc = 0x00239D00u;
        constexpr uint32_t kTitleScreenStepPc = 0x00365630u;
        constexpr uint32_t kStreamManagerBusyWord = 0x003B9A34u;
        constexpr uint32_t kCachedPadWord = 0x00496AD0u;
        constexpr uint32_t kTid6ServiceLoopHead = 0x00198FA0u;

        // Entire title/menu feature: callbacks are captureless thunks that forward to this instance,
        // so the module keeps no loose mutable globals.
        class TitleMenuFeature
        {
        public:
            static TitleMenuFeature &instance()
            {
                static TitleMenuFeature feature;
                return feature;
            }

            bool menuActive() const { return menuActive_.load(std::memory_order_relaxed); }

            void install(PS2Runtime &runtime)
            {
                // Diagnostics that only run when requested. They wrap real functions and delegate.
                installTitleScreenProbe(runtime);
                installTitleEntityProbe(runtime);
                // Service slot 6 wrapper + per-VBlank hook + SuspendIfActive guard (the suspend skip is
                // gated on TOL_TITLE_WAKE inside the callback).
                installSvc6Probe(runtime);
                installStreamSvcProbe(runtime);
                installStreamWorkProbe(runtime);
                if (!tol::state::addGuestFrameStartHook(
                        [](PS2Runtime *rt, uint8_t *rdram, R5900Context *ctx) {
                            instance().onFrameStart(rt, rdram, ctx);
                        }))
                {
                    std::fprintf(stderr, "[titlechain] guest frame-start hook table is full\n");
                }
                if (!tol::state::addGuestInterruptHook(
                        [](PS2Runtime *rt, uint8_t *rdram, R5900Context *ctx) {
                            instance().onGuestInterrupt(rt, rdram, ctx);
                        }))
                {
                    std::fprintf(stderr, "[titlechain] guest interrupt hook table is full\n");
                }
            }

        private:
            // ---- previous guest bodies wrapped by this feature ----------------------------------
            PS2Runtime::RecompiledFunction svc6Prev_ = nullptr;
            PS2Runtime::RecompiledFunction suspendPrev_ = nullptr;
            PS2Runtime::RecompiledFunction titleScrPrev_ = nullptr;
            PS2Runtime::RecompiledFunction titleEntPrev_ = nullptr;
            PS2Runtime::RecompiledFunction titleSprPrev_ = nullptr;
            PS2Runtime::RecompiledFunction obj684C0Prev_ = nullptr;
            PS2Runtime::RecompiledFunction obj570Prev_ = nullptr;
            PS2Runtime::RecompiledFunction streamSvcPrev_ = nullptr;
            PS2Runtime::RecompiledFunction streamEntryPrev_ = nullptr;
            PS2Runtime::RecompiledFunction streamWorkPrev_ = nullptr;

            // ---- title-screen diagnostic counters -----------------------------------------------
            uint32_t suspendShown_ = 0u;
            uint32_t svc6Calls_ = 0u;
            uint32_t svc6LastKey_ = 0xFFFFFFFFu;
            uint32_t svc6Shown_ = 0u;
            bool svc6Dumped_ = false;
            uint32_t streamSvcCalls_ = 0u;
            uint32_t streamSvcLastKey_ = 0xFFFFFFFFu;
            uint32_t streamSvcShown_ = 0u;
            uint32_t streamEntryCalls_ = 0u;
            uint32_t streamEntryShown_ = 0u;
            uint32_t streamWorkShown_ = 0u;
            uint32_t obj684C0Shown_ = 0u;
            uint32_t obj570Shown_ = 0u;
            uint32_t titleEntSeen_[96] = {};
            uint32_t titleSprSeen_[128] = {};
            uint32_t titleEntSeenCount_ = 0u;
            uint32_t titleSprSeenCount_ = 0u;
            uint32_t lastPosX_[96] = {};
            uint32_t lastPosY_[96] = {};
            uint32_t lastOp_[96] = {};
            uint32_t moveLogs_ = 0u;
            uint32_t titleSprCalls_ = 0u;
            uint32_t titleScrLogs_ = 0u;
            std::atomic<bool> menuActive_{false};

            // ---- frame-start / VBlank state -----------------------------------------------------
            uint32_t resume6Countdown_ = 600u;
            bool resume6Done_ = false;
            uint32_t titleWakeWakes_ = 0u;
            uint32_t interruptWakes_ = 0u;
            uint32_t lastHeld_ = 0u;
            uint32_t vblankTicks_ = 0u;
            uint32_t wakeDetailLogs_ = 0u;
            uint32_t pageHash_[4] = {};
            bool seed4Logged_ = false;

            // ---- guest frame-start hook ---------------------------------------------------------
            // Replaces the title-specific branches that used to live in tol_overrides.cpp's
            // frameStartFix. Runs after the frame-start body and before the I/O pump.
            void onFrameStart(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
            {
                static const bool sTitleChain = tol::env::present("TOL_TITLE_CHAIN");
                if (sTitleChain && titlePhaseActive())
                    maybeQueueTitleChain(runtime, rdram, ctx);
                if (tol::env::present("TOL_TITLE_RESUME6"))
                {
                    if (hostMovieEnded.load(std::memory_order_relaxed) && !resume6Done_)
                    {
                        if (resume6Countdown_ > 0u)
                        {
                            --resume6Countdown_;
                        }
                        else
                        {
                            resume6Done_ = true;
                            const int rc1 = runtime->eeScheduler().resumeThread(6, false);
                            const int rc2 = runtime->eeScheduler().wakeupThread(6, false);
                            std::fprintf(stderr, "[titlechain] resume+wake tid 6 rc=%d/%d\n", rc1, rc2);
                        }
                    }
                }
                // TOL_TITLE_WAKE=1: FUN_00258F20 (the unit start's last step) sets manager+0x24=1, kicks
                // the graphics threads and then SleepThread()s. The stream service walk (FUN_00259848)
                // refuses to process its entry while manager+0x24 is 1, so the sleeper must be woken each
                // frame - the reference's VBlank does it.
                static const bool sTitleWake = tol::env::present("TOL_TITLE_WAKE");
                if (sTitleWake && runtime->Load32(rdram, ctx, kStreamManagerBusyWord) == 1u)
                {
                    const int32_t sleeper = busySleeperTid.load(std::memory_order_relaxed);
                    if (sleeper > 0)
                    {
                        const int rc = runtime->eeScheduler().wakeupThread(sleeper, false);
                        if (++titleWakeWakes_ <= 8u || (titleWakeWakes_ % 300u) == 0u)
                            std::fprintf(stderr, "[titlewake] #%u wake tid=%d rc=%d (mgr24=1)\n", titleWakeWakes_,
                                         sleeper, rc);
                    }
                }
            }

            // TOL_TITLE_WAKE on the GS interrupt path: the GS interrupt runs every frame independent of
            // the frame tick, which can bail after boot. Wake the recorded unit-start sleeper while
            // manager+0x24 is 1 (the reference's VBlank wake).
            void onGuestInterrupt(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
            {
                static const bool sWake = tol::env::present("TOL_TITLE_WAKE");
                if (!sWake || runtime->Load32(rdram, ctx, kStreamManagerBusyWord) != 1u)
                    return;
                auto &ee = runtime->eeScheduler();
                int woken = -1;
                const int32_t recorded = busySleeperTid.load(std::memory_order_relaxed);
                if (recorded > 0)
                {
                    GuestThread *t = ee.thread(recorded);
                    if (t != nullptr && t->status == EeThreadStatus::Waiting &&
                        t->wait.reason == EeWaitReason::Sleep && ee.wakeupThread(recorded, false) == 0)
                        woken = recorded;
                }
                if (woken < 0)
                {
                    for (int id = 1; id <= 8; ++id)
                    {
                        GuestThread *t = ee.thread(id);
                        if (t == nullptr || t->status != EeThreadStatus::Waiting ||
                            t->wait.reason != EeWaitReason::Sleep)
                            continue;
                        if (ee.wakeupThread(id, false) == 0)
                        {
                            woken = id;
                            break;
                        }
                    }
                }
                if (++interruptWakes_ <= 8u || (interruptWakes_ % 300u) == 0u)
                    std::fprintf(stderr, "[titlewake] #%u mgr24=1 -> woke tid=%d (recorded=%d)\n", interruptWakes_,
                                 woken, recorded);
            }

            // TOL_TITLE_CHAIN=1: the movie stage's "show" callback (FUN_002062A0, vtable 0x3D47D0+8) is
            // never entered in the port, so the title chain (FUN_003353C0 -> FUN_002542D0 -> ... ->
            // ResumeThread(6)) never starts and tid 6 (entry 0x198F38, the reference's title/graphics
            // thread) stays suspended. Start the chain once when the title phase becomes active, using
            // the scene manager captured from the stage object (+0x14).
            void maybeQueueTitleChain(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
            {
                if (!titlePhaseActive())
                    return;
                bool expected = false;
                if (!titleChainQueued.compare_exchange_strong(expected, true, std::memory_order_relaxed))
                    return;
                const uint32_t mgr = movieSceneManager.load(std::memory_order_relaxed);
                const bool mgrOk = mgr >= 0x00100000u && mgr + 0x80u < PS2_RAM_SIZE;
                // Table 0x49C820 (registered by FUN_001B7580): entry 6 is set to 0x198BF8 by the CRI/ADX
                // init FUN_001997A8; 0x258E88 -> 0x1B75D8(6) -> 0x198BF8 -> FUN_00198B20(thread) ->
                // ResumeThread.
                std::fprintf(stderr, "[titlechain] table6 fn=0x%08X arg=0x%08X\n",
                             runtime->Load32(rdram, ctx, 0x0049C820u + 6u * 8u),
                             runtime->Load32(rdram, ctx, 0x0049C820u + 6u * 8u + 4u));
                std::fprintf(stderr, "[titlechain] manager=0x%08X +70=%u\n", mgr,
                             mgrOk ? runtime->Load32(rdram, ctx, mgr + 0x70u) : 0u);
                if (!mgrOk || runtime->lookupFunction(0x003353C0u) == nullptr)
                    return;

                // FUN_003353C0 branches on manager+0x70: 0 -> start the unit chain (FUN_002542D0), 1 ->
                // the manager+4 vtable[0x18] path. The manager constructor (FUN_00335170) initialises
                // only up to +0x6c, so +0x70..+0x7c are the allocator's leftovers; the port's block held
                // 0xE700F8 and took neither path. The reference at the title has 0 here.
                const uint32_t old70 = runtime->Load32(rdram, ctx, mgr + 0x70u);
                runtime->Store32(rdram, ctx, mgr + 0x70u, 0u);
                runtime->Store32(rdram, ctx, mgr + 0x74u, 0u);
                runtime->Store32(rdram, ctx, mgr + 0x78u, 0u);
                std::fprintf(stderr, "[titlechain] manager +70 0x%08X -> 0, +74/+78 -> 0\n", old70);
                GuestInvocation inv{};
                inv.kind = GuestInvocationKind::Interrupt;
                inv.context = *ctx;
                inv.context.pc = 0x003353C0u;
                SET_GPR_U32(&inv.context, 4, mgr);
                SET_GPR_U32(&inv.context, 29, 0u);
                SET_GPR_U32(&inv.context, 31, 0u);
                runtime->eeScheduler().queueInvocation(std::move(inv));
                std::fprintf(stderr, "[titlechain] queued FUN_003353C0(0x%08X)\n", mgr);
                // The chain's last step (FUN_00258F20) sets manager+0x24=1, kicks the graphics threads
                // and SleepThread()s; the record below is the thread that will park there (the invocation
                // runs on this thread), so the per-frame wake can find it.
                busySleeperTid.store(runtime->eeScheduler().currentThreadId(), std::memory_order_relaxed);
                // TOL_TITLE_CLEAR24=1 (diagnostic/fix candidate): the stream manager's busy word
                // (0x3B9A34) is 1 and never returns to 0, which makes FUN_00259848 skip the only
                // registered entry. Clearing it lets the next service iteration process the entry.
                if (tol::env::present("TOL_TITLE_CLEAR24"))
                {
                    std::fprintf(stderr, "[titlechain] mgr24 0x%08X -> 0\n",
                                 runtime->Load32(rdram, ctx, 0x003B9A34u));
                    runtime->Store32(rdram, ctx, 0x003B9A34u, 0u);
                }
                // TOL_TITLE_SEED24=1 (diagnostic): the movie object (0xB64A40) never receives the CRI
                // "stream ready" event that sets its +0x4C to 3 (FUN_00253D70 -> 0x253C00 -> 0x268208),
                // so its state machine stays at 1 and FUN_00268570 never calls 0x268688.
                if (tol::env::present("TOL_TITLE_SEED24"))
                {
                    std::fprintf(stderr, "[titlechain] movie 0x00B64A40 +0x4C 0x%08X -> 3\n",
                                 runtime->Load32(rdram, ctx, 0x00B64A40u + 0x4Cu));
                    runtime->Store32(rdram, ctx, 0x00B64A40u + 0x4Cu, 3u);
                }
                // Deliberately NOT queuing the service dispatch helper FUN_00259500(streamObj, 1,
                // workBuf): that handler is invoked by the guest's own service loop after the
                // unit-start chain has run. Queuing it here runs it before the stream/scene state
                // exists, sets manager+0x24 (0x3B9A34) and leaves it stuck at 1, which freezes the
                // title thread instead of building the title. The original clean title runs only
                // queued FUN_003353C0 here.
            }

            // TOL_TITLE_WAKE=1: per-VBlank pump. The unit start (FUN_00258F20) sets manager+0x24=1,
            // kicks the ADXM VSync threads and then SleepThread()s; the reference's hardware VBlank
            // wakes it, while the port has no such wake, so manager+0x24 stays 1 and FUN_00259848 skips
            // the stream entry forever. Wake the sleepers while the word is set, and nudge the graphics
            // thread (6) so it runs the service once it is clear.
            void titleVBlankPump()
            {
                if (runtimeInstance == nullptr || rdramBase == nullptr || !titlePhaseActive())
                    return;
                injectPadWord();
                // TOL_TITLE_WAKE=1: legacy post-film service-wake experiment (the dense corpus reaches
                // the title without it; the wake also changes thread priorities, so it stays opt-in).
                static const bool env = tol::env::present("TOL_TITLE_WAKE");
                auto &ee = runtimeInstance->eeScheduler();
                uint32_t mgr24 = 0u;
                int woke = -1;
                int resumed = -1;
                if (env)
                {
                    std::memcpy(&mgr24, rdramBase + 0x003B9A34u, sizeof(mgr24));
                    woke = wakeSleepingUnitStart(ee, mgr24);
                    if (mgr24 == 0u)
                        resumed = resumeTitleServiceThread(ee);
                }
                ++vblankTicks_;
                if (env && (vblankTicks_ <= 8u || (vblankTicks_ % 300u) == 0u))
                    std::fprintf(stderr, "[titlewake] #%u vblank mgr24=%u woke=%d resumed6=%d\n", vblankTicks_,
                                 mgr24, woke, resumed);
                dumpTitleVramIfRequested();
                logTitleNodeTraceIfRequested();
            }

            void injectPadWord()
            {
                // PRESS START / in-game pad mirror (default on after the film; TOL_PAD_INJECT=0 opts
                // out). The guest caches its pad word at 0x496AD0 (`FUN_00153010(0) & 8`, PAD_START),
                // normally refreshed asynchronously by the IOP pad module. That service is not
                // emulated here, so mirror the host/script held mask into the cached word on every
                // VBlank. This is what makes the title respond to real input and lets a
                // DQ8_PAD_SCRIPT drive it deterministically.
                static const bool sPadInject = [] {
                    const std::string v = tol::env::str("TOL_PAD_INJECT");
                    if (v.empty())
                        return true;
                    return !(v[0] == '0' || v[0] == 'n' || v[0] == 'N' || v[0] == 'f' || v[0] == 'F');
                }();
                if (!sPadInject)
                    return;
                const uint32_t held = ps2PadHeldMask();
                std::memcpy(rdramBase + kCachedPadWord, &held, sizeof(held));
                if (held != lastHeld_)
                {
                    lastHeld_ = held;
                    std::fprintf(stderr, "[padinject] held -> 0x%04X\n", held);
                }
            }

            // While manager+0x24 is 1, wake one sleeping thread (the unit-start sleeper).
            int wakeSleepingUnitStart(EeScheduler &ee, uint32_t mgr24)
            {
                if (mgr24 != 1u)
                    return -1;
                for (int id = 1; id <= 8; ++id)
                {
                    GuestThread *t = ee.thread(id);
                    if (t == nullptr || t->status != EeThreadStatus::Waiting ||
                        t->wait.reason != EeWaitReason::Sleep)
                        continue;
                    if (ee.wakeupThread(id, false) == 0)
                        return id;
                }
                return -1;
            }

            // While manager+0x24 is 0, resume/wake tid 6 and let it run the slot-6 service.
            int resumeTitleServiceThread(EeScheduler &ee)
            {
                seedReferenceTitleState();
                GuestThread *t6 = ee.thread(6);
                if (t6 == nullptr)
                    return -1;
                int resumed = -1;
                const int stBefore = static_cast<int>(t6->status);
                const uint32_t pcBefore = t6->context.pc;
                // Its saved pc is after the service dispatch (0x198FD0 / 0x199024 / 0x19902C), so a
                // plain resume/wake sleeps again without calling slot 6. Re-enter at the loop head
                // instead. This applies to a Sleeping or already Ready thread too: the VBlank wake
                // can leave it Ready at the post-dispatch pc, which then never runs the service.
                if (pcBefore == 0x00198FD0u || pcBefore == 0x00199024u || pcBefore == 0x0019902Cu)
                    t6->context.pc = kTid6ServiceLoopHead;
                if (t6->status == EeThreadStatus::Suspended || t6->status == EeThreadStatus::WaitingSuspended)
                {
                    ee.resumeThread(6, false);
                    resumed = 6;
                }
                t6 = ee.thread(6);
                if (t6 != nullptr && t6->status == EeThreadStatus::Waiting &&
                    t6->wait.reason == EeWaitReason::Sleep)
                {
                    ee.wakeupThread(6, false);
                    resumed = 6;
                }
                t6 = ee.thread(6);
                if (t6 != nullptr && t6->status == EeThreadStatus::Ready &&
                    t6->context.pc == kTid6ServiceLoopHead)
                    resumed = 6;
                // tid 1 (priority 24) outranks tid 6 (25) and never yields, so a Ready thread 6 is not
                // selected. Raise it while it has the service to run; the scheduler preempts on a
                // higher priority.
                if (resumed == 6)
                {
                    int oldPri = 0;
                    ee.changePriority(6, 10, false, oldPri);
                }
                if (t6 != nullptr && ++wakeDetailLogs_ <= 24u)
                    std::fprintf(stderr, "[titlewake] t6 st %d->%d pc 0x%08X->0x%08X\n", stBefore,
                                 static_cast<int>(t6->status), pcBefore, t6->context.pc);
                return resumed;
            }

            void seedReferenceTitleState()
            {
                // TOL_TITLE_SEED4=1 (diagnostic): the reference at the title has movie+0x48 = 4 and
                // movie+0x4C = 4 (measured in PCSX2: 0xB64A40 +0x48=4 +0x4C=4, and 0x268688 / 0x267CA0
                // both run). The port's stop path (0x269970 -> 0x269A10) resets both to 0, so the state
                // machine never leaves 1. Restore the reference title state while the film is over and
                // let the chain run.
                if (!tol::env::present("TOL_TITLE_SEED4"))
                    return;
                const uint32_t four = 4u;
                std::memcpy(rdramBase + 0x00B64A40u + 0x48u, &four, sizeof(four));
                std::memcpy(rdramBase + 0x00B64A40u + 0x4Cu, &four, sizeof(four));
                if (seed4Logged_)
                    return;
                seed4Logged_ = true;
                auto peek = [](uint32_t a) {
                    uint32_t v = 0u;
                    std::memcpy(&v, rdramBase + a, sizeof(v));
                    return v;
                };
                std::fprintf(stderr,
                             "[titlechain] seeded movie 4/4; stream 0xB66A80 +28=0x%08X +2C=0x%08X "
                             "+30=0x%08X +34=0x%08X +168=0x%08X\n",
                             peek(0x00B66A80u + 0x28u), peek(0x00B66A80u + 0x2Cu), peek(0x00B66A80u + 0x30u),
                             peek(0x00B66A80u + 0x34u), peek(0x00B66A80u + 0x168u));
            }

            void dumpTitleVramIfRequested()
            {
                const std::string vramDir = tol::env::str("TOL_DUMP_TITLE_VRAM_DIR");
                if (vramDir.empty())
                    return;
                if (vblankTicks_ != 30u && vblankTicks_ != 90u && vblankTicks_ != 150u)
                    return;
                const uint8_t *v = runtimeInstance->memory().getGSVRAM();
                if (v == nullptr)
                    return;
                char path[512];
                std::snprintf(path, sizeof(path), "%s/title_vram_%04u.bin", vramDir.c_str(), vblankTicks_);
                std::FILE *fp = std::fopen(path, "wb");
                if (fp == nullptr)
                    return;
                std::fwrite(v, 1u, 4u << 20, fp);
                std::fclose(fp);
                std::fprintf(stderr, "[titlevramdump] tick=%u -> %s\n", vblankTicks_, path);
            }

            void logTitleNodeTraceIfRequested()
            {
                if (!tol::env::present("TOL_TRACE_TITLEENT") || (vblankTicks_ % 120u) != 0u)
                    return;
                auto peek32 = [](uint32_t a) {
                    uint32_t v = 0u;
                    std::memcpy(&v, rdramBase + a, sizeof(v));
                    return v;
                };
                const uint32_t node = peek32(0x003DB31Cu);
                const uint8_t flag = node + 0x28u < PS2_RAM_SIZE ? rdramBase[node + 0x28u] : 0u;
                std::fprintf(stderr,
                             "[titlenode] #%u node=0x%08X flag+28=%u vt=0x%08X | globals 28c=%08X 35c=%08X "
                             "2c8=%08X 3a4=%08X\n",
                             vblankTicks_, node, static_cast<unsigned>(flag),
                             node + 4u < PS2_RAM_SIZE ? peek32(node) : 0u, peek32(0x003DB28Cu),
                             peek32(0x003DB35Cu), peek32(0x003DB2C8u), peek32(0x003DB3A4u));
                if (runtimeInstance == nullptr)
                    return;
                const uint8_t *vram = runtimeInstance->memory().getGSVRAM();
                if (vram == nullptr)
                    return;
                const uint32_t fbList[4] = {0u, 112u, 224u, 336u};
                for (int i = 0; i < 4; ++i)
                {
                    const uint32_t base = fbList[i] * 8192u;
                    uint32_t h = 2166136261u;
                    for (uint32_t o = 0u; o < 0xE0000u && base + o < (4u << 20); o += 4u)
                    {
                        h ^= *reinterpret_cast<const uint32_t *>(vram + base + o);
                        h *= 16777619u;
                    }
                    if (h != pageHash_[i])
                    {
                        pageHash_[i] = h;
                        std::fprintf(stderr, "[titlevram] #%u fbp=%u hash=%08X changed\n", vblankTicks_,
                                     fbList[i], h);
                    }
                }
                const GS &gs = runtimeInstance->gs();
                const GSFrameReg &f0 = gs.getContextFrame(0);
                const GSFrameReg &f1 = gs.getContextFrame(1);
                uint64_t dispfb2 = 0u;
                std::memcpy(&dispfb2, &runtimeInstance->memory().gs().dispfb2, sizeof(dispfb2));
                std::fprintf(stderr, "[titlevram] #%u ctxFbp=[%u,%u] dispfb2.fbp=%u\n", vblankTicks_, f0.fbp,
                             f1.fbp, static_cast<unsigned>(dispfb2 & 0x1FFu));
            }

            // ---- service slot 6 / suspend guard -------------------------------------------------
            void onSvc6(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                if (runtimeInstance == nullptr)
                {
                    runtimeInstance = runtime;
                    rdramBase = rdram;
                }
                static const bool env = tol::env::present("TOL_TRACE_SVC6");
                const uint32_t a0 = GPR_U32(ctx, 4);
                const uint32_t gateA = runtime->Load32(rdram, ctx, 0x003B9A20u); // FUN_00259568
                const uint32_t gateB = runtime->Load32(rdram, ctx, 0x003B9A0Cu); // DAT_003B9A0C
                if (!svc6Dumped_)
                {
                    svc6Dumped_ = true;
                    std::fprintf(stderr, "[svc6] table slot6:");
                    for (uint32_t i = 0u; i < 6u; ++i)
                    {
                        const uint32_t base = 0x0049C6A0u + 6u * 0x30u + i * 8u;
                        std::fprintf(stderr, " [%u]fn=0x%08X arg=0x%08X", i, runtime->Load32(rdram, ctx, base),
                                     runtime->Load32(rdram, ctx, base + 4u));
                    }
                    std::fprintf(stderr, "\n");
                }
                if (svc6Prev_ != nullptr)
                    svc6Prev_(rdram, ctx, runtime);
                const uint32_t ret = GPR_U32(ctx, 2);
                ++svc6Calls_;
                const uint32_t key = (gateA << 17) | (gateB << 9) | (ret & 0x1FFu);
                if (key != svc6LastKey_ && env && ++svc6Shown_ <= 80u)
                {
                    svc6LastKey_ = key;
                    std::fprintf(stderr, "[svc6] #%u a0=0x%08X gate3B9A20=%u gate3B9A0C=%u -> v0=%u\n", svc6Calls_,
                                 a0, gateA, gateB, ret);
                }
            }

            void onSuspendIfActive(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t id = GPR_U32(ctx, 4);
                const uint32_t ra = GPR_U32(ctx, 31);
                static const bool env = tol::env::present("TOL_TITLE_WAKE");
                // Thread 4's frame master (FUN_00198D50) parks the VSync thread (id 6) at 0x198DC4 on
                // every iteration. With the per-VBlank pump active that park undoes the resume before
                // thread 6 can run the slot-6 service, so skip exactly that call site.
                if (env && titlePhaseActive() && id == 6u && ra >= 0x00198D50u && ra < 0x00198E40u)
                {
                    if (++suspendShown_ <= 20u)
                        std::fprintf(stderr, "[susp] SKIP SuspendIfActive(6) ra=0x%08X\n", ra);
                    return;
                }
                if (suspendPrev_ != nullptr)
                    suspendPrev_(rdram, ctx, runtime);
                if (env && id == 6u && ++suspendShown_ <= 60u)
                    std::fprintf(stderr, "[susp] SuspendIfActive(6) ra=0x%08X from tid=%d\n", ra,
                                 runtime->eeScheduler().currentThreadId());
            }

            void installSvc6Probe(PS2Runtime &runtime)
            {
                if (runtime.lookupFunction(kSvc6Pc) != nullptr)
                {
                    svc6Prev_ = runtime.lookupFunction(kSvc6Pc);
                    runtime.replaceFunction(kSvc6Pc, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                        instance().onSvc6(rdram, ctx, rt);
                    });
                }
                // Per-VBlank pump (see titleVBlankPump).
                g_tolPerVBlankFn = [] { instance().titleVBlankPump(); };
                // Who suspends the graphics thread? 0x199268 is SuspendIfActive; the caller's $ra names
                // the site.
                if (runtime.lookupFunction(kSuspendIfActivePc) != nullptr)
                {
                    suspendPrev_ = runtime.lookupFunction(kSuspendIfActivePc);
                    runtime.replaceFunction(kSuspendIfActivePc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onSuspendIfActive(rdram, ctx, rt);
                                            });
                }
            }

            // ---- stream / service diagnostics (TOL_TRACE_TITLE=1) -------------------------------
            void onStreamSvc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                constexpr uint32_t kMgr = 0x003B9A10u;
                const uint32_t gate0c = runtime->Load32(rdram, ctx, 0x003B9A0Cu);
                const uint32_t gate20 = runtime->Load32(rdram, ctx, 0x003B9A20u);
                const uint32_t list = runtime->Load32(rdram, ctx, kMgr + 0x58u);
                uint32_t entries[8] = {};
                for (uint32_t i = 0u; i < 8u; ++i)
                    entries[i] = runtime->Load32(rdram, ctx, kMgr + 0x6Cu + i * 0x2B8u);
                if (streamSvcPrev_ != nullptr)
                    streamSvcPrev_(rdram, ctx, runtime);
                static const bool env = tol::env::present("TOL_TRACE_TITLE");
                const uint32_t ret = GPR_U32(ctx, 2);
                ++streamSvcCalls_;
                uint32_t key = (gate0c << 21) ^ (gate20 << 20) ^ (ret << 12) ^ (list != 0u ? 1u : 0u);
                for (uint32_t i = 0u; i < 8u; ++i)
                    key = key * 31u + (entries[i] != 0u ? 1u : 0u);
                if (env && key != streamSvcLastKey_ && ++streamSvcShown_ <= 60u)
                {
                    streamSvcLastKey_ = key;
                    std::fprintf(stderr, "[stream] #%u gate0C=%u gate20=%u list=0x%08X entries=",
                                 streamSvcCalls_, gate0c, gate20, list);
                    for (uint32_t i = 0u; i < 8u; ++i)
                        std::fprintf(stderr, " %u", entries[i]);
                    std::fprintf(stderr, " -> v0=%u\n", ret);
                }
            }

            void onStreamEntry(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t e = GPR_U32(ctx, 4);
                const uint32_t w0 = runtime->Load32(rdram, ctx, e);
                const bool ok = e >= 0x00100000u && e + 0x68u < PS2_RAM_SIZE;
                const uint32_t w4 = ok ? runtime->Load32(rdram, ctx, e + 4u) : 0u;
                const uint32_t w64 = ok ? runtime->Load32(rdram, ctx, e + 0x64u) : 0u;
                const uint32_t mgr24 = runtime->Load32(rdram, ctx, 0x003B9A34u);
                if (streamEntryPrev_ != nullptr)
                    streamEntryPrev_(rdram, ctx, runtime);
                static const bool env = tol::env::present("TOL_TRACE_TITLE");
                ++streamEntryCalls_;
                if (env && w0 != 0u && ++streamEntryShown_ <= 60u)
                    std::fprintf(stderr, "[stream] entry #%u e=0x%08X w0=%u w4=%u e64=%u mgr24=%u -> v0=%u\n",
                                 streamEntryCalls_, e, w0, w4, w64, mgr24, GPR_U32(ctx, 2));
            }

            void onStreamWork(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t e = GPR_U32(ctx, 4);
                const bool ok = e >= 0x00100000u && e + 0x70u < PS2_RAM_SIZE;
                const uint32_t obj = ok ? runtime->Load32(rdram, ctx, e + 0x40u) : 0u;
                if (streamWorkPrev_ != nullptr)
                    streamWorkPrev_(rdram, ctx, runtime);
                static const bool env = tol::env::present("TOL_TRACE_TITLE");
                if (env && ++streamWorkShown_ <= 40u)
                    std::fprintf(stderr, "[work] #%u e=0x%08X obj=0x%08X [+4]=%u [+8]=%u [+6C]=%u -> v0=%u\n",
                                 streamWorkShown_, e, obj, ok ? runtime->Load32(rdram, ctx, e + 4u) : 0u,
                                 ok ? runtime->Load32(rdram, ctx, e + 8u) : 0u,
                                 ok ? runtime->Load32(rdram, ctx, e + 0x6Cu) : 0u, GPR_U32(ctx, 2));
            }

            void onObj684C0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t obj = GPR_U32(ctx, 4);
                if (obj684C0Prev_ != nullptr)
                    obj684C0Prev_(rdram, ctx, runtime);
                static const bool env = tol::env::present("TOL_TRACE_TITLE");
                if (env && ++obj684C0Shown_ <= 40u)
                    std::fprintf(stderr, "[work] 2684C0 obj=0x%08X [+44]=%u [+48]=%u [+1C70]=0x%08X -> v0=%u\n",
                                 obj, obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                          ? runtime->Load32(rdram, ctx, obj + 0x44u) : 0u,
                                 obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x48u) : 0u,
                                 obj >= 0x00100000u && obj + 0x1C74u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x1C70u) : 0u,
                                 GPR_U32(ctx, 2));
            }

            void onObj570(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t obj = GPR_U32(ctx, 4);
                if (obj570Prev_ != nullptr)
                    obj570Prev_(rdram, ctx, runtime);
                static const bool env = tol::env::present("TOL_TRACE_TITLE");
                if (env && ++obj570Shown_ <= 40u)
                    std::fprintf(stderr, "[work] 268570 obj=0x%08X [+44]=%u [+48]=%u -> v0=%u\n", obj,
                                 obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x44u) : 0u,
                                 obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x48u) : 0u,
                                 GPR_U32(ctx, 2));
            }

            void installStreamSvcProbe(PS2Runtime &runtime)
            {
                if (runtime.lookupFunction(kStreamServicePc) != nullptr)
                {
                    streamSvcPrev_ = runtime.lookupFunction(kStreamServicePc);
                    runtime.replaceFunction(kStreamServicePc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onStreamSvc(rdram, ctx, rt);
                                            });
                }
                if (runtime.lookupFunction(kStreamEntryPc) != nullptr)
                {
                    streamEntryPrev_ = runtime.lookupFunction(kStreamEntryPc);
                    runtime.replaceFunction(kStreamEntryPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onStreamEntry(rdram, ctx, rt);
                                            });
                }
            }

            void installStreamWorkProbe(PS2Runtime &runtime)
            {
                if (runtime.lookupFunction(kStreamWorkPc) != nullptr)
                {
                    streamWorkPrev_ = runtime.lookupFunction(kStreamWorkPc);
                    runtime.replaceFunction(kStreamWorkPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onStreamWork(rdram, ctx, rt);
                                            });
                }
                if (runtime.lookupFunction(kObj684C0Pc) != nullptr)
                {
                    obj684C0Prev_ = runtime.lookupFunction(kObj684C0Pc);
                    runtime.replaceFunction(kObj684C0Pc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onObj684C0(rdram, ctx, rt);
                                            });
                }
                if (runtime.lookupFunction(kObj570Pc) != nullptr)
                {
                    obj570Prev_ = runtime.lookupFunction(kObj570Pc);
                    runtime.replaceFunction(kObj570Pc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onObj570(rdram, ctx, rt);
                                            });
                }
            }

            // ---- title entity / sprite probes (TOL_TRACE_TITLEENT=1) ----------------------------
            // Post-film the loader node builds the title from four 2D wrapper objects (FUN_00305050)
            // whose entities are drawn through the same renderer path as the startup cards: entity
            // draw FUN_001EC150 and sprite quad builder FUN_00239D00. Log which entities/sprites are
            // submitted after the film and what texture object they carry.
            void onTitleEntityDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                static const bool env = tol::env::present("TOL_TRACE_TITLEENT");
                if (env && hostMovieEnded.load(std::memory_order_relaxed) && titleEntSeenCount_ < 96u)
                    logTitleEntityDraw(rdram, ctx, runtime);
                if (titleEntPrev_ != nullptr)
                    titleEntPrev_(rdram, ctx, runtime);
            }

            void logTitleEntityDraw(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t ent = GPR_U32(ctx, 4);
                if (ent < 0x00100000u || ent + 0x80u >= PS2_RAM_SIZE)
                    return;
                if (ent == kTitleMenuEntity)
                    menuActive_.store(true, std::memory_order_relaxed);
                uint32_t found = 0xFFFFFFFFu;
                for (uint32_t i = 0u; i < titleEntSeenCount_; ++i)
                {
                    if (titleEntSeen_[i] == ent)
                    {
                        found = i;
                        break;
                    }
                }
                const uint32_t posX = runtime->Load32(rdram, ctx, ent + 0x40u);
                const uint32_t posY = runtime->Load32(rdram, ctx, ent + 0x44u);
                const uint32_t op = runtime->Load32(rdram, ctx, ent + 0x5cu);
                if (found == 0xFFFFFFFFu)
                {
                    found = titleEntSeenCount_;
                    titleEntSeen_[titleEntSeenCount_] = ent;
                    ++titleEntSeenCount_;
                    const uint32_t sprite = runtime->Load32(rdram, ctx, ent + 0x68u);
                    std::fprintf(stderr,
                                 "[titleent] #%u ent=0x%08X sprite=0x%08X flags=0x%04X pos=(%08X,%08X,%08X,%08X) "
                                 "scale=(%08X,%08X,%08X) op=%08X\n",
                                 titleEntSeenCount_, ent, sprite, runtime->Load16(rdram, ctx, ent + 0x6eu),
                                 runtime->Load32(rdram, ctx, ent + 0x40u), runtime->Load32(rdram, ctx, ent + 0x44u),
                                 runtime->Load32(rdram, ctx, ent + 0x48u), runtime->Load32(rdram, ctx, ent + 0x4cu),
                                 runtime->Load32(rdram, ctx, ent + 0x50u), runtime->Load32(rdram, ctx, ent + 0x54u),
                                 runtime->Load32(rdram, ctx, ent + 0x58u), runtime->Load32(rdram, ctx, ent + 0x5cu));
                    std::fprintf(stderr, "[titleent]   mtx:");
                    for (uint32_t off = 0x10u; off < 0x40u; off += 4u)
                        std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, ent + off));
                    std::fprintf(stderr, " | vt0=%08X\n", runtime->Load32(rdram, ctx, sprite));
                    lastPosX_[found] = posX;
                    lastPosY_[found] = posY;
                    lastOp_[found] = op;
                    return;
                }
                if ((posX != lastPosX_[found] || posY != lastPosY_[found] || op != lastOp_[found]) &&
                    moveLogs_ < 160u)
                {
                    ++moveLogs_;
                    lastPosX_[found] = posX;
                    lastPosY_[found] = posY;
                    lastOp_[found] = op;
                    std::fprintf(stderr, "[titleent] move #%u ent=0x%08X pos=(%08X,%08X) op=%08X\n",
                                 found + 1u, ent, posX, posY, op);
                }
            }

            void onTitleSprite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                static const bool env = tol::env::present("TOL_TRACE_TITLEENT");
                if (env && hostMovieEnded.load(std::memory_order_relaxed))
                    logTitleSprite(rdram, ctx, runtime);
                if (titleSprPrev_ != nullptr)
                    titleSprPrev_(rdram, ctx, runtime);
            }

            void logTitleSprite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                const uint32_t spr = GPR_U32(ctx, 4);
                if (spr < 0x00100000u || spr + 0x40u >= PS2_RAM_SIZE)
                    return;
                if (titleSprCalls_ < 80u)
                {
                    ++titleSprCalls_;
                    const uint32_t gfxCtx = runtime->Load32(rdram, ctx, GPR_U32(ctx, 28) + 0xFFFF85FCu);
                    const uint8_t *const sp = ps2GetScratchpadHostPtr();
                    uint32_t loader = 0u, xform = 0u, bufIdx = 0u, vcount = 0u, vtotal = 0u, tail = 0u;
                    uint32_t texDesc = 0u, prim = 0u;
                    if (sp != nullptr && gfxCtx >= 0x70000000u && gfxCtx < 0x70004000u)
                    {
                        const uint32_t base = gfxCtx & 0x3FFFu;
                        auto rd = [&](uint32_t off) {
                            uint32_t v = 0u;
                            std::memcpy(&v, sp + ((base + off) & 0x3FFFu), 4u);
                            return v;
                        };
                        loader = rd(0x1248u);
                        xform = rd(0x124Cu);
                        bufIdx = rd(0x1250u);
                        vcount = rd(0x1254u);
                        vtotal = rd(0x1258u);
                        tail = rd(0x125Cu);
                        texDesc = rd(0x12E0u);
                        prim = rd(0x12FCu);
                    }
                    const uint32_t tex = runtime->Load32(rdram, ctx, spr + 0x20u);
                    uint32_t q0[4] = {}, q3[4] = {}, q8[4] = {};
                    if (const uint8_t *vu0 = runtime->memory().getVU0Data())
                    {
                        std::memcpy(q0, vu0 + 0x00u, 16u);
                        std::memcpy(q3, vu0 + 0x30u, 16u);
                        std::memcpy(q8, vu0 + 0x80u, 16u);
                    }
                    std::fprintf(stderr,
                                 "[titlespr] call#%u spr=0x%08X xywh=%d,%d,%d,%d rgba=%u,%u,%u,%u tex=0x%08X "
                                 "uv=%u,%u,%u,%u | gfx=0x%08X loader=%08X xform=%08X buf=%u vcnt=%u vtot=%u "
                                 "tail=%u prim=%08X texDesc=%08X | q0=%08X,%08X,%08X,%08X q3=%08X,%08X,%08X,%08X "
                                 "q8=%08X,%08X,%08X,%08X\n",
                                 titleSprCalls_, spr,
                                 static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x14u)),
                                 static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x16u)),
                                 static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x18u)),
                                 static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x1au)),
                                 runtime->Load8(rdram, ctx, spr + 0x1cu), runtime->Load8(rdram, ctx, spr + 0x1du),
                                 runtime->Load8(rdram, ctx, spr + 0x1eu), runtime->Load8(rdram, ctx, spr + 0x1fu), tex,
                                 runtime->Load32(rdram, ctx, spr + 0x24u), runtime->Load32(rdram, ctx, spr + 0x28u),
                                 runtime->Load32(rdram, ctx, spr + 0x2cu), runtime->Load32(rdram, ctx, spr + 0x30u),
                                 gfxCtx, loader, xform, bufIdx, vcount, vtotal, tail, prim, texDesc,
                                 q0[0], q0[1], q0[2], q0[3], q3[0], q3[1], q3[2], q3[3],
                                 q8[0], q8[1], q8[2], q8[3]);
                }
                if (titleSprSeenCount_ >= 128u)
                    return;
                for (uint32_t i = 0u; i < titleSprSeenCount_; ++i)
                {
                    if (titleSprSeen_[i] == spr)
                        return;
                }
                titleSprSeen_[titleSprSeenCount_] = spr;
                ++titleSprSeenCount_;
                const uint32_t tex = runtime->Load32(rdram, ctx, spr + 0x20u);
                const bool texReadable = tex >= 0x00100000u && tex + 0x10u < PS2_RAM_SIZE;
                std::fprintf(stderr,
                             "[titlespr] #%u spr=0x%08X xywh=%d,%d,%d,%d rgba=%u,%u,%u,%u tex=0x%08X "
                             "uv=%u,%u,%u,%u texw=%08X,%08X,%08X,%08X\n",
                             titleSprSeenCount_, spr,
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x14u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x16u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x18u)),
                             static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x1au)),
                             runtime->Load8(rdram, ctx, spr + 0x1cu), runtime->Load8(rdram, ctx, spr + 0x1du),
                             runtime->Load8(rdram, ctx, spr + 0x1eu), runtime->Load8(rdram, ctx, spr + 0x1fu), tex,
                             runtime->Load32(rdram, ctx, spr + 0x24u), runtime->Load32(rdram, ctx, spr + 0x28u),
                             runtime->Load32(rdram, ctx, spr + 0x2cu), runtime->Load32(rdram, ctx, spr + 0x30u),
                             texReadable ? runtime->Load32(rdram, ctx, tex + 0x00u) : 0u,
                             texReadable ? runtime->Load32(rdram, ctx, tex + 0x04u) : 0u,
                             texReadable ? runtime->Load32(rdram, ctx, tex + 0x08u) : 0u,
                             texReadable ? runtime->Load32(rdram, ctx, tex + 0x0cu) : 0u);
            }

            void installTitleEntityProbe(PS2Runtime &runtime)
            {
                if (!tol::env::present("TOL_TRACE_TITLEENT"))
                    return;
                if (PS2Runtime::RecompiledFunction ent = runtime.lookupFunction(kEntityDrawPc))
                {
                    titleEntPrev_ = ent;
                    runtime.replaceFunction(kEntityDrawPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onTitleEntityDraw(rdram, ctx, rt);
                                            });
                    std::fprintf(stderr, "[titleent] probe installed on 0x%08X\n", kEntityDrawPc);
                }
                if (PS2Runtime::RecompiledFunction spr = runtime.lookupFunction(kSpriteBuilderPc))
                {
                    titleSprPrev_ = spr;
                    runtime.replaceFunction(kSpriteBuilderPc,
                                            [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                                instance().onTitleSprite(rdram, ctx, rt);
                                            });
                    std::fprintf(stderr, "[titleent] probe installed on 0x%08X\n", kSpriteBuilderPc);
                }
            }

            // ---- title-screen phase probe (TOL_TRACE_TITLESCR=1) --------------------------------
            // The title screen object (vtable 0x3DA320) is stepped by FUN_00365630 (vtable+0x38). Its
            // phase word obj+0x70 starts at 1 from the constructor and dispatches 1 -> FUN_00365700
            // (save-data probe), 3 -> FUN_00365CD0, 4 -> FUN_00365FD0. obj+0x74 is the sub-phase and
            // obj+0x80 a result/error code.
            void onTitleScreenStep(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
            {
                static const bool sEnv = tol::env::present("TOL_TRACE_TITLESCR");
                if (sEnv && titleScrLogs_ < 240u)
                {
                    const uint32_t obj = GPR_U32(ctx, 4);
                    if (obj >= 0x00100000u && obj + 0x90u < PS2_RAM_SIZE)
                    {
                        ++titleScrLogs_;
                        const auto s16 = [&](uint32_t address) {
                            return static_cast<int>(static_cast<int16_t>(runtime->Load16(rdram, ctx, address)));
                        };
                        std::fprintf(stderr,
                                     "[titlescr] #%u obj=0x%08X phase=%u next=%d sub=%u res=0x%08X inner=0x%08X "
                                     "cardCount=%d max=%d\n",
                                     titleScrLogs_, obj, runtime->Load16(rdram, ctx, obj + 0x70u),
                                     s16(obj + 0x72u), runtime->Load32(rdram, ctx, obj + 0x74u),
                                     runtime->Load32(rdram, ctx, obj + 0x80u),
                                     runtime->Load32(rdram, ctx, obj + 0x04u), s16(0x004E9144u),
                                     s16(0x004E914Cu));
                    }
                }
                if (titleScrPrev_ != nullptr)
                    titleScrPrev_(rdram, ctx, runtime);
            }

            void installTitleScreenProbe(PS2Runtime &runtime)
            {
                if (!tol::env::present("TOL_TRACE_TITLESCR"))
                    return;
                PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(kTitleScreenStepPc);
                if (prev == nullptr)
                {
                    std::fprintf(stderr, "[titlescr] 0x%08X missing from the function table\n", kTitleScreenStepPc);
                    return;
                }
                titleScrPrev_ = prev;
                runtime.replaceFunction(kTitleScreenStepPc,
                                        [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt) {
                                            instance().onTitleScreenStep(rdram, ctx, rt);
                                        });
                std::fprintf(stderr, "[titlescr] probe installed on 0x%08X\n", kTitleScreenStepPc);
            }
        };
    } // namespace

    bool isMenuActive()
    {
        return TitleMenuFeature::instance().menuActive();
    }

    void install(PS2Runtime &runtime)
    {
        TitleMenuFeature::instance().install(runtime);
    }
} // namespace tol::features::titleScreen
