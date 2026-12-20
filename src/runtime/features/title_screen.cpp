// Title screen feature: title chain, per-VBlank wake, PRESS START pad refresh and title diagnostics.
// See title_screen.h for the game stage, guest addresses, memory layouts and environment switches.

#include "title_screen.h"

#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "runtime/ee_scheduler.h"
#include "runtime/features/feature_state.h"
#include "runtime/ps2_pad_host.h"
#include "runtime/tol_env.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// Defined in ps2_runtime.cpp: per-VBlank pump invoked by the runtime every guest VSync. The title
// feature installs titleVBlankPump here when TOL_TITLE_WAKE/TOL_PAD_INJECT are used.
extern void (*g_tolPerVBlankFn)();

namespace tol::features::titleScreen
{
    using namespace tol::state;

    namespace
    {
        // Previous body of FUN_00259500 (service slot 6 dispatcher) when TOL_TRACE_SVC6 wraps it.
        PS2Runtime::RecompiledFunction gSvc6Prev = nullptr;
    // TOL_TITLE_CHAIN=1: the movie stage's "show" callback (FUN_002062A0, vtable 0x3D47D0+8) is never entered
    // in the port, so the title chain (FUN_003353C0 -> FUN_002542D0 -> ... -> ResumeThread(6)) never starts
    // and tid 6 (entry 0x198F38, the reference's title/graphics thread) stays suspended. Start the chain once
    // when the title phase becomes active, using the scene manager captured from the stage object (+0x14).
    // Called from both the frame tick and the per-VBlank pump (whichever runs first) so a run that skips the
    // frame tick during the host movie's last window still starts the chain deterministically.
    void maybeQueueTitleChainImpl(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        static const bool sTitleChain = tol::env::present("TOL_TITLE_CHAIN");
        if (!sTitleChain || !titlePhaseActive())
            return;
        bool expected = false;
        if (!titleChainQueued.compare_exchange_strong(expected, true, std::memory_order_relaxed))
            return;
        const uint32_t mgr = movieSceneManager.load(std::memory_order_relaxed);
        const bool mgrOk = mgr >= 0x00100000u && mgr + 0x80u < PS2_RAM_SIZE;
        // Table 0x49C820 (registered by FUN_001B7580): entry 6 is set to 0x198BF8 by the CRI/ADX init
        // FUN_001997A8; 0x258E88 -> 0x1B75D8(6) -> 0x198BF8 -> FUN_00198B20(thread) -> ResumeThread.
        std::fprintf(stderr, "[titlechain] table6 fn=0x%08X arg=0x%08X\n",
                     runtime->Load32(rdram, ctx, 0x0049C820u + 6u * 8u),
                     runtime->Load32(rdram, ctx, 0x0049C820u + 6u * 8u + 4u));
        std::fprintf(stderr, "[titlechain] manager=0x%08X +70=%u\n", mgr,
                     mgrOk ? runtime->Load32(rdram, ctx, mgr + 0x70u) : 0u);
        if (mgrOk && runtime->lookupFunction(0x003353C0u) != nullptr)
        {
            // FUN_003353C0 branches on manager+0x70: 0 -> start the unit chain (FUN_002542D0), 1 -> the
            // manager+4 vtable[0x18] path. The manager constructor (FUN_00335170) initialises only up to
            // +0x6c, so +0x70..+0x7c are the allocator's leftovers; the port's block held 0xE700F8 and
            // took neither path. The reference at the title has 0 here.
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
            // The chain's last step (FUN_00258F20) sets manager+0x24=1, kicks the graphics threads and
            // SleepThread()s; the record below is the thread that will park there (the invocation runs on
            // this thread), so the per-frame wake can find it.
            busySleeperTid.store(runtime->eeScheduler().currentThreadId(), std::memory_order_relaxed);
            // TOL_TITLE_CLEAR24=1 (diagnostic/fix candidate): the stream manager's busy word
            // (0x3B9A34) is 1 and never returns to 0, which makes FUN_00259848 skip the only registered
            // entry. Clearing it lets the next service iteration process the entry.
            if (tol::env::present("TOL_TITLE_CLEAR24"))
            {
                std::fprintf(stderr, "[titlechain] mgr24 0x%08X -> 0\n",
                             runtime->Load32(rdram, ctx, 0x003B9A34u));
                runtime->Store32(rdram, ctx, 0x003B9A34u, 0u);
            }
            // TOL_TITLE_SEED24=1 (diagnostic): the movie object (0xB64A40) never receives the CRI
            // "stream ready" event that sets its +0x4C to 3 (FUN_00253D70 -> 0x253C00 -> 0x268208), so its
            // state machine stays at 1 and FUN_00268570 never calls 0x268688. Seed the word once and watch
            // how far the decode chain gets; if it stops at 0x266540/0x267CA0 the IOP read is the only gap.
            if (tol::env::present("TOL_TITLE_SEED24"))
            {
                std::fprintf(stderr, "[titlechain] movie 0x00B64A40 +0x4C 0x%08X -> 3\n",
                             runtime->Load32(rdram, ctx, 0x00B64A40u + 0x4Cu));
                runtime->Store32(rdram, ctx, 0x00B64A40u + 0x4Cu, 3u);
            }
            // The reference's service dispatcher (0x1B7688, slot 0) follows the stage start with
            // 0x259500(stream, 1, workBuffer). The port's pump never reaches that call, which is why the
            // title loop link is entered once and returns. Queue it after the stage start with the
            // manager's own stream (+4) and work buffer (+0x60).
            const uint32_t streamObj = runtime->Load32(rdram, ctx, mgr + 0x04u);
            const uint32_t workBuf = runtime->Load32(rdram, ctx, mgr + 0x60u);
            if (runtime->lookupFunction(0x00259500u) != nullptr && streamObj >= 0x00100000u)
            {
                GuestInvocation inv2{};
                inv2.kind = GuestInvocationKind::Interrupt;
                inv2.context = *ctx;
                inv2.context.pc = 0x00259500u;
                SET_GPR_U32(&inv2.context, 4, streamObj);
                SET_GPR_U32(&inv2.context, 5, 1u);
                SET_GPR_U32(&inv2.context, 6, workBuf);
                SET_GPR_U32(&inv2.context, 29, 0u);
                SET_GPR_U32(&inv2.context, 31, 0u);
                runtime->eeScheduler().queueInvocation(std::move(inv2));
                std::fprintf(stderr, "[titlechain] queued 0x259500(0x%08X, 1, 0x%08X)\n", streamObj, workBuf);
            }
            // TOL_TITLE_RESUME6=1: the real chain reaches ResumeThread(6) through the service dispatcher
            // (0x259B20 -> 0x1B75D8 -> 0x198B20), which the port's pump never runs. Once the scene setup
            // above has run, resume+wake the title/graphics thread (entry 0x198F38) after a short delay.
            static uint32_t sResumeDelay = 0u;
            sResumeDelay = 600u;
            (void)sResumeDelay;
        }
    }

    // TOL_TITLE_WAKE=1: per-VBlank pump. The unit start (FUN_00258F20) sets manager+0x24=1, kicks the ADXM
    // VSync threads and then SleepThread()s; the reference's hardware VBlank wakes it, while the port has no
    // such wake, so manager+0x24 stays 1 and FUN_00259848 skips the stream entry forever. Wake the sleepers
    // while the word is set, and nudge the graphics thread (6) so it runs the service once it is clear.
    void titleVBlankPump()
    {
        static const bool env = tol::env::present("TOL_TITLE_WAKE");
        if (!env || runtimeInstance == nullptr || rdramBase == nullptr || !titlePhaseActive())
            return;
        if (!titleChainQueued.load(std::memory_order_relaxed))
        {
            R5900Context baseCtx{};
            if (GuestThread *cur = runtimeInstance->eeScheduler().thread(
                    runtimeInstance->eeScheduler().currentThreadId()))
                baseCtx = cur->context;
            maybeQueueTitleChainImpl(runtimeInstance, rdramBase, &baseCtx);
        }
        // TOL_PAD_INJECT=1: the loader's "PRESS START" node (FUN_002055B0) tests the guest's cached pad
        // word at 0x496AD0 (`FUN_00153010(0) & 8`, PAD_START), which the pad service normally refreshes
        // asynchronously from the IOP. While the EE is parked inside that node nothing polls the pad, so
        // the word stays 0 and the node always takes its timeout path. Mirroring the held mask into it
        // per VBlank is what the hardware pad module does for the reference.
        if (tol::env::present("TOL_PAD_INJECT"))
        {
            const uint32_t held = ps2PadHeldMask();
            std::memcpy(rdramBase + 0x00496AD0u, &held, sizeof(held));
            static uint32_t sLastHeld = 0u;
            if (held != sLastHeld)
            {
                sLastHeld = held;
                std::fprintf(stderr, "[padinject] held -> 0x%04X\n", held);
            }
        }
        uint32_t mgr24 = 0u;
        std::memcpy(&mgr24, rdramBase + 0x003B9A34u, sizeof(mgr24));
        auto &ee = runtimeInstance->eeScheduler();
        int woke = -1, resumed = -1;
        if (mgr24 == 1u)
        {
            for (int id = 1; id <= 8; ++id)
            {
                GuestThread *t = ee.thread(id);
                if (t == nullptr || t->status != EeThreadStatus::Waiting || t->wait.reason != EeWaitReason::Sleep)
                    continue;
                if (ee.wakeupThread(id, false) == 0)
                {
                    woke = id;
                    break;
                }
            }
        }
        else
        {
            // TOL_TITLE_SEED4=1 (diagnostic): the reference at the title has movie+0x48 = 4 and movie+0x4C = 4
            // (measured in PCSX2: 0xB64A40 +0x48=4 +0x4C=4, and 0x268688 / 0x267CA0 both run). The port's stop
            // path (0x269970 -> 0x269A10) resets both to 0, so the state machine never leaves 1. Restore the
            // reference title state while the film is over and let the chain run.
            if (tol::env::present("TOL_TITLE_SEED4"))
            {
                const uint32_t four = 4u;
                std::memcpy(rdramBase + 0x00B64A40u + 0x48u, &four, sizeof(four));
                std::memcpy(rdramBase + 0x00B64A40u + 0x4Cu, &four, sizeof(four));
                static bool sLogged = false;
                if (!sLogged)
                {
                    sLogged = true;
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
            }
            GuestThread *t6 = ee.thread(6);
            if (t6 != nullptr)
            {
                const int stBefore = static_cast<int>(t6->status);
                const uint32_t pcBefore = t6->context.pc;
                if (t6->status == EeThreadStatus::Suspended || t6->status == EeThreadStatus::WaitingSuspended)
                {
                    // Its saved pc is after the service dispatch (0x198FD0 / 0x199024 / 0x19902C), so a plain
                    // resume sleeps again without calling slot 6. Re-enter at the loop head instead.
                    const uint32_t pc = t6->context.pc;
                    if (pc == 0x00198FD0u || pc == 0x00199024u || pc == 0x0019902Cu)
                        t6->context.pc = 0x00198FA0u;
                    ee.resumeThread(6, false);
                    resumed = 6;
                }
                t6 = ee.thread(6);
                if (t6 != nullptr && t6->status == EeThreadStatus::Waiting && t6->wait.reason == EeWaitReason::Sleep)
                {
                    ee.wakeupThread(6, false);
                    resumed = 6;
                }
                // tid 1 (priority 24) outranks tid 6 (25) and never yields, so a Ready thread 6 is not selected.
                // Raise it while it has the service to run; the scheduler preempts on a higher priority.
                if (resumed == 6)
                {
                    int oldPri = 0;
                    ee.changePriority(6, 10, false, oldPri);
                }
                static uint32_t sDetail = 0u;
                if (t6 != nullptr && ++sDetail <= 24u)
                    std::fprintf(stderr, "[titlewake] t6 st %d->%d pc 0x%08X->0x%08X\n", stBefore,
                                 static_cast<int>(t6->status), pcBefore, t6->context.pc);
            }
        }
        static uint32_t sTicks = 0u;
        if (++sTicks <= 8u || (sTicks % 300u) == 0u)
            std::fprintf(stderr, "[titlewake] #%u vblank mgr24=%u woke=%d resumed6=%d\n", sTicks, mgr24, woke,
                         resumed);
        if (const std::string vramDir = tol::env::str("TOL_DUMP_TITLE_VRAM_DIR"); !vramDir.empty())
        {
            if (sTicks == 30u || sTicks == 90u || sTicks == 150u)
            {
                if (const uint8_t *v = runtimeInstance->memory().getGSVRAM())
                {
                    char path[512];
                    std::snprintf(path, sizeof(path), "%s/title_vram_%04u.bin", vramDir.c_str(), sTicks);
                    if (std::FILE *fp = std::fopen(path, "wb"))
                    {
                        std::fwrite(v, 1u, 4u << 20, fp);
                        std::fclose(fp);
                        std::fprintf(stderr, "[titlevramdump] tick=%u -> %s\n", sTicks, path);
                    }
                }
            }
        }
        if (tol::env::present("TOL_TRACE_TITLEENT") && ((sTicks % 120u) == 0u))
        {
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
                         sTicks, node, static_cast<unsigned>(flag), node + 4u < PS2_RAM_SIZE ? peek32(node) : 0u,
                         peek32(0x003DB28Cu), peek32(0x003DB35Cu), peek32(0x003DB2C8u), peek32(0x003DB3A4u));
            if (runtimeInstance != nullptr)
            {
                const uint8_t *vram = runtimeInstance->memory().getGSVRAM();
                if (vram != nullptr)
                {
                    static uint32_t sPageHash[4] = {0u, 0u, 0u, 0u};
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
                        if (h != sPageHash[i])
                        {
                            sPageHash[i] = h;
                            std::fprintf(stderr, "[titlevram] #%u fbp=%u hash=%08X changed\n", sTicks, fbList[i], h);
                        }
                    }
                    const GS &gs = runtimeInstance->gs();
                    const GSFrameReg &f0 = gs.getContextFrame(0);
                    const GSFrameReg &f1 = gs.getContextFrame(1);
                    uint64_t dispfb2 = 0u;
                    std::memcpy(&dispfb2, &runtimeInstance->memory().gs().dispfb2, sizeof(dispfb2));
                    std::fprintf(stderr, "[titlevram] #%u ctxFbp=[%u,%u] dispfb2.fbp=%u\n", sTicks, f0.fbp, f1.fbp,
                                 static_cast<unsigned>(dispfb2 & 0x1FFu));
                }
            }
        }
    }

    void svc6Probe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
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
        static bool sDumped = false;
        if (!sDumped)
        {
            sDumped = true;
            std::fprintf(stderr, "[svc6] table slot6:");
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                const uint32_t base = 0x0049C6A0u + 6u * 0x30u + i * 8u;
                std::fprintf(stderr, " [%u]fn=0x%08X arg=0x%08X", i, runtime->Load32(rdram, ctx, base),
                             runtime->Load32(rdram, ctx, base + 4u));
            }
            std::fprintf(stderr, "\n");
        }
        if (gSvc6Prev != nullptr)
            gSvc6Prev(rdram, ctx, runtime);
        const uint32_t ret = GPR_U32(ctx, 2);
        static uint32_t sCalls = 0u;
        static uint32_t sLastKey = 0xFFFFFFFFu;
        static uint32_t sShown = 0u;
        ++sCalls;
        const uint32_t key = (gateA << 17) | (gateB << 9) | (ret & 0x1FFu);
        if (key != sLastKey && env && ++sShown <= 80u)
        {
            sLastKey = key;
            std::fprintf(stderr, "[svc6] #%u a0=0x%08X gate3B9A20=%u gate3B9A0C=%u -> v0=%u\n", sCalls, a0, gateA,
                         gateB, ret);
        }
    }

    void installSvc6Probe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00259500u) != nullptr)
        {
            gSvc6Prev = runtime.lookupFunction(0x00259500u);
            runtime.replaceFunction(0x00259500u, &svc6Probe);
        }
        // TOL_TITLE_WAKE: per-VBlank pump (see titleVBlankPump).
        g_tolPerVBlankFn = &titleVBlankPump;
        // Who suspends the graphics thread? 0x199268 is SuspendIfActive; the caller's $ra names the site.
        if (runtime.lookupFunction(0x00199268u) != nullptr)
        {
            static PS2Runtime::RecompiledFunction sSuspPrev = runtime.lookupFunction(0x00199268u);
            runtime.replaceFunction(0x00199268u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t id = GPR_U32(ctx, 4);
                                        const uint32_t ra = GPR_U32(ctx, 31);
                                        static const bool env = tol::env::present("TOL_TITLE_WAKE");
                                        static uint32_t sShown = 0u;
                                        // Thread 4's frame master (FUN_00198D50) parks the VSync thread (id 6) at
                                        // 0x198DC4 on every iteration. With the per-VBlank pump active that park
                                        // undoes the resume before thread 6 can run the slot-6 service, so skip
                                        // exactly that call site.
                                        if (env && titlePhaseActive() && id == 6u &&
                                            ra >= 0x00198D50u && ra < 0x00198E40u)
                                        {
                                            if (++sShown <= 20u)
                                                std::fprintf(stderr, "[susp] SKIP SuspendIfActive(6) ra=0x%08X\n", ra);
                                            return;
                                        }
                                        if (sSuspPrev != nullptr)
                                            sSuspPrev(rdram, ctx, runtime);
                                        if (env && id == 6u && ++sShown <= 60u)
                                            std::fprintf(stderr, "[susp] SuspendIfActive(6) ra=0x%08X from tid=%d\n",
                                                         ra, runtime->eeScheduler().currentThreadId());
                                    });
        }
    }

    // TOL_TRACE_TITLE=1: FUN_00259780 is the stream/movie service body behind slot 6 (reached through jalr from
    // FUN_00259500). It needs *(0x3B9A0C)==1 and a non-null FUN_00258DD8(0x3B9A68), then walks 8 entries at
    // 0x3B9A10+0x6C stride 0x2B8 through FUN_00259848. Log those inputs once and on change, plus the per-entry
    // walk, so "no stream" and "stream present but its gate rejects" are distinguishable.
    PS2Runtime::RecompiledFunction gStreamSvcPrev = nullptr;
    PS2Runtime::RecompiledFunction gStreamEntryPrev = nullptr;

    void streamSvcProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        constexpr uint32_t kMgr = 0x003B9A10u;
        const uint32_t gate0c = runtime->Load32(rdram, ctx, 0x003B9A0Cu);
        const uint32_t gate20 = runtime->Load32(rdram, ctx, 0x003B9A20u);
        const uint32_t list = runtime->Load32(rdram, ctx, kMgr + 0x58u);
        uint32_t entries[8] = {};
        for (uint32_t i = 0u; i < 8u; ++i)
            entries[i] = runtime->Load32(rdram, ctx, kMgr + 0x6Cu + i * 0x2B8u);
        if (gStreamSvcPrev != nullptr)
            gStreamSvcPrev(rdram, ctx, runtime);
        static const bool env = tol::env::present("TOL_TRACE_TITLE");
        static uint32_t sCalls = 0u;
        static uint32_t sLastKey = 0xFFFFFFFFu;
        static uint32_t sShown = 0u;
        const uint32_t ret = GPR_U32(ctx, 2);
        ++sCalls;
        uint32_t key = (gate0c << 21) ^ (gate20 << 20) ^ (ret << 12) ^ (list != 0u ? 1u : 0u);
        for (uint32_t i = 0u; i < 8u; ++i)
            key = key * 31u + (entries[i] != 0u ? 1u : 0u);
        if (env && key != sLastKey && ++sShown <= 60u)
        {
            sLastKey = key;
            std::fprintf(stderr,
                         "[stream] #%u gate0C=%u gate20=%u list=0x%08X entries=", sCalls, gate0c, gate20, list);
            for (uint32_t i = 0u; i < 8u; ++i)
                std::fprintf(stderr, " %u", entries[i]);
            std::fprintf(stderr, " -> v0=%u\n", ret);
        }
    }

    void installStreamSvcProbe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x00259780u) != nullptr)
        {
            gStreamSvcPrev = runtime.lookupFunction(0x00259780u);
            runtime.replaceFunction(0x00259780u, &streamSvcProbe);
        }
        if (runtime.lookupFunction(0x00259848u) != nullptr)
        {
            gStreamEntryPrev = runtime.lookupFunction(0x00259848u);
            runtime.replaceFunction(0x00259848u,
                                    [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                                        const uint32_t e = GPR_U32(ctx, 4);
                                        const uint32_t w0 = runtime->Load32(rdram, ctx, e);
                                        const uint32_t w4 = e >= 0x00100000u && e + 0x68u < PS2_RAM_SIZE
                                                                ? runtime->Load32(rdram, ctx, e + 4u)
                                                                : 0u;
                                        const uint32_t w64 = e >= 0x00100000u && e + 0x68u < PS2_RAM_SIZE
                                                                 ? runtime->Load32(rdram, ctx, e + 0x64u)
                                                                 : 0u;
                                        const uint32_t mgr24 = runtime->Load32(rdram, ctx, 0x003B9A34u);
                                        if (gStreamEntryPrev != nullptr)
                                            gStreamEntryPrev(rdram, ctx, runtime);
                                        static const bool env = tol::env::present("TOL_TRACE_TITLE");
                                        static uint32_t sCalls = 0u;
                                        static uint32_t sShown = 0u;
                                        ++sCalls;
                                        if (env && w0 != 0u && ++sShown <= 60u)
                                            std::fprintf(stderr,
                                                         "[stream] entry #%u e=0x%08X w0=%u w4=%u e64=%u mgr24=%u "
                                                         "-> v0=%u\n",
                                                         sCalls, e, w0, w4, w64, mgr24, GPR_U32(ctx, 2));
                                    });
        }
    }

    // TOL_TRACE_TITLE=1: FUN_002598E8 is the per-entry work behind FUN_00259848. It takes the entry's object
    // (+0x40), runs FUN_002684C0(object) and then checks FUN_00268430(object) != 1. Log the entry fields and the
    // object-side results so "the update ran but the object had nothing" is visible, together with the movie
    // object's own gate (FUN_00268570: +0x44 pending, +0x48 state).
    PS2Runtime::RecompiledFunction gStreamWorkPrev = nullptr;
    PS2Runtime::RecompiledFunction gObj684C0Prev = nullptr;
    PS2Runtime::RecompiledFunction gObj570Prev2 = nullptr;

    void streamWorkProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t e = GPR_U32(ctx, 4);
        const bool ok = e >= 0x00100000u && e + 0x70u < PS2_RAM_SIZE;
        const uint32_t obj = ok ? runtime->Load32(rdram, ctx, e + 0x40u) : 0u;
        if (gStreamWorkPrev != nullptr)
            gStreamWorkPrev(rdram, ctx, runtime);
        static const bool env = tol::env::present("TOL_TRACE_TITLE");
        static uint32_t sShown = 0u;
        if (env && ++sShown <= 40u)
            std::fprintf(stderr, "[work] #%u e=0x%08X obj=0x%08X [+4]=%u [+8]=%u [+6C]=%u -> v0=%u\n", sShown, e, obj,
                         ok ? runtime->Load32(rdram, ctx, e + 4u) : 0u,
                         ok ? runtime->Load32(rdram, ctx, e + 8u) : 0u,
                         ok ? runtime->Load32(rdram, ctx, e + 0x6Cu) : 0u, GPR_U32(ctx, 2));
    }

    void installStreamWorkProbe(PS2Runtime &runtime)
    {
        if (runtime.lookupFunction(0x002598E8u) != nullptr)
        {
            gStreamWorkPrev = runtime.lookupFunction(0x002598E8u);
            runtime.replaceFunction(0x002598E8u, &streamWorkProbe);
        }
        if (runtime.lookupFunction(0x002684C0u) != nullptr)
        {
            gObj684C0Prev = runtime.lookupFunction(0x002684C0u);
            runtime.replaceFunction(0x002684C0u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                const uint32_t obj = GPR_U32(ctx, 4);
                if (gObj684C0Prev != nullptr)
                    gObj684C0Prev(rdram, ctx, runtime);
                static const bool env = tol::env::present("TOL_TRACE_TITLE");
                static uint32_t sShown = 0u;
                if (env && ++sShown <= 40u)
                    std::fprintf(stderr,
                                 "[work] 2684C0 obj=0x%08X [+44]=%u [+48]=%u [+1C70]=0x%08X -> v0=%u\n", obj,
                                 obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x44u) : 0u,
                                 obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x48u) : 0u,
                                 obj >= 0x00100000u && obj + 0x1C74u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x1C70u) : 0u,
                                 GPR_U32(ctx, 2));
            });
        }
        if (runtime.lookupFunction(0x00268570u) != nullptr)
        {
            gObj570Prev2 = runtime.lookupFunction(0x00268570u);
            runtime.replaceFunction(0x00268570u, [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime) {
                const uint32_t obj = GPR_U32(ctx, 4);
                if (gObj570Prev2 != nullptr)
                    gObj570Prev2(rdram, ctx, runtime);
                static const bool env = tol::env::present("TOL_TRACE_TITLE");
                static uint32_t sShown = 0u;
                if (env && ++sShown <= 40u)
                    std::fprintf(stderr, "[work] 268570 obj=0x%08X [+44]=%u [+48]=%u -> v0=%u\n", obj,
                                 obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x44u) : 0u,
                                 obj >= 0x00100000u && obj + 0x50u < PS2_RAM_SIZE
                                     ? runtime->Load32(rdram, ctx, obj + 0x48u) : 0u,
                                 GPR_U32(ctx, 2));
            });
        }
    }

    // TITLE ENTITY/SPRITE PROBE (TOL_TRACE_TITLEENT=1) - diagnostic only.
    // Post-film the loader node builds the title from four 2D wrapper objects (FUN_00305050) whose entities
    // are drawn through the same renderer path as the startup cards: entity draw FUN_001EC150 and sprite
    // quad builder FUN_00239D00. Log which entities/sprites are submitted after the film and what texture
    // object they carry, to separate "never submitted" from "submitted, texture/state wrong".
    PS2Runtime::RecompiledFunction gTitleEntPrev = nullptr;
    PS2Runtime::RecompiledFunction gTitleSprPrev = nullptr;
    uint32_t gTitleEntLogs = 0u;
    uint32_t gTitleSprLogs = 0u;

    uint32_t gTitleEntSeen[96] = {};
    uint32_t gTitleSprSeen[128] = {};
    uint32_t gTitleEntSeenCount = 0u;
    uint32_t gTitleSprSeenCount = 0u;

    void titleEntityDrawProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool env = tol::env::present("TOL_TRACE_TITLEENT");
        if (env && hostMovieEnded.load(std::memory_order_relaxed) && gTitleEntSeenCount < 96u)
        {
            const uint32_t ent = GPR_U32(ctx, 4);
            if (ent >= 0x00100000u && ent + 0x80u < PS2_RAM_SIZE)
            {
                bool seen = false;
                for (uint32_t i = 0u; i < gTitleEntSeenCount; ++i)
                    seen = seen || (gTitleEntSeen[i] == ent);
                if (!seen)
                {
                    gTitleEntSeen[gTitleEntSeenCount] = ent;
                    ++gTitleEntSeenCount;
                    const uint32_t sprite = runtime->Load32(rdram, ctx, ent + 0x68u);
                    std::fprintf(stderr,
                                 "[titleent] #%u ent=0x%08X sprite=0x%08X flags=0x%04X pos=(%08X,%08X,%08X,%08X) "
                                 "scale=(%08X,%08X,%08X) op=%08X\n",
                                 gTitleEntSeenCount, ent, sprite, runtime->Load16(rdram, ctx, ent + 0x6eu),
                                 runtime->Load32(rdram, ctx, ent + 0x40u), runtime->Load32(rdram, ctx, ent + 0x44u),
                                 runtime->Load32(rdram, ctx, ent + 0x48u), runtime->Load32(rdram, ctx, ent + 0x4cu),
                                 runtime->Load32(rdram, ctx, ent + 0x50u), runtime->Load32(rdram, ctx, ent + 0x54u),
                                 runtime->Load32(rdram, ctx, ent + 0x58u), runtime->Load32(rdram, ctx, ent + 0x5cu));
                    std::fprintf(stderr, "[titleent]   mtx:");
                    for (uint32_t off = 0x10u; off < 0x40u; off += 4u)
                        std::fprintf(stderr, " %08X", runtime->Load32(rdram, ctx, ent + off));
                    std::fprintf(stderr, " | vt0=%08X\n", runtime->Load32(rdram, ctx, sprite));
                }
            }
        }
        if (gTitleEntPrev != nullptr)
            gTitleEntPrev(rdram, ctx, runtime);
    }

    uint32_t gTitleSprCalls = 0u;

    void titleSpriteProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool env = tol::env::present("TOL_TRACE_TITLEENT");
        if (env && hostMovieEnded.load(std::memory_order_relaxed))
        {
            const uint32_t spr = GPR_U32(ctx, 4);
            if (spr >= 0x00100000u && spr + 0x40u < PS2_RAM_SIZE)
            {
                if (gTitleSprCalls < 80u)
                {
                    ++gTitleSprCalls;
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
                                 gTitleSprCalls, spr,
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
                if (gTitleSprSeenCount < 128u)
                {
                    bool seen = false;
                    for (uint32_t i = 0u; i < gTitleSprSeenCount; ++i)
                        seen = seen || (gTitleSprSeen[i] == spr);
                    if (!seen)
                    {
                        gTitleSprSeen[gTitleSprSeenCount] = spr;
                        ++gTitleSprSeenCount;
                        const uint32_t tex = runtime->Load32(rdram, ctx, spr + 0x20u);
                        std::fprintf(stderr,
                                     "[titlespr] #%u spr=0x%08X xywh=%d,%d,%d,%d rgba=%u,%u,%u,%u tex=0x%08X "
                                     "uv=%u,%u,%u,%u\n",
                                     gTitleSprSeenCount, spr,
                                     static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x14u)),
                                     static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x16u)),
                                     static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x18u)),
                                     static_cast<int32_t>(runtime->Load16(rdram, ctx, spr + 0x1au)),
                                     runtime->Load8(rdram, ctx, spr + 0x1cu),
                                     runtime->Load8(rdram, ctx, spr + 0x1du),
                                     runtime->Load8(rdram, ctx, spr + 0x1eu),
                                     runtime->Load8(rdram, ctx, spr + 0x1fu), tex,
                                     runtime->Load32(rdram, ctx, spr + 0x24u),
                                     runtime->Load32(rdram, ctx, spr + 0x28u),
                                     runtime->Load32(rdram, ctx, spr + 0x2cu),
                                     runtime->Load32(rdram, ctx, spr + 0x30u));
                    }
                }
            }
        }
        if (gTitleSprPrev != nullptr)
            gTitleSprPrev(rdram, ctx, runtime);
    }

    void installTitleEntityProbe(PS2Runtime &runtime)
    {
        if (!tol::env::present("TOL_TRACE_TITLEENT"))
            return;
        if (PS2Runtime::RecompiledFunction ent = runtime.lookupFunction(0x001EC150u))
        {
            gTitleEntPrev = ent;
            runtime.replaceFunction(0x001EC150u, &titleEntityDrawProbe);
            std::fprintf(stderr, "[titleent] probe installed on 0x001EC150\n");
        }
        if (PS2Runtime::RecompiledFunction spr = runtime.lookupFunction(0x00239D00u))
        {
            gTitleSprPrev = spr;
            runtime.replaceFunction(0x00239D00u, &titleSpriteProbe);
            std::fprintf(stderr, "[titleent] probe installed on 0x00239D00\n");
        }
    }

    // TITLE SCREEN PROBE (TOL_TRACE_TITLESCR=1) - diagnostic only.
    // The title screen object (vtable 0x3DA320) is stepped by FUN_00365630 (vtable+0x38). Its phase word
    // obj+0x70 starts at 1 from the constructor and dispatches 1 -> FUN_00365700 (the save-data probe),
    // 3 -> FUN_00365CD0, 4 -> FUN_00365FD0. obj+0x74 is the sub-phase and obj+0x80 a result/error code.
    // A phase that never returns non-zero leaves the title on a black screen with nothing drawn.
    PS2Runtime::RecompiledFunction gTitleScrPrev = nullptr;
    uint32_t gTitleScrLogs = 0u;

    void titleScreenProbe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        static const bool sEnv = tol::env::present("TOL_TRACE_TITLESCR");
        if (sEnv && gTitleScrLogs < 240u)
        {
            const uint32_t obj = GPR_U32(ctx, 4);
            if (obj >= 0x00100000u && obj + 0x90u < PS2_RAM_SIZE)
            {
                ++gTitleScrLogs;
                const auto s16 = [&](uint32_t address) {
                    return static_cast<int>(static_cast<int16_t>(runtime->Load16(rdram, ctx, address)));
                };
                std::fprintf(stderr,
                             "[titlescr] #%u obj=0x%08X phase=%u next=%d sub=%u res=0x%08X inner=0x%08X "
                             "cardCount=%d max=%d\n",
                             gTitleScrLogs, obj, runtime->Load16(rdram, ctx, obj + 0x70u), s16(obj + 0x72u),
                             runtime->Load32(rdram, ctx, obj + 0x74u), runtime->Load32(rdram, ctx, obj + 0x80u),
                             runtime->Load32(rdram, ctx, obj + 0x04u), s16(0x004E9144u), s16(0x004E914Cu));
            }
        }
        if (gTitleScrPrev != nullptr)
            gTitleScrPrev(rdram, ctx, runtime);
    }

    void installTitleScreenProbe(PS2Runtime &runtime)
    {
        if (!tol::env::present("TOL_TRACE_TITLESCR"))
            return;
        PS2Runtime::RecompiledFunction prev = runtime.lookupFunction(0x00365630u);
        if (prev == nullptr)
        {
            std::fprintf(stderr, "[titlescr] 0x00365630 missing from the function table\n");
            return;
        }
        gTitleScrPrev = prev;
        runtime.replaceFunction(0x00365630u, &titleScreenProbe);
        std::fprintf(stderr, "[titlescr] probe installed on 0x00365630\n");
    }
    } // namespace

    // Public entry point for the frame-tick hook in tol_overrides.cpp (TOL_TITLE_CHAIN works with or
    // without TOL_TITLE_WAKE).
    void maybeQueueTitleChain(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx)
    {
        maybeQueueTitleChainImpl(runtime, rdram, ctx);
    }

    void install(PS2Runtime &runtime)
    {
        // Title diagnostics that only run when requested. They wrap real functions and delegate.
        installTitleScreenProbe(runtime);
        installTitleEntityProbe(runtime);
        // Service slot 6 wrapper + per-VBlank hook + SuspendIfActive guard (always installs the
        // wrapper and hook; the suspend skip is gated on TOL_TITLE_WAKE inside the callback).
        installSvc6Probe(runtime);
        installStreamSvcProbe(runtime);
        installStreamWorkProbe(runtime);
    }
} // namespace tol::features::titleScreen
